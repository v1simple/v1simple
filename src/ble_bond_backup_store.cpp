#include "ble_bond_backup_store.h"

#include "storage_manager.h"
#include "ble_bond_backup_writer.h"

#include <Arduino.h>
#include <Preferences.h>
#include <nvs.h>

extern "C" {
#include "nimble/nimble/host/include/host/ble_store.h"
#include "nimble/nimble/host/include/host/ble_sm.h"
}

#include <array>
#include <atomic>
#include <cstring>

namespace {

constexpr const char* kBondRecoveryNamespace = "ble_state";
constexpr const char* kBondRecoveryKey = "bondRestore";
// Absent means this flash has never settled which list is authoritative.
constexpr const char* kBondCardListDueKey = "bondCardDue";
enum class RecoveryState { Ready, Pending, Unavailable };
std::atomic<RecoveryState> gBondRecoveryState{RecoveryState::Ready};
std::atomic<uint32_t> gBondRecoveryEpoch{0};
bool gRestoreAttempted = false;
std::atomic<bool> gCardListDue{false};
bool gCardListSettledBefore = false;
// Adding the card's list to pairings made while it was out.
bool gJoiningCardList = false;
bool gBondTableFull = false;

RecoveryState readRecoveryState() {
    nvs_handle_t handle = 0;
    const esp_err_t opened = nvs_open(kBondRecoveryNamespace, NVS_READONLY, &handle);
    if (opened == ESP_ERR_NVS_NOT_FOUND) return RecoveryState::Ready;
    if (opened != ESP_OK) return RecoveryState::Unavailable;
    uint32_t pending = 0;
    const esp_err_t read = nvs_get_u32(handle, kBondRecoveryKey, &pending);
    nvs_close(handle);
    if (read == ESP_ERR_NVS_NOT_FOUND) return RecoveryState::Ready;
    if (read != ESP_OK || pending > 1) return RecoveryState::Unavailable;
    return pending ? RecoveryState::Pending : RecoveryState::Ready;
}

bool storeRecoveryState(bool pending) {
    Preferences prefs;
    if (!prefs.begin(kBondRecoveryNamespace, false)) return false;
    const bool written = prefs.putUInt(kBondRecoveryKey, pending ? 1u : 0u) == sizeof(uint32_t);
    prefs.end();
    return written && readRecoveryState() == (pending ? RecoveryState::Pending : RecoveryState::Ready);
}

void loadCardListDue() {
    gCardListDue.store(false, std::memory_order_release);
    gCardListSettledBefore = false;
    nvs_handle_t handle = 0;
    const esp_err_t opened = nvs_open(kBondRecoveryNamespace, NVS_READONLY, &handle);
    if (opened == ESP_ERR_NVS_NOT_FOUND) return;
    uint32_t due = 0;
    esp_err_t read = opened;
    if (opened == ESP_OK) {
        read = nvs_get_u32(handle, kBondCardListDueKey, &due);
        nvs_close(handle);
        if (read == ESP_ERR_NVS_NOT_FOUND) return;
    }
    gCardListSettledBefore = true;
    // An unreadable marker cannot authorize replacing the card's list.
    gCardListDue.store(read != ESP_OK || due != 0, std::memory_order_release);
}

void storeCardListDue(bool due) {
    gCardListDue.store(due, std::memory_order_release);
    gCardListSettledBefore = true;
    Preferences prefs;
    const bool stored = prefs.begin(kBondRecoveryNamespace, false) &&
                        prefs.putUInt(kBondCardListDueKey, due ? 1u : 0u) == sizeof(uint32_t);
    prefs.end();
    // A lost clear only repeats an add-missing join on the next boot.
    if (!stored) Serial.println("[BLE] WARN: Card pairing-list marker was not saved");
}

struct BondBackupContents {
    BondBackupHeader header = {};
    std::array<ble_store_value_sec, kMaxBleBondEntries> ourSecs = {};
    std::array<ble_store_value_sec, kMaxBleBondEntries> peerSecs = {};
};

BleBondBackupStatus readBleBondBackup(fs::FS& fs, const char* path, BondBackupContents& contents) {
    if (!path || path[0] == '\0') return BleBondBackupStatus::Unavailable;
    struct stat details {};
    const StoragePathStatus status = storagePathStatus(fs, path, &details);
    if (status == StoragePathStatus::Missing) return BleBondBackupStatus::Missing;
    if (status != StoragePathStatus::Present) return BleBondBackupStatus::Unavailable;
    if (!S_ISREG(details.st_mode) || details.st_size < 0) return BleBondBackupStatus::Unavailable;

    File file = fs.open(path, FILE_READ);
    if (!file) {
        return BleBondBackupStatus::Unavailable;
    }

    // VFS File::size() can retain a default zero after its initial fstat fails.
    // Only the successful authoritative stat above may classify a live backup
    // as malformed and authorize replacement of its committed recovery copy.
    const uint64_t fileSize = static_cast<uint64_t>(details.st_size);
    const size_t maxSize = sizeof(BondBackupHeader) + 2 * kMaxBleBondEntries * sizeof(struct ble_store_value_sec);
    if (fileSize < sizeof(BondBackupHeader) || fileSize > maxSize) {
        file.close();
        Serial.printf("[BLE] Bond backup file size invalid: %u\n", static_cast<unsigned>(fileSize));
        return BleBondBackupStatus::Invalid;
    }

    BondBackupHeader& header = contents.header;
    if (file.read(reinterpret_cast<uint8_t*>(&header), sizeof(header)) != sizeof(header)) {
        file.close();
        return BleBondBackupStatus::Unavailable;
    }

    if (memcmp(header.magic, kBleBondMagic, sizeof(header.magic)) != 0) {
        file.close();
        Serial.println("[BLE] Bond backup magic mismatch");
        return BleBondBackupStatus::Invalid;
    }

    if (header.ourSecCount > kMaxBleBondEntries || header.peerSecCount > kMaxBleBondEntries) {
        file.close();
        Serial.println("[BLE] Bond backup count out of range");
        return BleBondBackupStatus::Invalid;
    }

    const size_t expectedSize = sizeof(BondBackupHeader) + header.ourSecCount * sizeof(struct ble_store_value_sec) +
                                header.peerSecCount * sizeof(struct ble_store_value_sec);
    if (fileSize != expectedSize) {
        file.close();
        Serial.println("[BLE] Bond backup size does not match record counts");
        return BleBondBackupStatus::Invalid;
    }

    auto& ourSecs = contents.ourSecs;
    auto& peerSecs = contents.peerSecs;

    for (uint32_t i = 0; i < header.ourSecCount; ++i) {
        if (file.read(reinterpret_cast<uint8_t*>(&ourSecs[i]), sizeof(ourSecs[i])) != sizeof(ourSecs[i])) {
            file.close();
            return BleBondBackupStatus::Unavailable;
        }
    }

    for (uint32_t i = 0; i < header.peerSecCount; ++i) {
        if (file.read(reinterpret_cast<uint8_t*>(&peerSecs[i]), sizeof(peerSecs[i])) != sizeof(peerSecs[i])) {
            file.close();
            return BleBondBackupStatus::Unavailable;
        }
    }

    file.close();

    return BleBondBackupStatus::Valid;
}

struct ExistingBond {
    const ble_store_value_sec* candidate;
    bool found = false;
};

int findExistingBond(int, union ble_store_value* value, void* context) {
    auto& existing = *static_cast<ExistingBond*>(context);
    if (memcmp(&value->sec.peer_addr, &existing.candidate->peer_addr, sizeof(value->sec.peer_addr)) == 0) {
        existing.found = true;
    }
    return 0;
}

bool restoreBondRecord(int type, const ble_store_value_sec& sec, bool resuming) {
    if (resuming) {
        // Only called once before runtime on a fresh boot. The table therefore
        // represents durable NVS, including any newer pairing after the failed
        // recovery. Do not overwrite its keys with the older SD copy.
        ExistingBond existing{&sec};
        if (ble_store_iterate(type, findExistingBond, &existing) != 0) return false;
        if (existing.found) return true;
    }
    // Only an overflow from this write can excuse its failure during a join.
    gBondTableFull = false;
    const int result = type == BLE_STORE_OBJ_TYPE_OUR_SEC ? ble_store_write_our_sec(&sec)
                                                        : ble_store_write_peer_sec(&sec);
    if (result != 0 && gJoiningCardList && gBondTableFull) {
        // Newer pairings win the limited table. Failing here would repeat on
        // every boot and block later backups and deletion.
        Serial.println("[BLE] Pairing table full; keeping newer pairings over the card's");
        return true;
    }
    if (result != 0) {
        Serial.printf("[BLE] Bond recovery write failed (type=%d error=%d); keeping complete SD backup\n", type, result);
    }
    return result == 0;
}

int restoreBleBondBackupContents(BondBackupContents& contents, bool resuming) {
    const auto& header = contents.header;
    // Mark recovery before touching NimBLE: even a reset after its first
    // successful write must not make a partial NVS table authoritative.
    gRestoreAttempted = true;
    gBondRecoveryState.store(RecoveryState::Pending, std::memory_order_release);
    gBondRecoveryEpoch.fetch_add(1, std::memory_order_acq_rel);
    if (!storeRecoveryState(true)) return -1;
    // Restoring into an empty table is now protected by the recovery marker.
    if (gCardListDue.load(std::memory_order_acquire) && !gJoiningCardList) storeCardListDue(false);
    for (uint32_t i = 0; i < header.ourSecCount; ++i) {
        if (!restoreBondRecord(BLE_STORE_OBJ_TYPE_OUR_SEC, contents.ourSecs[i], resuming)) return -1;
    }
    for (uint32_t i = 0; i < header.peerSecCount; ++i) {
        if (!restoreBondRecord(BLE_STORE_OBJ_TYPE_PEER_SEC, contents.peerSecs[i], resuming)) return -1;
    }
    if (!storeRecoveryState(false)) return -1;
    gBondRecoveryState.store(RecoveryState::Ready, std::memory_order_release);
    gRestoreAttempted = false;
    return static_cast<int>(header.ourSecCount + header.peerSecCount);
}

} // namespace

void initializeBleBondRecovery() {
    gRestoreAttempted = false;
    gJoiningCardList = false;
    loadCardListDue();
    gBondRecoveryState.store(readRecoveryState(), std::memory_order_release);
    if (bleBondRecoveryPending()) {
        Serial.println("[BLE] Bond recovery pending; snapshots and bond deletion deferred");
    }
}

bool bleBondRecoveryPending() {
    return gBondRecoveryState.load(std::memory_order_acquire) != RecoveryState::Ready;
}

uint32_t bleBondRecoveryEpoch() {
    return gBondRecoveryEpoch.load(std::memory_order_acquire);
}

bool bleBondCardListDue() {
    return gCardListDue.load(std::memory_order_acquire);
}

int handleBleBondStoreStatus(ble_store_status_event* event, void* context) {
    // NimBLE's default overflow handler deletes the oldest peer and retries.
    // During recovery that would silently replace a still-needed record.
    if (bleBondRecoveryPending()) {
        gBondTableFull = true;
        return -1;
    }
    return ble_store_util_status_rr(event, context);
}

BleBondBackupStatus inspectBleBondBackup(fs::FS& fs, const char* path) {
    BondBackupContents contents;
    return readBleBondBackup(fs, path, contents);
}

uint64_t identifyBleBondBackup(const BondBackupHeader& header, const ble_store_value_sec* ourSecs,
                               const ble_store_value_sec* peerSecs) {
    // FNV-1a identifies the exact validated archive bytes, including an empty
    // archive. The marker is for accidental removal or substitution of media.
    uint64_t identity = 14695981039346656037ull;
    const auto add = [&identity](const void* data, size_t size) {
        const auto* bytes = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < size; ++i) identity = (identity ^ bytes[i]) * 1099511628211ull;
    };
    add(&header, sizeof(header));
    add(ourSecs, header.ourSecCount * sizeof(ble_store_value_sec));
    add(peerSecs, header.peerSecCount * sizeof(ble_store_value_sec));
    return identity;
}

namespace {

bool readCurrentBackup(StorageManager& storage, BondBackupContents& contents) {
    if (!storage.isReady() || !storage.isSDCard()) return false;
    StorageManager::SDLockBlocking sdLock(storage.getSDMutex());
    fs::FS* sdFs = sdLock ? storage.getFilesystem() : nullptr;
    return sdFs && readBleBondBackup(*sdFs, kBleBondBackupPath, contents) == BleBondBackupStatus::Valid;
}

} // namespace

std::optional<uint64_t> currentBleBondBackupIdentity(StorageManager& storage) {
    BondBackupContents contents;
    if (!readCurrentBackup(storage, contents)) return std::nullopt;
    return identifyBleBondBackup(contents.header, contents.ourSecs.data(), contents.peerSecs.data());
}

bool restoreMatchingBleBondBackup(StorageManager& storage, uint64_t identity) {
    if (gRestoreAttempted || gBondRecoveryState.load(std::memory_order_acquire) == RecoveryState::Unavailable)
        return false;
    BondBackupContents contents;
    if (!readCurrentBackup(storage, contents) ||
        identifyBleBondBackup(contents.header, contents.ourSecs.data(), contents.peerSecs.data()) != identity) return false;
    return restoreBleBondBackupContents(contents, bleBondRecoveryPending()) >= 0;
}

int restoreBleBondBackup(fs::FS& fs, const char* livePath) {
    if (!livePath || livePath[0] == '\0') {
        return -1;
    }

    // NimBLE retains a failed write in RAM. Retrying against that table in the
    // same boot could mistake it for durable progress; retry only after reboot.
    if (gRestoreAttempted || gBondRecoveryState.load(std::memory_order_acquire) == RecoveryState::Unavailable) return -1;
    const bool resuming = bleBondRecoveryPending() || gJoiningCardList;
    BondBackupContents contents;
    const BleBondBackupStatus liveStatus = readBleBondBackup(fs, livePath, contents);
    if (liveStatus == BleBondBackupStatus::Valid) {
        return restoreBleBondBackupContents(contents, resuming);
    }
    // A temporary read failure says nothing about which generation is valid.
    // Restoring .prev here would seed older bonds into NVS, then normal boot
    // would snapshot them over the newer live backup.
    if (liveStatus == BleBondBackupStatus::Unavailable) return -1;

    const String rollbackPath = StorageManager::rollbackPathFor(livePath);
    if (rollbackPath.length() == 0) {
        return -1;
    }

    if (readBleBondBackup(fs, rollbackPath.c_str(), contents) != BleBondBackupStatus::Valid) return -1;
    return restoreBleBondBackupContents(contents, resuming);
}

namespace {

// Only a readable card proves there is no list to wait for.
bool cardHasNoUsableBondBackup(fs::FS& fs) {
    const String rollbackPath = StorageManager::rollbackPathFor(kBleBondBackupPath);
    for (const char* path : {kBleBondBackupPath, rollbackPath.c_str()}) {
        const BleBondBackupStatus status = inspectBleBondBackup(fs, path);
        if (status != BleBondBackupStatus::Missing && status != BleBondBackupStatus::Invalid) return false;
    }
    return true;
}

} // namespace

void restoreOrBackupBleBondsAtBoot(StorageManager& storage, size_t bondCount) {
    // Erased flash has no marker and no pairings. A unit that already has
    // pairings from earlier firmware owns its list.
    if (!gCardListSettledBefore) storeCardListDue(bondCount == 0 && !bleBondRecoveryPending());
    gJoiningCardList = bleBondCardListDue() && bondCount > 0;
    if (bondCount > 0 && !bleBondRecoveryPending() && !gJoiningCardList) {
        // Normal boot captures in memory; filesystem work stays on Core 0.
        enqueueCurrentBleBondBackupSnapshot();
        return;
    }
    // Recovery runs before scanning/connecting. Missing SD must not prevent
    // normal BLE operation; a pending marker survives until a later boot.
    if (storage.isReady() && storage.isSDCard()) {
        StorageManager::SDLockBlocking sdLock(storage.getSDMutex());
        fs::FS* sdFs = sdLock ? storage.getFilesystem() : nullptr;
        if (sdFs) {
            const int restored = restoreBleBondBackup(*sdFs, kBleBondBackupPath);
            if (restored > 0) Serial.printf("[BLE] Restored %d bond(s) from SD backup\n", restored);
            if (bleBondCardListDue() && !bleBondRecoveryPending() &&
                (restored >= 0 || cardHasNoUsableBondBackup(*sdFs))) {
                storeCardListDue(false);
            }
        }
    }
    if (gJoiningCardList && !bleBondCardListDue()) enqueueCurrentBleBondBackupSnapshot();
    gJoiningCardList = false;
    if (bleBondRecoveryPending()) {
        Serial.println("[BLE] Bond recovery unfinished; snapshots and bond deletion deferred until reboot recovery");
    }
}
