#include "settings_internals.h"
#include "backup_payload_builder.h"
#include "json_exact_input.h"
#include "psram_json_document.h"
#include "psram_freertos_alloc.h"
#include "settings_backup_revision.h"
#include "storage_path_status.h"

#include <atomic>
#include <esp_heap_caps.h>
#include <memory>
#include <new>
#ifdef UNIT_TEST
#include <mutex>
#endif

namespace {
uint32_t publishBackupRequest();

struct BackupObservations {
    BackupWriteObservation lastAttempt = BackupWriteObservation::Unknown;
    uint32_t attemptsInProgress = 0;
    bool hasWrittenSnapshot = false;
    uint32_t writtenSettingsRevision = 0;
    uint32_t writtenCatalogRevision = 0;
    uint32_t writtenRequestToken = 0;
};

BackupObservations gBackupObservations;
#ifdef UNIT_TEST
std::mutex gBackupObservationMutex;
#else
portMUX_TYPE gBackupObservationMutex = portMUX_INITIALIZER_UNLOCKED;
#endif

struct BackupObservationLock {
    BackupObservationLock() {
#ifdef UNIT_TEST
        gBackupObservationMutex.lock();
#else
        portENTER_CRITICAL(&gBackupObservationMutex);
#endif
    }
    ~BackupObservationLock() {
#ifdef UNIT_TEST
        gBackupObservationMutex.unlock();
#else
        portEXIT_CRITICAL(&gBackupObservationMutex);
#endif
    }
};

// Only POD assignments occur under this lock. Storage and completion metadata
// remain exclusively under their existing owners and locks.
struct BackupAttemptObservation {
    BackupWriteObservation outcome = BackupWriteObservation::Failed;
    uint32_t settingsRevision = 0;
    uint32_t catalogRevision = 0;
    uint32_t requestToken = 0;
    bool published = false;

    void written(const SerializedSettingsBackupPayload& payload) {
        settingsRevision = payload.observedSettingsRevision;
        catalogRevision = payload.observedCatalogRevision;
        requestToken = payload.requestToken;
        outcome = BackupWriteObservation::Written;
    }

    BackupAttemptObservation() {
        BackupObservationLock lock;
        ++gBackupObservations.attemptsInProgress;
    }
    void publish() {
        if (published) return;
        published = true;
        BackupObservationLock lock;
        --gBackupObservations.attemptsInProgress;
        // Superseded work did not attempt a write. It cannot replace the
        // observation of a newer successful write already on disk.
        if (outcome != BackupWriteObservation::Superseded || !gBackupObservations.hasWrittenSnapshot) {
            gBackupObservations.lastAttempt = outcome;
        }
        if (outcome == BackupWriteObservation::Written) {
            gBackupObservations.hasWrittenSnapshot = true;
            gBackupObservations.writtenSettingsRevision = settingsRevision;
            gBackupObservations.writtenCatalogRevision = catalogRevision;
            gBackupObservations.writtenRequestToken = requestToken;
        }
    }
    ~BackupAttemptObservation() { publish(); }
};

struct PublishBackupBeforeUnlock {
    BackupAttemptObservation& observation;
    ~PublishBackupBeforeUnlock() { observation.publish(); }
};

bool anySettingsBackupCandidateMayExist(fs::FS* fs) {
    if (!fs) return false;
    for (size_t index = 0; index < SETTINGS_BACKUP_CANDIDATES_COUNT; ++index) {
        if (storagePathStatus(*fs, SETTINGS_BACKUP_CANDIDATES[index]) != StoragePathStatus::Missing) {
            return true;
        }
    }
    return false;
}
}

const char XOR_KEY[] = "V1G2-S3cr3t-K3y!";
const char* OBFUSCATION_HEX_PREFIX = "hex:";

String xorObfuscate(const String& input) {
    if (input.length() == 0)
        return input;

    String output;
    output.reserve(input.length());
    size_t keyLen = strlen(XOR_KEY);

    for (size_t i = 0; i < input.length(); i++) {
        output += (char)(input[i] ^ XOR_KEY[i % keyLen]);
    }
    return output;
}

char hexDigit(uint8_t nibble) {
    nibble &= 0x0F;
    return (nibble < 10) ? static_cast<char>('0' + nibble) : static_cast<char>('A' + (nibble - 10));
}

int hexNibble(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}

bool hexToBytes(const String& input, String& out) {
    if ((input.length() % 2) != 0)
        return false;
    out = "";
    out.reserve(input.length() / 2);
    for (size_t i = 0; i < input.length(); i += 2) {
        int hi = hexNibble(input[i]);
        int lo = hexNibble(input[i + 1]);
        if (hi < 0 || lo < 0)
            return false;
        char decoded = static_cast<char>((hi << 4) | lo);
        out += decoded;
    }
    return true;
}

String encodeObfuscatedForStorage(const String& plainText) {
    String encoded;
    if (!encodeObfuscatedForStorage(plainText, encoded)) return String();
    return encoded;
}

bool encodeObfuscatedForStorage(const String& plainText, String& encoded) {
    encoded = "";
    if (plainText.length() == 0) return true;
    const size_t prefixLength = std::strlen(OBFUSCATION_HEX_PREFIX);
    if (plainText.length() > (SIZE_MAX - prefixLength) / 2u) return false;
    const size_t expected = prefixLength + plainText.length() * 2u;
    encoded.reserve(expected);
    encoded += OBFUSCATION_HEX_PREFIX;
    const size_t keyLength = std::strlen(XOR_KEY);
    for (size_t index = 0; index < plainText.length(); ++index) {
        const uint8_t byte = static_cast<uint8_t>(plainText[index] ^ XOR_KEY[index % keyLength]);
        encoded += hexDigit(byte >> 4u);
        encoded += hexDigit(byte);
    }
    return encoded.length() == expected && encoded.startsWith(OBFUSCATION_HEX_PREFIX);
}

String decodeObfuscatedFromStorage(const String& stored) {
    if (stored.length() == 0)
        return "";

    if (stored.startsWith(OBFUSCATION_HEX_PREFIX)) {
        String hexPayload = stored.substring(strlen(OBFUSCATION_HEX_PREFIX));
        String obfuscated;
        if (!hexToBytes(hexPayload, obfuscated)) {
            Serial.println("[Settings] WARN: Invalid obfuscated hex payload");
            return "";
        }
        return xorObfuscate(obfuscated);
    }

    // Legacy format: raw XOR bytes stored directly as a String.
    return xorObfuscate(stored);
}

// CRC32 (IEEE 802.3, polynomial 0xEDB88320).
// Canonical table shared by BackupPayloadBuilder and V1ProfileManager.
// Verified against the standard check value: computeCrc32("123456789", 9) == 0xCBF43926.
static const uint32_t kCrc32Table[256] = {
    0x00000000, 0x77073096, 0xEE0E612C, 0x990951BA, 0x076DC419, 0x706AF48F, 0xE963A535, 0x9E6495A3, 0x0EDB8832,
    0x79DCB8A4, 0xE0D5E91E, 0x97D2D988, 0x09B64C2B, 0x7EB17CBD, 0xE7B82D07, 0x90BF1D91, 0x1DB71064, 0x6AB020F2,
    0xF3B97148, 0x84BE41DE, 0x1ADAD47D, 0x6DDDE4EB, 0xF4D4B551, 0x83D385C7, 0x136C9856, 0x646BA8C0, 0xFD62F97A,
    0x8A65C9EC, 0x14015C4F, 0x63066CD9, 0xFA0F3D63, 0x8D080DF5, 0x3B6E20C8, 0x4C69105E, 0xD56041E4, 0xA2677172,
    0x3C03E4D1, 0x4B04D447, 0xD20D85FD, 0xA50AB56B, 0x35B5A8FA, 0x42B2986C, 0xDBBBC9D6, 0xACBCF940, 0x32D86CE3,
    0x45DF5C75, 0xDCD60DCF, 0xABD13D59, 0x26D930AC, 0x51DE003A, 0xC8D75180, 0xBFD06116, 0x21B4F4B5, 0x56B3C423,
    0xCFBA9599, 0xB8BDA50F, 0x2802B89E, 0x5F058808, 0xC60CD9B2, 0xB10BE924, 0x2F6F7C87, 0x58684C11, 0xC1611DAB,
    0xB6662D3D, 0x76DC4190, 0x01DB7106, 0x98D220BC, 0xEFD5102A, 0x71B18589, 0x06B6B51F, 0x9FBFE4A5, 0xE8B8D433,
    0x7807C9A2, 0x0F00F934, 0x9609A88E, 0xE10E9818, 0x7F6A0DBB, 0x086D3D2D, 0x91646C97, 0xE6635C01, 0x6B6B51F4,
    0x1C6C6162, 0x856530D8, 0xF262004E, 0x6C0695ED, 0x1B01A57B, 0x8208F4C1, 0xF50FC457, 0x65B0D9C6, 0x12B7E950,
    0x8BBEB8EA, 0xFCB9887C, 0x62DD1DDF, 0x15DA2D49, 0x8CD37CF3, 0xFBD44C65, 0x4DB26158, 0x3AB551CE, 0xA3BC0074,
    0xD4BB30E2, 0x4ADFA541, 0x3DD895D7, 0xA4D1C46D, 0xD3D6F4FB, 0x4369E96A, 0x346ED9FC, 0xAD678846, 0xDA60B8D0,
    0x44042D73, 0x33031DE5, 0xAA0A4C5F, 0xDD0D7CC9, 0x5005713C, 0x270241AA, 0xBE0B1010, 0xC90C2086, 0x5768B525,
    0x206F85B3, 0xB966D409, 0xCE61E49F, 0x5EDEF90E, 0x29D9C998, 0xB0D09822, 0xC7D7A8B4, 0x59B33D17, 0x2EB40D81,
    0xB7BD5C3B, 0xC0BA6CAD, 0xEDB88320, 0x9ABFB3B6, 0x03B6E20C, 0x74B1D29A, 0xEAD54739, 0x9DD277AF, 0x04DB2615,
    0x73DC1683, 0xE3630B12, 0x94643B84, 0x0D6D6A3E, 0x7A6A5AA8, 0xE40ECF0B, 0x9309FF9D, 0x0A00AE27, 0x7D079EB1,
    0xF00F9344, 0x8708A3D2, 0x1E01F268, 0x6906C2FE, 0xF762575D, 0x806567CB, 0x196C3671, 0x6E6B06E7, 0xFED41B76,
    0x89D32BE0, 0x10DA7A5A, 0x67DD4ACC, 0xF9B9DF6F, 0x8EBEEFF9, 0x17B7BE43, 0x60B08ED5, 0xD6D6A3E8, 0xA1D1937E,
    0x38D8C2C4, 0x4FDFF252, 0xD1BB67F1, 0xA6BC5767, 0x3FB506DD, 0x48B2364B, 0xD80D2BDA, 0xAF0A1B4C, 0x36034AF6,
    0x41047A60, 0xDF60EFC3, 0xA867DF55, 0x316E8EEF, 0x4669BE79, 0xCB61B38C, 0xBC66831A, 0x256FD2A0, 0x5268E236,
    0xCC0C7795, 0xBB0B4703, 0x220216B9, 0x5505262F, 0xC5BA3BBE, 0xB2BD0B28, 0x2BB45A92, 0x5CB36A04, 0xC2D7FFA7,
    0xB5D0CF31, 0x2CD99E8B, 0x5BDEAE1D, 0x9B64C2B0, 0xEC63F226, 0x756AA39C, 0x026D930A, 0x9C0906A9, 0xEB0E363F,
    0x72076785, 0x05005713, 0x95BF4A82, 0xE2B87A14, 0x7BB12BAE, 0x0CB61B38, 0x92D28E9B, 0xE5D5BE0D, 0x7CDCEFB7,
    0x0BDBDF21, 0x86D3D2D4, 0xF1D4E242, 0x68DDB3F8, 0x1FDA836E, 0x81BE16CD, 0xF6B9265B, 0x6FB077E1, 0x18B74777,
    0x88085AE6, 0xFF0F6A70, 0x66063BCA, 0x11010B5C, 0x8F659EFF, 0xF862AE69, 0x616BFFD3, 0x166CCF45, 0xA00AE278,
    0xD70DD2EE, 0x4E048354, 0x3903B3C2, 0xA7672661, 0xD06016F7, 0x4969474D, 0x3E6E77DB, 0xAED16A4A, 0xD9D65ADC,
    0x40DF0B66, 0x37D83BF0, 0xA9BCAE53, 0xDEBB9EC5, 0x47B2CF7F, 0x30B5FFE9, 0xBDBDF21C, 0xCABAC28A, 0x53B39330,
    0x24B4A3A6, 0xBAD03605, 0xCDD706B3, 0x54DE5729, 0x23D967BF, 0xB3667A2E, 0xC4614AB8, 0x5D681B02, 0x2A6F2B94,
    0xB40BBE37, 0xC30C8EA1, 0x5A05DF1B, 0x2D02EF8D,
};

uint32_t computeCrc32(const uint8_t* data, size_t length) {
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i = 0; i < length; i++) {
        crc = kCrc32Table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFF;
}

namespace {

constexpr size_t SETTINGS_BACKUP_PAYLOAD_GROWTH_QUANTUM = 256u;

size_t roundUpSettingsBackupPayloadCapacity(size_t required) {
    return ((required + SETTINGS_BACKUP_PAYLOAD_GROWTH_QUANTUM - 1u) / SETTINGS_BACKUP_PAYLOAD_GROWTH_QUANTUM) *
           SETTINGS_BACKUP_PAYLOAD_GROWTH_QUANTUM;
}

bool writeSerializedBackupAtomically(fs::FS* fs, const char* data, size_t length) {
    if (!fs || !data || length == 0 || length > SETTINGS_BACKUP_MAX_BYTES) {
        return false;
    }

    if (fs->exists(SETTINGS_BACKUP_TMP_PATH)) {
        fs->remove(SETTINGS_BACKUP_TMP_PATH);
    }

    File tmp = fs->open(SETTINGS_BACKUP_TMP_PATH, FILE_WRITE);
    if (!tmp) {
        Serial.println("[Settings] Failed to create temp SD backup file");
        return false;
    }

    const size_t written = tmp.write(reinterpret_cast<const uint8_t*>(data), length);
    tmp.flush();
    tmp.close();

    if (written != length) {
        Serial.println("[Settings] Failed to write temp SD backup");
        fs->remove(SETTINGS_BACKUP_TMP_PATH);
        return false;
    }

    PsramJson::Document verifyTmp;
    if (!parseBackupFile(fs, SETTINGS_BACKUP_TMP_PATH, verifyTmp, true)) {
        Serial.println("[Settings] Temp SD backup failed validation");
        fs->remove(SETTINGS_BACKUP_TMP_PATH);
        return false;
    }

    // The reader may have selected a valid recovery copy behind a corrupt or
    // missing live name. Normalize that committed copy before rotation, or a
    // failed promotion could replace the only good .prev with corrupt bytes.
    PsramJson::Document existing;
    const char* selectedPath = nullptr;
    BackupDocumentLoadStatus selectedStatus;
    if (loadBestBackupDocument(fs, existing, &selectedPath, false, &selectedStatus, true)) {
        if (std::strcmp(selectedPath, SETTINGS_BACKUP_PATH) != 0 &&
            (!storageRemoveFileIfPresent(*fs, SETTINGS_BACKUP_PATH) ||
             !fs->rename(selectedPath, SETTINGS_BACKUP_PATH))) {
            fs->remove(SETTINGS_BACKUP_TMP_PATH);
            return false;
        }
    } else if (selectedStatus == BackupDocumentLoadStatus::NewerSchema ||
               selectedStatus == BackupDocumentLoadStatus::IoError ||
               selectedStatus == BackupDocumentLoadStatus::MemoryUnavailable) {
        fs->remove(SETTINGS_BACKUP_TMP_PATH);
        return false;
    }

    const StoragePathStatus liveStatus = storagePathStatus(*fs, SETTINGS_BACKUP_PATH);
    const StoragePathStatus previousStatus = storagePathStatus(*fs, SETTINGS_BACKUP_PREV_PATH);
    if (liveStatus == StoragePathStatus::Unavailable || previousStatus == StoragePathStatus::Unavailable) {
        fs->remove(SETTINGS_BACKUP_TMP_PATH);
        return false;
    }

    bool rotatedPrimary = false;
    if (liveStatus == StoragePathStatus::Present) {
        if (!storageRemoveFileIfPresent(*fs, SETTINGS_BACKUP_PREV_PATH)) {
            fs->remove(SETTINGS_BACKUP_TMP_PATH);
            return false;
        }
        if (fs->rename(SETTINGS_BACKUP_PATH, SETTINGS_BACKUP_PREV_PATH)) {
            rotatedPrimary = true;
        } else {
            Serial.println("[Settings] ERROR: Failed to rotate primary backup; keeping existing file");
            fs->remove(SETTINGS_BACKUP_TMP_PATH);
            return false;
        }
    }

    if (!fs->rename(SETTINGS_BACKUP_TMP_PATH, SETTINGS_BACKUP_PATH)) {
        Serial.println("[Settings] ERROR: Failed to promote temp backup to primary");
        fs->remove(SETTINGS_BACKUP_TMP_PATH);

        if (rotatedPrimary && storagePathStatus(*fs, SETTINGS_BACKUP_PATH) == StoragePathStatus::Missing) {
            if (!fs->rename(SETTINGS_BACKUP_PREV_PATH, SETTINGS_BACKUP_PATH)) {
                Serial.println("[Settings] CRITICAL: Failed to rollback previous backup");
            }
        }
        return false;
    }

    // Post-rename sanity: verify the promoted file exists with the expected
    // byte count.  A full JSON re-parse is unnecessary — the temp file was
    // already validated above and rename() is a metadata-only operation.
    File promoted = fs->open(SETTINGS_BACKUP_PATH, FILE_READ);
    if (!promoted) {
        // Read availability is not evidence of corruption. Preserve both the
        // validated candidate and its previous recovery copy for the retry.
        Serial.println("[Settings] ERROR: Promoted backup temporarily unreadable");
        return false;
    }
    struct stat promotedDetails {};
    if (storagePathStatus(*fs, SETTINGS_BACKUP_PATH, &promotedDetails) != StoragePathStatus::Present) {
        promoted.close();
        return false;
    }
    if (promotedDetails.st_size < 0 || static_cast<size_t>(promotedDetails.st_size) != length) {
        Serial.println("[Settings] ERROR: Promoted backup size mismatch after rename");
        promoted.close();
        if (storageRemoveFileIfPresent(*fs, SETTINGS_BACKUP_PATH) &&
            storagePathStatus(*fs, SETTINGS_BACKUP_PREV_PATH) == StoragePathStatus::Present) {
            if (!fs->rename(SETTINGS_BACKUP_PREV_PATH, SETTINGS_BACKUP_PATH)) {
                Serial.println("[Settings] CRITICAL: Failed to restore previous backup after validation failure");
            }
        }
        return false;
    }
    promoted.close();

    return true;
}

} // namespace

bool isSupportedBackupType(const JsonDocument& doc) {
    if (doc["_type"].isUnbound()) {
        return true; // Legacy backups may not include a type marker.
    }
    if (!doc["_type"].is<const char*>()) return false;
    return BackupPayloadBuilder::isRecognizedBackupType(doc["_type"]);
}

bool hasBackupSignature(const JsonDocument& doc) {
    // Require a small signature set to avoid accepting arbitrary JSON blobs.
    return doc["apSSID"].is<const char*>() || doc["brightness"].is<int>() || doc["colorBogey"].is<int>() ||
           doc["slot0Name"].is<const char*>();
}

bool parseBackupFile(fs::FS* fs, const char* path, JsonDocument& doc, bool verboseErrors,
                     BackupDocumentLoadStatus* outStatus) {
    if (outStatus) *outStatus = BackupDocumentLoadStatus::Invalid;
    if (!fs || !path || path[0] == '\0') {
        return false;
    }

    struct stat details {};
    const StoragePathStatus pathStatus = storagePathStatus(*fs, path, &details);
    if (pathStatus != StoragePathStatus::Present) {
        if (outStatus) *outStatus = pathStatus == StoragePathStatus::Missing
                                      ? BackupDocumentLoadStatus::NotFound
                                      : BackupDocumentLoadStatus::IoError;
        return false;
    }
    File file = fs->open(path, FILE_READ);
    if (!file) {
        if (outStatus) {
            *outStatus = storagePathStatus(*fs, path) == StoragePathStatus::Missing
                             ? BackupDocumentLoadStatus::NotFound
                             : BackupDocumentLoadStatus::IoError;
        }
        if (verboseErrors) {
            Serial.printf("[Settings] Failed to open backup file: %s\n", path);
        }
        return false;
    }

    // Use metadata from the successful status probe; VFS File::size() may
    // expose a cached zero when its own fstat failed even though reads work.
    const size_t size = static_cast<size_t>(details.st_size);
    if (details.st_size <= 0 || static_cast<uint64_t>(details.st_size) > SETTINGS_BACKUP_MAX_BYTES) {
        if (verboseErrors) {
            Serial.printf("[Settings] Backup file size invalid (%u bytes): %s\n", static_cast<unsigned int>(size),
                          path);
        }
        file.close();
        return false;
    }

    // Prove exact bytes before ArduinoJson sees the stream. Its object parser
    // otherwise stops after one root and silently replaces duplicate members.
    // Retain the exact PSRAM bytes through DOM construction. Re-seeking and
    // re-reading the same candidate could turn an I/O failure into ordinary
    // corruption and let an older backup win selection. Both allocations are
    // PSRAM-only and bounded by the shared 128 KiB document envelope.
    PsramJson::Buffer exactBytes(size);
    if (!exactBytes) {
        if (outStatus) *outStatus = BackupDocumentLoadStatus::MemoryUnavailable;
        if (verboseErrors) Serial.printf("[Settings] Backup PSRAM unavailable: %s\n", path);
        file.close();
        return false;
    }
    if (file.read(exactBytes.data(), size) != size) {
        if (outStatus) *outStatus = BackupDocumentLoadStatus::IoError;
        if (verboseErrors) Serial.printf("[Settings] Backup read/memory unavailable: %s\n", path);
        file.close();
        return false;
    }
    const ExactJsonInput::Status exact = ExactJsonInput::validate(exactBytes.data(), size);
    if (exact == ExactJsonInput::Status::MemoryUnavailable) {
        if (outStatus) *outStatus = BackupDocumentLoadStatus::MemoryUnavailable;
        file.close();
        return false;
    }
    if (exact != ExactJsonInput::Status::Ok) {
        if (verboseErrors) Serial.printf("[Settings] Backup exact-input validation failed: %s\n", path);
        file.close();
        return false;
    }

    const DeserializationError err = deserializeJson(
        doc, static_cast<const uint8_t*>(exactBytes.data()), exactBytes.size());
    file.close();

    if (err == DeserializationError::NoMemory || doc.overflowed()) {
        if (outStatus) *outStatus = BackupDocumentLoadStatus::MemoryUnavailable;
        if (verboseErrors) Serial.printf("[Settings] Backup document PSRAM unavailable: %s\n", path);
        return false;
    }
    if (err) {
        if (verboseErrors) {
            Serial.printf("[Settings] Failed to parse backup '%s': %s\n", path, err.c_str());
        }
        return false;
    }

    if (!isSupportedBackupType(doc)) {
        if (verboseErrors) {
            Serial.printf("[Settings] Unsupported backup type in %s\n", path);
        }
        return false;
    }
    // A future writer can change both its signature fields and checksum. Its
    // version is enough to protect the file from rotation, never to restore it.
    const auto isNewer = [](JsonVariantConst marker) {
        return marker.is<uint64_t>() && marker.as<uint64_t>() > SD_BACKUP_VERSION;
    };
    if ((!doc["_type"].isUnbound() || hasBackupSignature(doc)) &&
        (isNewer(doc["_version"]) || isNewer(doc["version"]))) {
        if (outStatus) *outStatus = BackupDocumentLoadStatus::NewerSchema;
        return false;
    }
    if (!hasBackupSignature(doc)) {
        if (verboseErrors) {
            Serial.printf("[Settings] Backup signature check failed for %s\n", path);
        }
        return false;
    }

    // CRC32 integrity check (only for backups that carry the field).
    // Older backups written before this feature was added will not have _crc32
    // and are accepted as-is. A mismatch rejects this candidate so the caller
    // can try the previous backup, then use partial recovery if none is valid.
    if (!doc["_crc32"].isUnbound()) {
        if (!doc["_crc32"].is<uint32_t>()) return false;
        const uint32_t stored = doc["_crc32"].as<uint32_t>();
        const uint32_t computed = BackupPayloadBuilder::computeBackupCrc32(doc);
        if (stored != computed) {
            if (verboseErrors) {
                Serial.printf(
                    "[Settings] WARN: CRC32 mismatch in %s (stored=0x%08lX computed=0x%08lX) — backup may be corrupted\n",
                    path, static_cast<unsigned long>(stored), static_cast<unsigned long>(computed));
            }
            // Return false so loadBestBackupDocument skips this candidate and
            // falls through to the next (e.g. .prev).  If no valid candidate
            // exists the partial-recovery branch handles the rest.
            return false;
        }
    }
    const JsonVariantConst currentVersion = doc["_version"];
    const JsonVariantConst legacyVersion = doc["version"];
    if ((!currentVersion.isUnbound() &&
         (!currentVersion.is<int>() || currentVersion.as<int>() < 1 ||
          currentVersion.as<int>() > SD_BACKUP_VERSION)) ||
        (!legacyVersion.isUnbound() &&
         (!legacyVersion.is<int>() || legacyVersion.as<int>() < 1 ||
          legacyVersion.as<int>() > SD_BACKUP_VERSION)) ||
        (!currentVersion.isUnbound() && !legacyVersion.isUnbound() &&
         currentVersion.as<int>() != legacyVersion.as<int>())) return false;
    const bool claimsCurrentVersion =
        (currentVersion.is<int>() && currentVersion.as<int>() >= SD_EXACT_BACKUP_MIN_VERSION) ||
        (legacyVersion.is<int>() && legacyVersion.as<int>() >= SD_EXACT_BACKUP_MIN_VERSION);
    if (claimsCurrentVersion &&
        (currentVersion.isUnbound() || !validateCurrentBackupDocumentShape(doc))) return false;

    if (outStatus) *outStatus = BackupDocumentLoadStatus::Success;
    return true;
}

int backupDocumentVersion(const JsonDocument& doc) {
    const JsonVariantConst current = doc["_version"];
    const JsonVariantConst legacy = doc["version"];
    const JsonVariantConst selected = current.isUnbound() ? legacy : current;
    if (selected.isUnbound()) return 1;
    if (!selected.is<int>()) return 1;
    const int version = selected.as<int>();
    // Scoring is never an authority check, but keep it bounded even if a
    // caller accidentally scores an unvalidated/future document.
    return version >= 1 && version <= SD_BACKUP_VERSION ? version : 1;
}

int backupCriticalFieldScore(const JsonDocument& doc) {
    int score = 0;
    if (!doc["brightness"].isNull())
        score++;
    if (!doc["proxyBLE"].isNull())
        score++;
    if (!doc["proxyName"].isNull())
        score++;
    if (!doc["wifiClientEnabled"].isNull())
        score++;
    if (!doc["wifiStaSlots"].isNull())
        score++;
    if (!doc["wifiClientPasswordObf"].isNull())
        score++;
    if (!doc["colorBogey"].isNull())
        score++;
    if (!doc["slot0ProfileName"].isNull())
        score++;
    if (!doc["slot1ProfileName"].isNull())
        score++;
    if (!doc["slot2ProfileName"].isNull())
        score++;
    return score;
}

int backupCandidateScore(const JsonDocument& doc) {
    // Prefer newer schema, then richer field coverage.
    return backupDocumentVersion(doc) * 100 + backupCriticalFieldScore(doc);
}

bool buildSerializedSdBackupPayload(SerializedSettingsBackupPayload& payload, const V1Settings& settings_,
                                    const V1ProfileManager& profileManager, uint32_t snapshotMs) {
    releaseSerializedSettingsBackupPayload(payload);

    PsramJson::Document doc;
    const BackupPayloadBuilder::BuildResult buildResult = BackupPayloadBuilder::buildBackupDocument(
        doc, settings_, profileManager, BackupPayloadBuilder::BackupTransport::SdBackup, snapshotMs);

    if (!buildResult.safeToCommit) {
        Serial.println("[Settings] Profile snapshot is incomplete; retrying backup later");
        return false;
    }
    if (buildResult.profileStatus != ProfileStorageStatus::Success) {
        Serial.printf("[Settings] Profile snapshot unavailable status=%d; retrying backup later\n",
                      static_cast<int>(buildResult.profileStatus));
        return false;
    }

    if (doc.overflowed()) {
        Serial.println("[Settings] Failed to allocate SD backup document in PSRAM");
        return false;
    }
    const size_t jsonBytes = measureJson(doc);
    if (jsonBytes == 0 || jsonBytes > SETTINGS_BACKUP_MAX_BYTES) {
        Serial.println("[Settings] SD backup exceeds the bounded restore format");
        return false;
    }
    const size_t required = jsonBytes + 1u;
    const size_t capacity = roundUpSettingsBackupPayloadCapacity(required);
    char* data = static_cast<char*>(heap_caps_malloc(capacity, MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM));

    if (data == nullptr) {
        Serial.printf("[Settings] Failed to allocate serialized backup PSRAM buffer (%lu bytes)\n",
                      static_cast<unsigned long>(capacity));
        return false;
    }

    const size_t length = serializeJson(doc, data, capacity);
    if (length == 0 || length >= capacity) {
        heap_caps_free(data);
        Serial.println("[Settings] Failed to serialize SD backup payload");
        return false;
    }
    data[length] = '\0';

    payload.data = data;
    payload.capacity = capacity;
    payload.length = length;
    payload.inPsram = true;
    payload.protectExistingBackupFromUnsafeProfileSnapshot = !buildResult.safeToCommit;
    payload.snapshotMs = snapshotMs;
    payload.profilesBackedUp = buildResult.profilesBackedUp;
    return true;
}

void releaseSerializedSettingsBackupPayload(SerializedSettingsBackupPayload& payload) {
    if (payload.data != nullptr) {
        heap_caps_free(payload.data);
    }
    payload.data = nullptr;
    payload.capacity = 0;
    payload.length = 0;
    payload.inPsram = false;
    payload.protectExistingBackupFromProvisionalNvs = false;
    payload.protectExistingBackupFromUnsafeProfileSnapshot = false;
    payload.snapshotMs = 0;
    payload.backupRevision = 0;
    payload.requestToken = 0;
    payload.observedSettingsRevision = 0;
    payload.observedCatalogRevision = 0;
    payload.markCompleted = nullptr;
    payload.completionContext = nullptr;
    payload.profilesBackedUp = 0;
}

bool writeBackupAtomically(fs::FS* fs, const SerializedSettingsBackupPayload& payload) {
    return writeSerializedBackupAtomically(fs, payload.data, payload.length);
}

bool SettingsManager::backupToSD() {
    BackupAttemptObservation observation;
    if (!prepareBackupSnapshot()) return false;
    if (!storage_->isReady() || !storage_->isSDCard()) {
        observation.outcome = BackupWriteObservation::Unavailable;
        return false; // SD not available, skip silently
    }

    fs::FS* fs = storage_->getFilesystem();
    if (!fs)
        return false;

    const uint32_t snapshotRequestToken = publishBackupRequest();
    const uint32_t snapshotRevision = backupDueRevision_;
    const uint32_t observedSettingsRevision = backupRevisionCounter_;
    const uint32_t observedCatalogRevision = profiles_->catalogRevision();
    SerializedSettingsBackupPayload payload;
    // V1ProfileManager owns the complete, bounded profile snapshot transaction.
    // Do not hold the SD mutex here or its snapshot lock would nest.
    if (!buildSerializedSdBackupPayload(payload, settings_, *profiles_, millis())) {
        return false;
    }
    payload.requestToken = snapshotRequestToken;
    payload.observedSettingsRevision = observedSettingsRevision;
    payload.observedCatalogRevision = observedCatalogRevision;

    StorageManager::SDLockTimed sdLock(storage_->getSDMutex(), 250, /*checkDmaHeap=*/false);
    PublishBackupBeforeUnlock publishBeforeUnlock{observation};
    if (!sdLock) {
        releaseSerializedSettingsBackupPayload(payload);
        Serial.println("[Settings] Profile backup commit busy; retry required");
        return false;
    }

    if (restorePending_) {
        PsramJson::Document existingBackup;
        const char* existingBackupPath = nullptr;
        if (loadBestBackupDocument(fs, existingBackup, &existingBackupPath, false)) {
            Serial.printf("[Settings] Restore pending; refusing to overwrite SD backup %s from provisional NVS\n",
                          existingBackupPath ? existingBackupPath : "(unknown)");
            releaseSerializedSettingsBackupPayload(payload);
            observation.outcome = BackupWriteObservation::Preserved;
            return false;
        }
        if (anySettingsBackupCandidateMayExist(fs)) {
            Serial.println("[Settings] Restore pending; preserving unreadable SD backup candidate");
            releaseSerializedSettingsBackupPayload(payload);
            return false;
        }
    }

    if (payload.protectExistingBackupFromUnsafeProfileSnapshot) {
        Serial.println("[Settings] Refusing to commit incomplete profile snapshot");
        releaseSerializedSettingsBackupPayload(payload);
        return false;
    }

    const bool ok = writeBackupAtomically(fs, payload);
    const int profilesBackedUp = payload.profilesBackedUp;
    if (ok) observation.written(payload);
    releaseSerializedSettingsBackupPayload(payload);

    if (!ok) {
        Serial.println("[Settings] ERROR: Failed to commit SD backup atomically");
        return false;
    }

    if (!markBackupRevisionCompleted(snapshotRevision)) {
        observation.outcome = BackupWriteObservation::Failed;
        return false;
    }
    backupCompletedRevision_ = snapshotRevision;

    Serial.printf("[Settings] Full backup saved to SD card (%d profiles)\n", profilesBackedUp);
    Serial.printf("[Settings] Backed up: slot0Mode=%d, slot1Mode=%d, slot2Mode=%d\n", settings_.slot0_default.mode,
                  settings_.slot1_highway.mode, settings_.slot2_comfort.mode);
    return true;
}

bool SettingsManager::buildHttpBackupDocument(JsonDocument& doc, uint32_t snapshotMs) {
    if (!prepareBackupSnapshot()) return false;
    return BackupPayloadBuilder::buildBackupDocument(
               doc, settings_, *profiles_, BackupPayloadBuilder::BackupTransport::HttpDownload, snapshotMs)
        .safeToCommit;
}

uint32_t SettingsManager::readBackupRevisionCompleted() {
    Preferences meta;
    if (!meta.begin(SETTINGS_NS_META, true)) {
        return 0;
    }
    const uint32_t revision = meta.getUInt(kNvsBackupCompletedRevision, 0);
    meta.end();
    return revision;
}

bool SettingsManager::markBackupRevisionCompleted(const uint32_t revision) {
    if (revision == 0u) {
        return true;
    }
    Preferences meta;
    if (!meta.begin(SETTINGS_NS_META, false)) {
        Serial.println("[Settings] ERROR: Failed to open backup completion metadata");
        return false;
    }
    const bool stored = meta.putUInt(kNvsBackupCompletedRevision, revision) > 0 &&
                        meta.getUInt(kNvsBackupCompletedRevision, 0) == revision;
    meta.end();
    if (!stored) {
        Serial.println("[Settings] ERROR: Failed to persist backup completion revision");
    }
    return stored;
}

bool SettingsManager::markDeferredBackupRevisionCompleted(const uint32_t revision, void* const context) {
    (void)context;
    return markBackupRevisionCompleted(revision);
}

namespace {

constexpr UBaseType_t SETTINGS_DEFERRED_BACKUP_QUEUE_DEPTH = 1;
constexpr uint32_t SETTINGS_DEFERRED_BACKUP_WRITER_STACK_SIZE = 8192;
constexpr UBaseType_t SETTINGS_DEFERRED_BACKUP_WRITER_PRIORITY = 1;
constexpr uint32_t SETTINGS_DEFERRED_BACKUP_RETRY_BACKOFF_MS = 250;

struct DeferredBackupJob {
    SerializedSettingsBackupPayload payload;
    std::unique_ptr<V1Settings> settingsToAssemble;
    const V1ProfileManager* profiles = nullptr;
    uint32_t snapshotMs = 0;
    uint32_t backupRevision = 0;
    uint32_t requestToken = 0;
    uint32_t settingsRevision = 0;
    uint32_t catalogRevision = 0;
    bool protectProvisionalNvs = false;
    SerializedSettingsBackupPayload::MarkCompleted markCompleted = nullptr;
    void* completionContext = nullptr;

    ~DeferredBackupJob();
};

struct DeferredSettingsBackupState {
    QueueHandle_t queue = nullptr;
    PsramQueueAllocation queueAllocation = {};
    std::atomic<bool> writerActive{false};
    std::atomic<uint32_t> writerAdmissionsInFlight{0};
    std::atomic<bool> pendingRequest{false};
    std::atomic<bool> writerRetryPending{false};
    std::atomic<bool> shutdownRequested{false};
    std::atomic<bool> driveSnapshotOutstanding{false};
    std::atomic<uint32_t> requestToken{0};
    uint32_t nextAttemptAtMs = 0;
};

DeferredSettingsBackupState gDeferredSettingsBackupState;

DeferredBackupJob::~DeferredBackupJob() {
    releaseSerializedSettingsBackupPayload(payload);
    if (profiles) gDeferredSettingsBackupState.driveSnapshotOutstanding.store(false, std::memory_order_release);
}

uint32_t publishBackupRequest() {
    // Settings requests and snapshots have one main-task producer. This is
    // separate from NVS due revisions: profile/manual backups may share one.
    const uint32_t next = settings_backup_revision::next(
        gDeferredSettingsBackupState.requestToken.load(std::memory_order_relaxed));
    gDeferredSettingsBackupState.requestToken.store(next, std::memory_order_release);
    return next;
}

bool isDeferredBackupRetryDue(uint32_t nowMs, uint32_t targetMs) {
    return static_cast<int32_t>(nowMs - targetMs) >= 0;
}

void scheduleDeferredBackupRetry(uint32_t nowMs) {
    gDeferredSettingsBackupState.pendingRequest.store(true, std::memory_order_relaxed);
    gDeferredSettingsBackupState.nextAttemptAtMs = nowMs + SETTINGS_DEFERRED_BACKUP_RETRY_BACKOFF_MS;
}

void clearDeferredBackupRetry() {
    gDeferredSettingsBackupState.nextAttemptAtMs = 0;
}

bool writeDeferredBackupPayloadNow(const SerializedSettingsBackupPayload& payload, StorageManager& storage,
                                  const V1ProfileManager* profiles, BackupAttemptObservation& observation) {
    if (!storage.isReady() || !storage.isSDCard()) {
        observation.outcome = BackupWriteObservation::Unavailable;
        return false;
    }

    fs::FS* fs = storage.getFilesystem();
    if (!fs) {
        return false;
    }

    // Explicit false, same reasoning as backupToSD(): the SettingsBackup writer
    // task is created from serviceDeferredBackup(), which runs in both boot
    // modes, so this can execute with the AP up. It opts out deliberately rather
    // than by reachability.
    StorageManager::SDLockBlocking lock(storage.getSDMutex(), /*checkDmaHeap=*/false);
    PublishBackupBeforeUnlock publishBeforeUnlock{observation};
    if (!lock) {
        return false;
    }

    if (profiles && gDeferredSettingsBackupState.shutdownRequested.load(std::memory_order_acquire)) {
        return false; // Assembly finished, but shutdown precludes starting the rotation.
    }
    if (payload.requestToken == 0 ||
        payload.requestToken != gDeferredSettingsBackupState.requestToken.load(std::memory_order_acquire) ||
        (profiles && payload.observedCatalogRevision != profiles->catalogRevision())) {
        observation.outcome = BackupWriteObservation::Superseded;
        return false; // Rebuild current state; never complete or requeue these old bytes.
    }
    const auto markCompleted = [&]() {
        return payload.markCompleted == nullptr ||
               payload.markCompleted(payload.backupRevision, payload.completionContext);
    };

    if (payload.protectExistingBackupFromProvisionalNvs) {
        PsramJson::Document existingBackup;
        const char* existingBackupPath = nullptr;
        if (loadBestBackupDocument(fs, existingBackup, &existingBackupPath, false)) {
            Serial.printf(
                "[Settings] Restore pending; skipping deferred overwrite of SD backup %s from provisional NVS\n",
                existingBackupPath ? existingBackupPath : "(unknown)");
            const bool completed = markCompleted();
            if (completed) observation.outcome = BackupWriteObservation::Preserved;
            return completed;
        }
        if (anySettingsBackupCandidateMayExist(fs)) {
            Serial.println("[Settings] Restore pending; preserving unreadable SD backup candidate");
            return false;
        }
    }

    if (payload.protectExistingBackupFromUnsafeProfileSnapshot) {
        Serial.println("[Settings] Unsafe profile snapshot; retrying without writing SD backup");
        return false;
    }

    const bool written = writeBackupAtomically(fs, payload) && markCompleted();
    if (written) observation.written(payload);
    return written;
}

bool processDeferredBackupQueueItem(std::unique_ptr<DeferredBackupJob> job, StorageManager& storage) {
    BackupAttemptObservation observation;
    auto& payload = job->payload;
    bool ok = false;
    // Shutdown can begin after dequeue. A Drive request which has not started
    // its SD transaction can keep its durable intent for a later retry.
    const bool stopBeforeAssembly = job->profiles &&
        gDeferredSettingsBackupState.shutdownRequested.load(std::memory_order_acquire);
    if (job->requestToken != gDeferredSettingsBackupState.requestToken.load(std::memory_order_acquire)) {
        observation.outcome = BackupWriteObservation::Superseded;
    } else if (!storage.isReady() || !storage.isSDCard()) {
        observation.outcome = BackupWriteObservation::Unavailable;
    } else if (!stopBeforeAssembly && (!job->settingsToAssemble ||
               buildSerializedSdBackupPayload(payload, *job->settingsToAssemble, *job->profiles, job->snapshotMs))) {
        payload.protectExistingBackupFromProvisionalNvs = job->protectProvisionalNvs;
        payload.backupRevision = job->backupRevision;
        payload.requestToken = job->requestToken;
        payload.observedSettingsRevision = job->settingsRevision;
        payload.observedCatalogRevision = job->catalogRevision;
        payload.markCompleted = job->markCompleted;
        payload.completionContext = job->completionContext;
        ok = writeDeferredBackupPayloadNow(payload, storage, job->profiles, observation);
    }
    if (!ok) {
        gDeferredSettingsBackupState.writerRetryPending.store(true, std::memory_order_relaxed);
    }
    return ok;
}

struct DeferredBackupWriterAdmission {
    DeferredBackupWriterAdmission() {
        gDeferredSettingsBackupState.writerAdmissionsInFlight.fetch_add(1, std::memory_order_acq_rel);
    }

    ~DeferredBackupWriterAdmission() {
        gDeferredSettingsBackupState.writerAdmissionsInFlight.fetch_sub(1, std::memory_order_acq_rel);
    }
};

void discardDeferredBackupJobs() {
    if (gDeferredSettingsBackupState.queue == nullptr) {
        return;
    }

    DeferredBackupJob* snapshot;
    while (xQueueReceive(gDeferredSettingsBackupState.queue, &snapshot, 0) == pdTRUE) {
        if (snapshot->profiles) {
            gDeferredSettingsBackupState.writerRetryPending.store(true, std::memory_order_relaxed);
        }
        delete snapshot;
    }
}

bool deferredBackupWriterQuiesced() {
    return !gDeferredSettingsBackupState.writerActive.load(std::memory_order_acquire) &&
           gDeferredSettingsBackupState.writerAdmissionsInFlight.load(std::memory_order_acquire) == 0 &&
           (gDeferredSettingsBackupState.queue == nullptr ||
            uxQueueMessagesWaiting(gDeferredSettingsBackupState.queue) == 0);
}

bool completeDeferredBackupWriterExit() {
    // A producer that observed this task active keeps an admission token until
    // its payload is queued. Wait for that bounded path before deciding whether
    // this already-allocated task can exit or must reclaim the queue.
    while (gDeferredSettingsBackupState.writerAdmissionsInFlight.load(std::memory_order_acquire) > 0) {
        taskYIELD();
    }

    if (gDeferredSettingsBackupState.shutdownRequested.load(std::memory_order_acquire)) {
        discardDeferredBackupJobs();
    }

    gDeferredSettingsBackupState.writerActive.store(false, std::memory_order_release);

    // Close the small check-to-publish window for a producer that observed the
    // old task active immediately before writerActive became false.
    while (gDeferredSettingsBackupState.writerAdmissionsInFlight.load(std::memory_order_acquire) > 0) {
        taskYIELD();
    }

    if (gDeferredSettingsBackupState.shutdownRequested.load(std::memory_order_acquire)) {
        discardDeferredBackupJobs();
        return false;
    }

    if (gDeferredSettingsBackupState.queue == nullptr ||
        uxQueueMessagesWaiting(gDeferredSettingsBackupState.queue) == 0) {
        return false;
    }

    bool expectedInactive = false;
    return gDeferredSettingsBackupState.writerActive.compare_exchange_strong(expectedInactive, true,
                                                                             std::memory_order_acq_rel);
}

void deferredBackupWriterTaskEntry(void* context) {
    auto& storage = *static_cast<StorageManager*>(context);
    do {
        while (true) {
            if (gDeferredSettingsBackupState.shutdownRequested.load(std::memory_order_acquire)) {
                // Drain queued snapshots on the way out so their heap allocations
                // aren't leaked when we delete the queue from the shutdown caller.
                discardDeferredBackupJobs();
                break;
            }

            DeferredBackupJob* snapshot;
            if (xQueueReceive(gDeferredSettingsBackupState.queue, &snapshot, pdMS_TO_TICKS(1000)) != pdTRUE) {
                continue;
            }

            processDeferredBackupQueueItem(std::unique_ptr<DeferredBackupJob>(snapshot), storage);
            taskYIELD();
        }
    } while (completeDeferredBackupWriterExit());
    vTaskDeleteWithCaps(nullptr);
}

bool ensureDeferredBackupWriterReady(StorageManager& storage) {
    if (gDeferredSettingsBackupState.shutdownRequested.load(std::memory_order_acquire)) {
        // Shutdown has been requested; refuse to spin up (or respawn) the writer.
        return false;
    }

    if (gDeferredSettingsBackupState.queue == nullptr) {
        gDeferredSettingsBackupState.queue = createQueuePreferPsram(
            SETTINGS_DEFERRED_BACKUP_QUEUE_DEPTH, sizeof(DeferredBackupJob*),
            gDeferredSettingsBackupState.queueAllocation);
        if (gDeferredSettingsBackupState.queue == nullptr) {
            Serial.println("[Settings] ERROR: Failed to create deferred backup queue");
            return false;
        }
    }

    bool expectedInactive = false;
    if (gDeferredSettingsBackupState.writerActive.compare_exchange_strong(expectedInactive, true,
                                                                          std::memory_order_acq_rel)) {
        TaskHandle_t createdTask = nullptr;
        const BaseType_t rc = createTaskPinnedToCoreInternalStack(
            deferredBackupWriterTaskEntry, "SettingsBackup", SETTINGS_DEFERRED_BACKUP_WRITER_STACK_SIZE, &storage,
            SETTINGS_DEFERRED_BACKUP_WRITER_PRIORITY, &createdTask, 0);
        if (rc != pdPASS) {
            gDeferredSettingsBackupState.writerActive.store(false, std::memory_order_release);
            Serial.println("[Settings] ERROR: Failed to create deferred backup writer task");
            return false;
        }
    }

    return true;
}

bool enqueueDeferredBackupJob(std::unique_ptr<DeferredBackupJob> snapshot) {
    if (gDeferredSettingsBackupState.queue == nullptr) {
        return false;
    }

    auto* queued = snapshot.get();
    while (xQueueSend(gDeferredSettingsBackupState.queue, &queued, 0) != pdTRUE) {
        DeferredBackupJob* displaced;
        if (xQueueReceive(gDeferredSettingsBackupState.queue, &displaced, 0) != pdTRUE) {
            return false;
        }
        delete displaced;
    }

    snapshot.release(); // The queue owns the pointer after a successful send.
    return true;
}

} // namespace

#ifdef UNIT_TEST
void resetDeferredSettingsBackupStateForTest() {
    {
        BackupObservationLock lock;
        gBackupObservations = BackupObservations{};
    }
    if (gDeferredSettingsBackupState.queue != nullptr) {
        discardDeferredBackupJobs();
        vQueueDelete(gDeferredSettingsBackupState.queue);
    }
    gDeferredSettingsBackupState.queue = nullptr;
    gDeferredSettingsBackupState.writerActive.store(false, std::memory_order_relaxed);
    gDeferredSettingsBackupState.writerAdmissionsInFlight.store(0, std::memory_order_relaxed);
    if (gDeferredSettingsBackupState.queueAllocation.queueBuffer != nullptr) {
        heap_caps_free(gDeferredSettingsBackupState.queueAllocation.queueBuffer);
        gDeferredSettingsBackupState.queueAllocation.queueBuffer = nullptr;
    }
    gDeferredSettingsBackupState.pendingRequest.store(false, std::memory_order_relaxed);
    gDeferredSettingsBackupState.writerRetryPending.store(false, std::memory_order_relaxed);
    gDeferredSettingsBackupState.shutdownRequested.store(false, std::memory_order_relaxed);
    gDeferredSettingsBackupState.driveSnapshotOutstanding.store(false, std::memory_order_relaxed);
    gDeferredSettingsBackupState.requestToken.store(0, std::memory_order_relaxed);
    gDeferredSettingsBackupState.nextAttemptAtMs = 0;
}

bool runDeferredSettingsBackupWriterOnceForTest(StorageManager& storage) {
    if (gDeferredSettingsBackupState.queue == nullptr) {
        return false;
    }

    DeferredBackupJob* snapshot;
    if (xQueueReceive(gDeferredSettingsBackupState.queue, &snapshot, 0) != pdTRUE) {
        return false;
    }
    return processDeferredBackupQueueItem(std::unique_ptr<DeferredBackupJob>(snapshot), storage);
}

size_t deferredSettingsBackupQueueDepthForTest() {
    if (gDeferredSettingsBackupState.queue == nullptr) {
        return 0;
    }
    return static_cast<size_t>(uxQueueMessagesWaiting(gDeferredSettingsBackupState.queue));
}

bool deferredSettingsBackupPendingForTest() {
    return gDeferredSettingsBackupState.pendingRequest.load(std::memory_order_relaxed) ||
           gDeferredSettingsBackupState.writerRetryPending.load(std::memory_order_relaxed);
}
#endif

void shutdownDeferredSettingsBackupWriter(uint32_t timeoutMs) {
    // Signal the writer task to drain and exit. The task's xQueueReceive has a
    // 1-second timeout, so a caller-supplied timeoutMs of <1s may report a
    // timeout even when the task is healthy — pass at least 1500ms when
    // possible.
    gDeferredSettingsBackupState.shutdownRequested.store(true, std::memory_order_release);

    if (deferredBackupWriterQuiesced()) {
        return;
    }

    const uint32_t startMs = millis();
    while (!deferredBackupWriterQuiesced()) {
        if (millis() - startMs > timeoutMs) {
            Serial.println("[Settings] Shutdown timeout waiting for deferred backup writer to exit");
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

void resumeDeferredSettingsBackupWriterAfterAbortedShutdown() {
    gDeferredSettingsBackupState.shutdownRequested.store(false, std::memory_order_release);
}

bool SettingsManager::saveDeferredBackup() {
    if (!persistSettingsWithBackupIntent()) {
        return false;
    }

    clearDeferredPersistState();
    clearLastV1AddressFallback();
    Serial.println("Settings saved atomically");
    requestDeferredBackupFromCurrentState();
    return true;
}

void SettingsManager::requestDeferredBackupFromCurrentState() {
    if (nvsLoadPending_ || ((nvsRecoveryPending_ || profileReferenceRecoveryPending_) && !nvsRecoveryInProgress_)) return;
    publishBackupRequest();
    gDeferredSettingsBackupState.pendingRequest.store(true, std::memory_order_relaxed);
    clearDeferredBackupRetry();
}

bool SettingsManager::deferredBackupPending() const {
    return gDeferredSettingsBackupState.pendingRequest.load(std::memory_order_relaxed) ||
           gDeferredSettingsBackupState.writerRetryPending.load(std::memory_order_relaxed);
}

bool SettingsManager::deferredBackupRetryScheduled() const {
    return gDeferredSettingsBackupState.nextAttemptAtMs != 0;
}

uint32_t SettingsManager::deferredBackupNextAttemptAtMs() const {
    return gDeferredSettingsBackupState.nextAttemptAtMs;
}

SettingsRecoveryStatus SettingsManager::recoveryStatus() const {
    BackupObservations observed;
    {
        BackupObservationLock lock;
        observed = gBackupObservations;
    }
    SettingsRecoveryStatus result;
    result.internalSave = lastInternalSave_;
    result.internalSavePending = deferredPersistPending_;
    result.storageReady = storage_->isReady();
    result.sdMounted = result.storageReady && storage_->isSDCard();
    result.recoveryPending = recoveryPending();
    result.restorePending = restorePending_;
    result.backupQueued = gDeferredSettingsBackupState.pendingRequest.load(std::memory_order_relaxed) ||
                          (gDeferredSettingsBackupState.queue &&
                           uxQueueMessagesWaiting(gDeferredSettingsBackupState.queue) != 0) ||
                          (observed.attemptsInProgress == 0 &&
                           gDeferredSettingsBackupState.driveSnapshotOutstanding.load(std::memory_order_acquire));
    result.backupWriting = observed.attemptsInProgress != 0;
    result.backupRetryPending = gDeferredSettingsBackupState.writerRetryPending.load(std::memory_order_relaxed) ||
                                gDeferredSettingsBackupState.nextAttemptAtMs != 0;
    result.lastAttempt = observed.lastAttempt;
    result.hasWrittenSnapshot = observed.hasWrittenSnapshot;
    result.currentRevision = backupRevisionCounter_;
    result.lastWrittenRevision = observed.writtenSettingsRevision;
    // A matching receipt describes the snapshot written in this boot. It does
    // not identify/recheck the currently inserted card or establish its health.
    result.lastWriteMatchesCurrent = observed.hasWrittenSnapshot && result.sdMounted &&
        !result.internalSavePending && !result.recoveryPending && !result.restorePending &&
        !result.backupQueued && !result.backupWriting && !result.backupRetryPending &&
        observed.lastAttempt == BackupWriteObservation::Written &&
        result.internalSave != SettingsSaveObservation::Failed && profiles_->isReady() &&
        observed.writtenSettingsRevision == backupRevisionCounter_ &&
        observed.writtenCatalogRevision == profiles_->catalogRevision() &&
        observed.writtenRequestToken == gDeferredSettingsBackupState.requestToken.load(std::memory_order_acquire);
    return result;
}

void SettingsManager::serviceDeferredBackup(uint32_t nowMs, BackupAssembly assembly) {
    if (nvsLoadPending_ || ((nvsRecoveryPending_ || profileReferenceRecoveryPending_) && !nvsRecoveryInProgress_)) return;
    // A Drive request must not probe recovery journals while its worker owns
    // the SD catalog lock. Leave the latest durable request pending until then.
    if (assembly == BackupAssembly::Worker &&
        gDeferredSettingsBackupState.driveSnapshotOutstanding.load(std::memory_order_acquire)) return;
    if (gDeferredSettingsBackupState.writerRetryPending.exchange(false, std::memory_order_relaxed)) {
        scheduleDeferredBackupRetry(nowMs);
    }

    if (!gDeferredSettingsBackupState.pendingRequest.load(std::memory_order_relaxed)) {
        return;
    }

    // Keep the durable request pending until SD is available. Internal-only
    // operation cannot use this writer, so do not read profiles or build bytes.
    if (!storage_->isReady() || !storage_->isSDCard()) {
        return;
    }

    const uint32_t retryAtMs = gDeferredSettingsBackupState.nextAttemptAtMs;
    if (retryAtMs != 0 && !isDeferredBackupRetryDue(nowMs, retryAtMs)) {
        return;
    }

    // The catalog may be complete but still belong to a failed restore whose
    // rollback journal is authoritative. Do not enqueue that intermediate state.
    if (!prepareBackupSnapshot()) {
        scheduleDeferredBackupRetry(nowMs);
        return;
    }

    DeferredBackupWriterAdmission writerAdmission;
    if (!ensureDeferredBackupWriterReady(*storage_)) {
        scheduleDeferredBackupRetry(nowMs);
        return;
    }

    auto snapshot = std::unique_ptr<DeferredBackupJob>(new (std::nothrow) DeferredBackupJob);
    if (!snapshot) {
        scheduleDeferredBackupRetry(nowMs);
        return;
    }
    uint32_t catalogRevision;
    if (assembly == BackupAssembly::Worker) {
        // Drive admits only a checked settings copy and catalog generation.
        // The worker traverses the catalog under the profile storage lock and
        // rechecks that generation under the SD writer lock before promotion.
        {
            StorageManager::SDTryLock lock(storage_->getSDMutex(), /*checkDmaHeap=*/false);
            if (!lock || !profiles_->isReady()) {
                scheduleDeferredBackupRetry(nowMs);
                return;
            }
            catalogRevision = profiles_->catalogRevision();
        }
        snapshot->settingsToAssemble.reset(new (std::nothrow) V1Settings);
        if (!snapshot->settingsToAssemble || !snapshot->settingsToAssemble->copyFromChecked(settings_)) {
            scheduleDeferredBackupRetry(nowMs);
            return;
        }
        snapshot->profiles = profiles_;
        gDeferredSettingsBackupState.driveSnapshotOutstanding.store(true, std::memory_order_release);
    } else {
        // Maintenance seals the admitted catalog before a later restore can
        // enter its rollback window. Already sealed bytes stay authoritative.
        if (!buildSerializedSdBackupPayload(snapshot->payload, settings_, *profiles_, nowMs)) {
            scheduleDeferredBackupRetry(nowMs);
            return;
        }
        catalogRevision = profiles_->catalogRevision();
    }

    snapshot->snapshotMs = nowMs;
    snapshot->backupRevision = backupDueRevision_;
    snapshot->requestToken = gDeferredSettingsBackupState.requestToken.load(std::memory_order_acquire);
    snapshot->settingsRevision = backupRevisionCounter_;
    snapshot->catalogRevision = catalogRevision;
    snapshot->protectProvisionalNvs = restorePending_;
    snapshot->markCompleted = markDeferredBackupRevisionCompleted;

    if (!enqueueDeferredBackupJob(std::move(snapshot))) {
        scheduleDeferredBackupRetry(nowMs);
        return;
    }

    gDeferredSettingsBackupState.pendingRequest.store(false, std::memory_order_relaxed);
    clearDeferredBackupRetry();
}
