/**
 * Settings backup-document parsing and application.
 */

#include <cctype>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <utility>
#include <esp_system.h>
#ifndef UNIT_TEST
#include <esp_mac.h>
#endif

#include "backup_payload_builder.h"
#include "display_visual_contract.h"
#include "json_exact_input.h"
#include "psram_json_document.h"
#include "settings_backup_doc.h"
#include "settings_sanitize.h"
#include "settings_nvs_reader.h"
#include "storage_path_status.h"
#include "v1_settings_json.h"

namespace {

bool exactStringCopy(const String& source, String& destination) {
    destination = source;
    return destination.length() == source.length() && destination == source;
}

bool profileStringFieldsEqual(const V1Profile& lhs, const V1Profile& rhs) {
    return lhs.name == rhs.name && lhs.description == rhs.description;
}

struct RestoreCredentialSnapshot {
    bool passwordPresent[kWifiStaSlotCount] = {};
    String passwordValues[kWifiStaSlotCount];
    bool legacyPasswordPresent = false;
    String legacyPasswordValue;
    bool sdRelevant = false;
    bool sdFilePresent = false;
    String sdFileBytes;
};

bool captureRestoreCredentialSnapshot(StorageManager& storage, RestoreCredentialSnapshot& snapshot,
                                      const V1Settings* settings = nullptr);
bool restoreCredentialSnapshot(StorageManager& storage, const RestoreCredentialSnapshot& snapshot);

} // namespace

bool loadBestBackupDocument(fs::FS* fs, JsonDocument& outDoc, const char** outPath, bool verboseErrors,
                            BackupDocumentLoadStatus* outStatus, bool protectNewerRotationFiles) {
    outDoc.clear();
    if (outStatus) *outStatus = BackupDocumentLoadStatus::NotFound;
    if (outPath) {
        *outPath = nullptr;
    }
    if (!fs) {
        return false;
    }

    int bestScore = -1;
    uint32_t bestContentCrc = 0;
    const char* bestPath = nullptr;
    bool invalidCandidate = false;
    {
        // Candidates may be as large as the shared 128 KiB document limit. Keep the
        // sole scan document in PSRAM and destroy it before loading the winner;
        // never retain a second full String copy in internal SRAM.
        PsramJson::Document candidateDoc;
        for (size_t i = 0; i < SETTINGS_BACKUP_CANDIDATES_COUNT; ++i) {
            const char* candidate = SETTINGS_BACKUP_CANDIDATES[i];
            candidateDoc.clear();
            BackupDocumentLoadStatus candidateStatus = BackupDocumentLoadStatus::Invalid;
            if (!parseBackupFile(fs, candidate, candidateDoc, verboseErrors, &candidateStatus)) {
                const bool newerRotationFile = protectNewerRotationFiles &&
                    candidateStatus == BackupDocumentLoadStatus::NewerSchema &&
                    (!std::strcmp(candidate, SETTINGS_BACKUP_PATH) || !std::strcmp(candidate, SETTINGS_BACKUP_PREV_PATH));
                if (newerRotationFile || candidateStatus == BackupDocumentLoadStatus::MemoryUnavailable ||
                    candidateStatus == BackupDocumentLoadStatus::IoError) {
                    outDoc.clear();
                    if (outStatus) *outStatus = candidateStatus;
                    if (verboseErrors) {
                        Serial.printf("[Settings] Backup candidate unavailable; aborting selection: %s\n", candidate);
                    }
                    return false;
                }
                if (candidateStatus == BackupDocumentLoadStatus::NotFound) continue;
                invalidCandidate = true;
                if (verboseErrors) {
                    Serial.printf("[Settings] WARN: Ignoring invalid backup candidate: %s\n", candidate);
                }
                continue;
            }

            const int score = backupCandidateScore(candidateDoc);
            if (score > bestScore) {
                bestScore = score;
                bestPath = candidate;
                bestContentCrc = BackupPayloadBuilder::computeBackupCrc32(candidateDoc);
            }
        }
    }

    if (bestScore < 0 || !bestPath) {
        if (outStatus && invalidCandidate) *outStatus = BackupDocumentLoadStatus::Invalid;
        return false;
    }

    // Re-read the selected candidate after releasing the scan allocation. A
    // score + canonical content-CRC check makes this two-pass, no-copy choice
    // fail closed if the file changes between reads.
    outDoc.clear();
    BackupDocumentLoadStatus selectedStatus = BackupDocumentLoadStatus::Invalid;
    if (!parseBackupFile(fs, bestPath, outDoc, verboseErrors, &selectedStatus) || outDoc.overflowed() ||
        backupCandidateScore(outDoc) != bestScore ||
        BackupPayloadBuilder::computeBackupCrc32(outDoc) != bestContentCrc) {
        const bool selectedOverflowed = outDoc.overflowed();
        outDoc.clear();
        if (outStatus) {
            *outStatus = selectedOverflowed ? BackupDocumentLoadStatus::MemoryUnavailable
                                            : (selectedStatus == BackupDocumentLoadStatus::Success
                                                   ? BackupDocumentLoadStatus::Invalid
                                                   : selectedStatus);
        }
        if (verboseErrors) {
            Serial.printf("[Settings] Selected backup changed or exhausted PSRAM while loading: %s\n", bestPath);
        }
        return false;
    }

    if (outPath) {
        *outPath = bestPath;
    }
    if (outStatus) *outStatus = BackupDocumentLoadStatus::Success;
    return true;
}

bool parseBoolVariant(const JsonVariantConst& value, bool& out) {
    if (value.isNull()) {
        return false;
    }
    if (value.is<bool>()) {
        out = value.as<bool>();
        return true;
    }
    if (value.is<int>()) {
        out = value.as<int>() != 0;
        return true;
    }
    if (value.is<const char*>()) {
        const JsonString raw = value.as<JsonString>();
        if (!raw || std::strlen(raw.c_str()) != raw.size()) return false;
        size_t first = 0;
        size_t last = raw.size();
        while (first < last && std::isspace(static_cast<unsigned char>(raw.c_str()[first]))) ++first;
        while (last > first && std::isspace(static_cast<unsigned char>(raw.c_str()[last - 1u]))) --last;
        const auto equalsIgnoreCase = [&](const char* expected) {
            const size_t expectedLength = std::strlen(expected);
            if (last - first != expectedLength) return false;
            for (size_t index = 0; index < expectedLength; ++index) {
                if (std::tolower(static_cast<unsigned char>(raw.c_str()[first + index])) !=
                    std::tolower(static_cast<unsigned char>(expected[index]))) return false;
            }
            return true;
        };
        if (equalsIgnoreCase("1") || equalsIgnoreCase("true") || equalsIgnoreCase("on") ||
            equalsIgnoreCase("yes")) {
            out = true;
            return true;
        }
        if (equalsIgnoreCase("0") || equalsIgnoreCase("false") || equalsIgnoreCase("off") ||
            equalsIgnoreCase("no")) {
            out = false;
            return true;
        }
    }
    return false;
}

namespace {

constexpr size_t kMaxEncodedWifiPasswordBytes =
    sizeof("hex:") - 1u + MAX_WIFI_PASSWORD_LEN * 2u;
constexpr size_t kMaxWifiSecretSnapshotBytes = 4096u;

bool decodeObfuscatedChecked(const String& encoded, String& decoded) {
    if (encoded.length() == 0) return false;
    size_t expectedLength = encoded.length();
    if (encoded.startsWith(OBFUSCATION_HEX_PREFIX)) {
        const size_t prefixLength = std::strlen(OBFUSCATION_HEX_PREFIX);
        if (encoded.length() <= prefixLength || ((encoded.length() - prefixLength) & 1u) != 0u) return false;
        expectedLength = (encoded.length() - prefixLength) / 2u;
    }
    decoded = decodeObfuscatedFromStorage(encoded);
    return decoded.length() == expectedLength && decoded.length() > 0 &&
           decoded.length() <= MAX_WIFI_PASSWORD_LEN &&
           std::memchr(decoded.c_str(), '\0', decoded.length()) == nullptr;
}

// Migration can retain a present empty NVS password for an open network.
// Only stored credentials have that representation; an explicit password in
// an incoming backup still has to pass decodeObfuscatedChecked.
bool decodeStoredObfuscatedChecked(const String& encoded, String& decoded) {
    if (encoded.length() == 0) {
        decoded = "";
        return true;
    }
    return decodeObfuscatedChecked(encoded, decoded);
}

bool exactBackupString(JsonVariantConst value, String& output, size_t maxBytes) {
    return exactV1JsonStringChecked(value, output, maxBytes) == ExactV1JsonStringStatus::Valid;
}

bool isTrimmedString(const String& value) {
    if (value.length() == 0) return true;
    return !std::isspace(static_cast<unsigned char>(value[0])) &&
           !std::isspace(static_cast<unsigned char>(value[value.length() - 1u]));
}

struct PreparedWifiStaSlot {
    bool present = false;
    bool configured = false;
    WifiStaSlot slot;
    bool hasPasswordObf = false;
    String passwordObf;
};

struct PreparedNetworkFields {
    bool hasApPassword = false;
    String apPassword;
    bool hasApSsid = false;
    String apSsid;
    bool hasWifiClientEnabled = false;
    bool wifiClientEnabled = false;
    bool hasSlotDocument = false;
    PreparedWifiStaSlot slots[kWifiStaSlotCount];
    bool hasLegacySsid = false;
    String legacySsid;
    bool hasWifiClientPasswordObf = false;
    String wifiClientPasswordObf;
    bool hasLegacyStationPassword = false;
    String legacyStationPasswordObf;
    bool hasProxyName = false;
    String proxyName;
    char proxyDisplayLabel[kMaxProxyDisplayLabelLength + 1]{};
    bool hasLastV1Address = false;
    String lastV1Address;
    bool mutatesCredentials = false;
};

bool prepareNetworkFields(const JsonDocument& doc, BackupRestoreScope scope, PreparedNetworkFields& prepared) {
    if (!doc["apPassword"].isUnbound() && !doc["apPassword"].isNull()) {
        String encoded;
        String decoded;
        if (!exactBackupString(doc["apPassword"], encoded, kMaxEncodedWifiPasswordBytes) ||
            !decodeObfuscatedChecked(encoded, decoded) || decoded.length() < MIN_AP_PASSWORD_LEN) return false;
        prepared.hasApPassword = true;
        prepared.apPassword = std::move(decoded);
    }
    if (!doc["apSSID"].isUnbound() && !doc["apSSID"].isNull()) {
        String value;
        if (!exactBackupString(doc["apSSID"], value, MAX_WIFI_SSID_LEN)) return false;
        if (value.length() == 0) value = "V1-Simple";
        if (value.length() == 0) return false;
        prepared.hasApSsid = true;
        prepared.apSsid = std::move(value);
    }
    if (!doc["wifiClientEnabled"].isUnbound() && !doc["wifiClientEnabled"].isNull()) {
        if (!parseBoolVariant(doc["wifiClientEnabled"], prepared.wifiClientEnabled)) return false;
        prepared.hasWifiClientEnabled = true;
    }

    if (!doc["wifiStaSlots"].isUnbound() && !doc["wifiStaSlots"].isNull()) {
        if (!doc["wifiStaSlots"].is<JsonArrayConst>()) return false;
        prepared.hasSlotDocument = true;
        bool seen[kWifiStaSlotCount] = {};
        for (JsonVariantConst value : doc["wifiStaSlots"].as<JsonArrayConst>()) {
            if (!value.is<JsonObjectConst>()) return false;
            const JsonObjectConst source = value.as<JsonObjectConst>();
            if (!source["index"].is<int>() || !source["ssid"].is<const char*>()) return false;
            const int rawIndex = source["index"].as<int>();
            if (rawIndex < 0 || rawIndex >= static_cast<int>(kWifiStaSlotCount) || seen[rawIndex]) return false;
            seen[rawIndex] = true;
            PreparedWifiStaSlot& target = prepared.slots[static_cast<size_t>(rawIndex)];
            target.present = true;
            if (!exactBackupString(source["ssid"], target.slot.ssid, MAX_WIFI_SSID_LEN)) return false;
            target.configured = target.slot.ssid.length() > 0;
            for (const auto& other : prepared.slots) {
                if (&other != &target && other.configured && other.slot.ssid == target.slot.ssid) return false;
            }

            if (!source["label"].isUnbound() && !source["label"].isNull()) {
                if (!exactBackupString(source["label"], target.slot.label, MAX_WIFI_STA_LABEL_LEN) ||
                    !isTrimmedString(target.slot.label)) return false;
            }
            if (target.configured && target.slot.label.length() == 0) {
                if (rawIndex == 0) {
                    target.slot.label = "Saved";
                } else if (!exactStringCopy(target.slot.ssid, target.slot.label)) {
                    return false;
                }
            }
            target.slot.priority = source["priority"].is<int>()
                                       ? clampU8(source["priority"].as<int>(), 0, 255)
                                       : static_cast<uint8_t>(rawIndex);
            if (!source["priority"].isUnbound() && !source["priority"].isNull() &&
                !source["priority"].is<int>()) return false;
            if (source["lastConnectedAtSec"].is<uint32_t>()) {
                // v21 retains this historical field name. Treat its value as
                // an opaque logical order token; older uptime-derived values
                // preserve their numeric order until new connections advance
                // above them.
                target.slot.lastConnectedAtSec = source["lastConnectedAtSec"].as<uint32_t>();
            } else if (source["lastConnectedAtSec"].is<int>()) {
                target.slot.lastConnectedAtSec =
                    static_cast<uint32_t>(std::max(0, source["lastConnectedAtSec"].as<int>()));
            } else if (!source["lastConnectedAtSec"].isUnbound() && !source["lastConnectedAtSec"].isNull()) {
                return false;
            }
            if (!source["passwordObf"].isUnbound() && !source["passwordObf"].isNull()) {
                String decoded;
                if (!exactBackupString(source["passwordObf"], target.passwordObf,
                                       kMaxEncodedWifiPasswordBytes) ||
                    !decodeObfuscatedChecked(target.passwordObf, decoded)) return false;
                target.hasPasswordObf = true;
            }
        }
    }

    const auto prepareLegacySsid = [&](const char* key, String& value) {
        if (doc[key].isUnbound() || doc[key].isNull()) return true;
        return exactBackupString(doc[key], value, MAX_WIFI_SSID_LEN);
    };
    String wifiClientSsid;
    String stationSsid;
    if (!prepareLegacySsid("wifiClientSSID", wifiClientSsid) ||
        !prepareLegacySsid("stationSSID", stationSsid)) return false;
    if (wifiClientSsid.length() > 0 || stationSsid.length() > 0) {
        prepared.hasLegacySsid = true;
        prepared.legacySsid = wifiClientSsid.length() > 0 ? std::move(wifiClientSsid) : std::move(stationSsid);
    }
    if (!doc["wifiClientPasswordObf"].isUnbound() && !doc["wifiClientPasswordObf"].isNull()) {
        String decoded;
        if (!prepared.hasLegacySsid ||
            !exactBackupString(doc["wifiClientPasswordObf"], prepared.wifiClientPasswordObf,
                               kMaxEncodedWifiPasswordBytes) ||
            !decodeObfuscatedChecked(prepared.wifiClientPasswordObf, decoded)) return false;
        prepared.hasWifiClientPasswordObf = true;
    }
    if (!doc["stationPassword"].isUnbound() && !doc["stationPassword"].isNull()) {
        String plain;
        if (!prepared.hasLegacySsid ||
            !exactBackupString(doc["stationPassword"], plain, MAX_WIFI_PASSWORD_LEN) || plain.length() == 0 ||
            !encodeObfuscatedForStorage(plain, prepared.legacyStationPasswordObf)) return false;
        prepared.hasLegacyStationPassword = true;
    }
    if (prepared.hasSlotDocument && prepared.hasLegacySsid &&
        (prepared.hasWifiClientPasswordObf || prepared.hasLegacyStationPassword)) {
        int primary = -1;
        for (size_t index = 0; index < kWifiStaSlotCount; ++index) {
            if (!prepared.slots[index].configured) continue;
            if (primary < 0 || prepared.slots[index].slot.priority < prepared.slots[primary].slot.priority ||
                (prepared.slots[index].slot.priority == prepared.slots[primary].slot.priority &&
                 prepared.slots[index].slot.lastConnectedAtSec >
                     prepared.slots[primary].slot.lastConnectedAtSec)) {
                primary = static_cast<int>(index);
            }
        }
        if (primary < 0 || prepared.slots[primary].slot.ssid != prepared.legacySsid) return false;
    }

    if (scope == BackupRestoreScope::Full) {
        if (!doc["proxyName"].isUnbound() && !doc["proxyName"].isNull()) {
            if (!exactBackupString(doc["proxyName"], prepared.proxyName, MAX_PROXY_NAME_LEN)) return false;
            if (prepared.proxyName.length() == 0) prepared.proxyName = "V1-Proxy";
            if (prepared.proxyName.length() == 0) return false;
            prepared.hasProxyName = true;
        }
        if (!doc["proxyDisplayLabel"].isUnbound()) {
            const JsonString text = doc["proxyDisplayLabel"].as<JsonString>();
            if (!normalizeProxyDisplayLabel(text.c_str(), text.size(), prepared.proxyDisplayLabel)) return false;
        }
        if (!doc["lastV1Address"].isUnbound() && !doc["lastV1Address"].isNull()) {
            if (!exactBackupString(doc["lastV1Address"], prepared.lastV1Address, 32)) return false;
            String sanitized = sanitizeLastV1AddressValue(prepared.lastV1Address);
            if (sanitized.length() != prepared.lastV1Address.length() || sanitized != prepared.lastV1Address) return false;
            prepared.hasLastV1Address = true;
        }
    }
    prepared.mutatesCredentials = prepared.hasSlotDocument || prepared.hasLegacySsid ||
                                   prepared.hasWifiClientPasswordObf || prepared.hasLegacyStationPassword;
    return true;
}

} // namespace

// Snapshot of the password each slot held (keyed by that slot's SSID) taken
// before a restore wipes them, so passwords survive a sanitized backup (one
// exported without passwordObf) whose slots keep the same network names.
// Explicit passwordObf entries in the backup always win over the snapshot.
struct StoredSlotPasswordSnapshot {
    String ssid;
    String passwordObf;
    bool present = false;
};

bool snapshotWifiStaSlotPasswords(const V1Settings& settings, StorageManager& storage,
                                  StoredSlotPasswordSnapshot (&snapshot)[kWifiStaSlotCount]) {
    for (size_t i = 0; i < kWifiStaSlotCount; ++i) {
        if (!exactStringCopy(settings.wifiStaSlots[i].ssid, snapshot[i].ssid)) return false;
        if (snapshot[i].ssid.length() == 0) continue;
        String decoded;
        if (!readRecoverableWifiPassword(storage, i, settings, snapshot[i].passwordObf,
                                        snapshot[i].present) ||
            (snapshot[i].present && !decodeStoredObfuscatedChecked(snapshot[i].passwordObf, decoded))) return false;
    }
    return true;
}

bool clearWifiStaSlotPasswordsForRestore(StorageManager& storage, bool clearSdSecret) {
    Preferences prefs;
    if (!prefs.begin(WIFI_CLIENT_NS, false)) {
        return false;
    }
    bool cleared = true;
    for (size_t i = 0; i < kWifiStaSlotCount; ++i) {
        cleared = writeCheckedNvsString(prefs, WIFI_CLIENT_NS, kNvsWifiStaSlotPassword[i], false, "") && cleared;
    }
    cleared = writeCheckedNvsString(prefs, WIFI_CLIENT_NS, kNvsWifiPassword, false, "") && cleared;
    prefs.end();
    if (clearSdSecret) {
        cleared = clearWifiClientSecretFromSD(storage) && cleared;
    }
    return cleared;
}

bool applyPreparedWifiStaSlots(PreparedNetworkFields& prepared, V1Settings& settings, StorageManager& storage,
                               bool clearSdSecret) {
    if (!prepared.hasSlotDocument) return false;
    StoredSlotPasswordSnapshot storedPasswords[kWifiStaSlotCount];
    if (!snapshotWifiStaSlotPasswords(settings, storage, storedPasswords)) {
        return false;
    }

    const String* finalPasswords[kWifiStaSlotCount] = {};
    for (size_t index = 0; index < kWifiStaSlotCount; ++index) {
        PreparedWifiStaSlot& incoming = prepared.slots[index];
        if (!incoming.configured) continue;
        if (incoming.hasPasswordObf) {
            finalPasswords[index] = &incoming.passwordObf;
            continue;
        }
        // Keep slot identity on an older duplicate. Moving a name is safe only
        // when exactly one old slot supplied that network.
        if (storedPasswords[index].ssid == incoming.slot.ssid) {
            if (storedPasswords[index].present) finalPasswords[index] = &storedPasswords[index].passwordObf;
            continue;
        }
        for (size_t oldIndex = 0; oldIndex < kWifiStaSlotCount; ++oldIndex) {
            if (storedPasswords[oldIndex].ssid != incoming.slot.ssid) continue;
            if (otherWifiSlotUsesSsid(settings.wifiStaSlots, oldIndex, incoming.slot.ssid)) return false;
            if (storedPasswords[oldIndex].present) finalPasswords[index] = &storedPasswords[oldIndex].passwordObf;
            break;
        }
    }

    if (prepared.hasWifiClientPasswordObf || prepared.hasLegacyStationPassword) {
        // Legacy top-level credentials name the primary network, which need
        // not occupy slot zero in a mixed legacy/slot document.
        int primary = -1;
        for (size_t index = 0; index < kWifiStaSlotCount; ++index) {
            const PreparedWifiStaSlot& candidate = prepared.slots[index];
            if (!candidate.configured) continue;
            if (primary < 0 || candidate.slot.priority < prepared.slots[primary].slot.priority ||
                (candidate.slot.priority == prepared.slots[primary].slot.priority &&
                 candidate.slot.lastConnectedAtSec > prepared.slots[primary].slot.lastConnectedAtSec)) {
                primary = static_cast<int>(index);
            }
        }
        if (primary < 0) return false;
        finalPasswords[primary] = prepared.hasLegacyStationPassword ? &prepared.legacyStationPasswordObf
                                                                   : &prepared.wifiClientPasswordObf;
    }

    if (!clearWifiStaSlotPasswordsForRestore(storage, clearSdSecret)) {
        return false;
    }

    for (size_t i = 0; i < kWifiStaSlotCount; ++i) {
        settings.wifiStaSlots[i] = WifiStaSlot();
    }

    bool restoredAny = false;
    for (size_t index = 0; index < kWifiStaSlotCount; ++index) {
        PreparedWifiStaSlot& incoming = prepared.slots[index];
        if (!incoming.configured) continue;
        settings.wifiStaSlots[index] = std::move(incoming.slot);
        if (finalPasswords[index] && !storeWifiClientPasswordObfToNvs(*finalPasswords[index], index)) return false;
        restoredAny = true;
    }

    if (restoredAny && !settings.wifiClientEnabled && !prepared.hasWifiClientEnabled) {
        settings.wifiClientEnabled = true;
    }
    if (!settings.refreshWifiClientAliasFromSlots()) return false;

    if (clearSdSecret) {
        for (size_t index = 0; index < kWifiStaSlotCount; ++index) {
            const String* encoded = finalPasswords[index];
            if (settings.wifiStaSlots[index].isConfigured() && encoded &&
                !saveWifiClientSecretToSD(storage, index, settings.wifiStaSlots[index].ssid, *encoded)) return false;
        }
    }
    return true;
}

namespace {

void restoreBackupBool(const JsonDocument& doc, const char* key, bool& target) {
    bool parsed = false;
    if (parseBoolVariant(doc[key], parsed)) target = parsed;
}

void applyBackupSignalBarColors(const JsonDocument& doc, V1Settings& settings) {
    const int backupVersion = backupDocumentVersion(doc);
    bool haveDirect = false;
    for (int i = 0; i < 6; ++i) {
        const char* key = DisplaySettingsContract::kBars[i].backupKey;
        haveDirect = haveDirect || doc[key].is<int>();
    }
    bool haveSegments = false;
    for (int i = 0; i < 8; ++i) {
        const char* key = DisplaySettingsContract::kLegacyBars[i].backupKey;
        haveSegments = haveSegments || doc[key].is<int>();
    }
    if ((backupVersion >= 19 || !haveSegments) && haveDirect) {
        for (int i = 0; i < 6; ++i) {
            const char* key = DisplaySettingsContract::kBars[i].backupKey;
            if (doc[key].is<int>()) settings.colorBars[i] = sanitizeRgb565Color(doc[key], DisplaySettingsContract::kBarDefaults[i]);
        }
    } else if (haveSegments) {
        uint16_t segments[8];
        DisplayVisualContract::expandSixBarColorsToEight(settings.colorBars, segments);
        for (int i = 0; i < 8; ++i) {
            const char* key = DisplaySettingsContract::kLegacyBars[i].backupKey;
            if (doc[key].is<int>()) segments[i] = sanitizeRgb565Color(doc[key], segments[i]);
        }
        DisplayVisualContract::collapseEightBarColorsToSix(segments, settings.colorBars);
    }
}

} // namespace

bool applyPreparedNetworkFields(const JsonDocument& doc, PreparedNetworkFields& prepared, V1Settings& settings,
                                StorageManager& storage, BackupRestoreScope scope, bool clearSdSecret) {
    const bool synchronizeSecrets = clearSdSecret && prepared.mutatesCredentials;
    if (synchronizeSecrets && !storage.isReady()) {
        return false;
    }
    // Healthy LittleFS fallback still restores NVS credentials; only their
    // optional SD mirror is absent. Errors accessing selected SD remain failures.
    const bool synchronizeSdSecrets = synchronizeSecrets && storage.isSDCard();
    if (prepared.hasApPassword) settings.apPassword = std::move(prepared.apPassword);
    if (prepared.hasApSsid) settings.apSSID = std::move(prepared.apSsid);
    if (prepared.hasWifiClientEnabled) settings.wifiClientEnabled = prepared.wifiClientEnabled;
    // Legacy single-network imports follow the same preservation and clearing
    // rules as slot documents, including same-SSID credentials outside NVS.
    if (!prepared.hasSlotDocument && prepared.hasLegacySsid) {
        prepared.hasSlotDocument = true;
        PreparedWifiStaSlot& legacy = prepared.slots[0];
        legacy.present = true;
        legacy.configured = true;
        legacy.slot.ssid = std::move(prepared.legacySsid);
        legacy.slot.label = "Saved";
        if (legacy.slot.label != "Saved") return false;
        legacy.slot.priority = 0;
    }
    if (prepared.hasSlotDocument &&
        !applyPreparedWifiStaSlots(prepared, settings, storage, synchronizeSdSecrets)) return false;
    if (!settings.refreshWifiClientAliasFromSlots()) return false;

    if (scope == BackupRestoreScope::Full) {
        restoreBackupBool(doc, "proxyBLE", settings.proxyBLE);
        if (prepared.hasProxyName) settings.proxyName = std::move(prepared.proxyName);
        if (prepared.proxyDisplayLabel[0]) {
            settings.proxyDisplayLabel = prepared.proxyDisplayLabel;
            if (settings.proxyDisplayLabel != prepared.proxyDisplayLabel) return false;
        }
        if (prepared.hasLastV1Address) settings.lastV1Address = std::move(prepared.lastV1Address);
        if (doc["autoPowerOffMinutes"].is<int>())
            settings.autoPowerOffMinutes = clampU8(doc["autoPowerOffMinutes"], 0, 60);
        if (doc["apTimeoutMinutes"].is<int>())
            settings.apTimeoutMinutes = clampApTimeoutValue(doc["apTimeoutMinutes"]);
    }

    return true;
}

bool applyBackupNetworkFields(const JsonDocument& doc, V1Settings& settings, StorageManager& storage,
                              BackupRestoreScope scope, bool clearSdSecret) {
    PreparedNetworkFields prepared;
    if (!prepareNetworkFields(doc, scope, prepared)) return false;
    V1Settings before;
    RestoreCredentialSnapshot credentialsBefore;
    if (!before.copyFromChecked(settings) ||
        (prepared.mutatesCredentials && !captureRestoreCredentialSnapshot(storage, credentialsBefore, &settings))) return false;
    if (applyPreparedNetworkFields(doc, prepared, settings, storage, scope, clearSdSecret)) return true;
    settings = std::move(before);
    if (prepared.mutatesCredentials && !restoreCredentialSnapshot(storage, credentialsBefore)) {
        Serial.println("[Settings] ERROR: Network fallback credential rollback incomplete");
    }
    return false;
}

void applyBackupDisplayFields(const JsonDocument& doc, V1Settings& settings, BackupRestoreScope scope) {
    const bool full = scope == BackupRestoreScope::Full;
    const auto& brightness = DisplaySettingsContract::kBrightness;
    if ((full || brightness.criticalRecovery) && doc[brightness.backupKey].is<int>()) {
        settings.*(brightness.value) = clampU8(doc[brightness.backupKey],
            DisplaySettingsContract::kBrightnessMin, DisplaySettingsContract::kBrightnessMax);
    }
    DisplaySettingsContract::forEachColor([&](const DisplaySettingsContract::DisplayField<uint16_t>& field) {
        if (!full && !field.criticalRecovery) return;
        const char* key = field.backupKey;
        if (!doc[key].is<int>() && field.legacyBackupKey) key = field.legacyBackupKey;
        if (doc[key].is<int>()) settings.*(field.value) = sanitizeRgb565Color(doc[key], field.defaultValue);
    });
    if (full) applyBackupSignalBarColors(doc, settings);
    for (const auto& field : DisplaySettingsContract::kFlags) {
        if (full || field.criticalRecovery) restoreBackupBool(doc, field.backupKey, settings.*(field.value));
    }
}

void applyBackupAudioFields(const JsonDocument& doc, V1Settings& settings, BackupRestoreScope scope) {
    if (scope == BackupRestoreScope::Full) {
        if (doc["voiceAlertMode"].is<int>()) settings.voiceAlertMode = clampVoiceAlertModeValue(doc["voiceAlertMode"]);
        restoreBackupBool(doc, "voiceDirectionEnabled", settings.voiceDirectionEnabled);
        restoreBackupBool(doc, "announceBogeyCount", settings.announceBogeyCount);
        restoreBackupBool(doc, "muteVoiceIfVolZero", settings.muteVoiceIfVolZero);
        if (doc["voiceVolume"].is<int>()) settings.voiceVolume = clampU8(doc["voiceVolume"], 0, 100);
        restoreBackupBool(doc, "announceSecondaryAlerts", settings.announceSecondaryAlerts);
        restoreBackupBool(doc, "secondaryLaser", settings.secondaryLaser);
        restoreBackupBool(doc, "secondaryKa", settings.secondaryKa);
        restoreBackupBool(doc, "secondaryK", settings.secondaryK);
        restoreBackupBool(doc, "secondaryX", settings.secondaryX);
        restoreBackupBool(doc, "alertVolumeFadeEnabled", settings.alertVolumeFadeEnabled);
        if (doc["alertVolumeFadeDelaySec"].is<int>()) settings.alertVolumeFadeDelaySec = clampU8(doc["alertVolumeFadeDelaySec"], 1, 10);
        if (doc["alertVolumeFadeVolume"].is<int>()) settings.alertVolumeFadeVolume = clampU8(doc["alertVolumeFadeVolume"], 1, 9);
        restoreBackupBool(doc, "speedMuteVoice", settings.speedMuteVoice);
    }
    restoreBackupBool(doc, "speedMuteEnabled", settings.speedMuteEnabled);
    if (doc["speedMuteThresholdMph"].is<int>()) settings.speedMuteThresholdMph = clampU8(doc["speedMuteThresholdMph"], 5, 60);
    if (doc["speedMuteHysteresisMph"].is<int>()) settings.speedMuteHysteresisMph = clampU8(doc["speedMuteHysteresisMph"], 1, 10);
    if (doc["speedMuteVolume"].is<int>()) {
        const int raw = doc["speedMuteVolume"].as<int>();
        settings.speedMuteVolume = (raw >= 0 && raw <= 9) ? static_cast<uint8_t>(raw) : 0;
    }
    restoreBackupBool(doc, "stealthEnabled", settings.stealthEnabled);
}

struct PreparedProfileSlotFields {
    bool hasProfileName[3] = {};
    String profileNames[3];
    bool hasDisplayName[3] = {};
    String displayNames[3];
};

void applyBackupProfileSlotFields(const JsonDocument& doc, V1Settings& settings, BackupRestoreScope scope,
                                  PreparedProfileSlotFields& prepared,
                                  SettingsBackupScope documentScope = SettingsBackupScope::Full) {
    restoreBackupBool(doc, "autoPushEnabled", settings.autoPushEnabled);
    if (doc["autoPushProfileSchemaVersion"].is<int>()) {
        const int version = doc["autoPushProfileSchemaVersion"].as<int>();
        settings.autoPushProfileSchemaVersion =
            isVersionedV1ProfileSchema(version)
                ? V1_PROFILE_SCHEMA_VERSION
                : 0;
    } else {
        // Partial imports may clear an individual modifier on current slots.
        // Only legacy commands or a full legacy slot record require migration.
        const JsonVariantConst mode = doc["slot0Mode"];
        const JsonVariantConst volume = doc["slot0Volume"];
        bool dark = false;
        const bool hasDark = parseBoolVariant(doc["slot0DarkMode"], dark);
        if (doc["profiles"].is<JsonArrayConst>() ||
            (mode.is<int>() && volume.is<int>() && hasDark) ||
            (mode.is<int>() && normalizeV1ModeValue(mode) != V1_MODE_UNKNOWN) ||
            (volume.is<int>() && clampSlotVolumeValue(volume) != 0xFF) || dark) {
            settings.autoPushProfileSchemaVersion = 0;
        }
    }
    if (doc["activeSlot"].is<int>()) settings.activeSlot = std::max(0, std::min(doc["activeSlot"].as<int>(), 2));
    for (int i = 0; i < 3; ++i) {
        auto slot = settings.autoPushSlotView(i);
        char modeKey[16];
        std::snprintf(modeKey, sizeof(modeKey), "slot%dMode", i);
        if (prepared.hasProfileName[i]) slot.config.profileName = std::move(prepared.profileNames[i]);
        if (doc[modeKey].is<int>()) slot.config.mode = normalizeV1ModeValue(doc[modeKey]);
    }
    if (scope != BackupRestoreScope::Full) return;
    // Legacy backups owned the volume pair and dark-mode value, but had no
    // override flags. A partial import only replaces the fields it contains.
    const bool explicitModifiers =
        documentScope == SettingsBackupScope::ProfilesOnly || backupDocumentVersion(doc) >= 22;
    static constexpr uint16_t colorDefaults[] = {0x400A, 0x07E0, 0x8410};
    for (int i = 0; i < 3; ++i) {
        auto slot = settings.autoPushSlotView(i);
        char key[24];
        std::snprintf(key, sizeof(key), "slot%dName", i);
        if (prepared.hasDisplayName[i]) slot.name = std::move(prepared.displayNames[i]);
        std::snprintf(key, sizeof(key), "slot%dColor", i); if (doc[key].is<int>()) slot.color = sanitizeRgb565Color(doc[key], colorDefaults[i]);
        std::snprintf(key, sizeof(key), "slot%dVolume", i);
        const JsonVariantConst volume = doc[key];
        std::snprintf(key, sizeof(key), "slot%dMuteVolume", i);
        const JsonVariantConst muted = doc[key];
        if (volume.is<int>()) slot.volume = clampSlotVolumeValue(volume);
        if (muted.is<int>()) slot.muteVolume = clampSlotVolumeValue(muted);
        std::snprintf(key, sizeof(key), "slot%dDarkMode", i);
        const bool hasDarkMode = parseBoolVariant(doc[key], slot.darkMode);
        if (explicitModifiers) {
            std::snprintf(key, sizeof(key), "slot%dVolumeOverride", i);
            restoreBackupBool(doc, key, slot.volumeOverride);
            std::snprintf(key, sizeof(key), "slot%dDarkModeOverride", i);
            restoreBackupBool(doc, key, slot.darkModeOverride);
        } else {
            if (volume.is<int>() || muted.is<int>()) slot.volumeOverride = false;
            if (hasDarkMode) slot.darkModeOverride = false;
        }
        std::snprintf(key, sizeof(key), "slot%dMuteToZero", i); restoreBackupBool(doc, key, slot.muteToZero);
        std::snprintf(key, sizeof(key), "slot%dAlertPersist", i); if (doc[key].is<int>()) slot.alertPersist = clampU8(doc[key], 0, 5);
        std::snprintf(key, sizeof(key), "slot%dPriorityArrow", i); restoreBackupBool(doc, key, slot.priorityArrow);
        sanitizeSlotVolumePair(slot.volume, slot.muteVolume);
    }
}

bool prepareProfileSlotStrings(const JsonDocument& doc, PreparedProfileSlotFields& prepared) {
    for (int slot = 0; slot < 3; ++slot) {
        char key[24];
        std::snprintf(key, sizeof(key), "slot%dProfileName", slot);
        if (!doc[key].isUnbound()) {
            if (exactV1JsonStringChecked(doc[key], prepared.profileNames[slot], MAX_PROFILE_NAME_LEN) !=
                ExactV1JsonStringStatus::Valid) return false;
            if (prepared.profileNames[slot].length() > 0) {
                String canonical;
                if (canonicalizeProfileName(prepared.profileNames[slot], canonical) !=
                        ProfileNameStatus::Valid || canonical != prepared.profileNames[slot]) return false;
            }
            prepared.hasProfileName[slot] = true;
        }
        std::snprintf(key, sizeof(key), "slot%dName", slot);
        if (!doc[key].isUnbound()) {
            if (exactV1JsonStringChecked(doc[key], prepared.displayNames[slot], MAX_SLOT_NAME_LEN) !=
                ExactV1JsonStringStatus::Valid) return false;
            prepared.hasDisplayName[slot] = true;
        }
    }
    return true;
}

bool applyBackupProfileSlotFields(const JsonDocument& doc, V1Settings& settings, BackupRestoreScope scope) {
    PreparedProfileSlotFields prepared;
    if (!prepareProfileSlotStrings(doc, prepared)) return false;
    applyBackupProfileSlotFields(doc, settings, scope, prepared);
    return true;
}

namespace {

struct PreparedObdFields {
    bool hasSavedName = false;
    String savedName;
    bool hasSavedAddress = false;
    String savedAddress;
};

// A full restore keeps the pre-restore settings and every validated external
// field alive until the NVS settings generation commits or rollback completes.
// Keeping that bounded transaction state on the loopTask stack made the fresh-NVS
// restore path retain more than a kilobyte before entering profile storage.
// Allocate it as one nothrow candidate instead; publication and rollback still
// use the same validated objects and fail before any mutation when unavailable.
struct RestoreApplyStaging {
    V1Settings settingsBefore;
    std::vector<V1Profile> incomingProfiles;
    std::vector<V1Profile> profilesBefore;
    PreparedProfileSlotFields preparedSlots;
    PreparedNetworkFields preparedNetwork;
    PreparedObdFields preparedObd;
    RestoreCredentialSnapshot credentialsBefore;
};

bool prepareObdFields(const JsonDocument& doc, PreparedObdFields& prepared) {
    if (!doc["obdSavedName"].isUnbound() && !doc["obdSavedName"].isNull()) {
        if (!exactBackupString(doc["obdSavedName"], prepared.savedName, 32) ||
            !isTrimmedString(prepared.savedName)) return false;
        prepared.hasSavedName = true;
    }
    if (!doc["obdSavedAddress"].isUnbound() && !doc["obdSavedAddress"].isNull()) {
        if (!exactBackupString(doc["obdSavedAddress"], prepared.savedAddress, 17) ||
            !isValidBleAddress(prepared.savedAddress)) return false;
        prepared.hasSavedAddress = true;
    }
    return true;
}

void applyPreparedObdFields(const JsonDocument& doc, V1Settings& settings, BackupRestoreScope scope,
                            PreparedObdFields& prepared) {
    restoreBackupBool(doc, "obdEnabled", settings.obdEnabled);
    if (prepared.hasSavedName) settings.obdSavedName = std::move(prepared.savedName);
    if (scope != BackupRestoreScope::Full) return;
    if (prepared.hasSavedAddress) settings.obdSavedAddress = std::move(prepared.savedAddress);
    if (doc["obdSavedAddrType"].is<int>()) settings.obdSavedAddrType = clampU8(doc["obdSavedAddrType"], 0, 1);
    if (doc["obdMinRssi"].is<int>()) settings.obdMinRssi = static_cast<int8_t>(std::max(-100, std::min(doc["obdMinRssi"].as<int>(), -40)));
    if (doc["obdScanWindowMs"].is<int>()) settings.obdScanWindowMs = clampConnectionCycleObdScanWindowMsValue(doc["obdScanWindowMs"]);
    if (doc["obdRetryIntervalMs"].is<int>()) settings.obdRetryIntervalMs = clampConnectionCycleObdRetryIntervalMsValue(doc["obdRetryIntervalMs"]);
    if (doc["proxyOpenWindowMs"].is<int>()) settings.proxyOpenWindowMs = clampConnectionCycleProxyOpenWindowMsValue(doc["proxyOpenWindowMs"]);
    if (doc["v1SettleQuietMs"].is<int>()) settings.v1SettleQuietMs = clampConnectionCycleV1SettleQuietMsValue(doc["v1SettleQuietMs"]);
    if (doc["v1SettleFallbackMs"].is<int>()) settings.v1SettleFallbackMs = clampConnectionCycleV1SettleFallbackMsValue(doc["v1SettleFallbackMs"]);
    if (doc["cycleTeardownAckTimeoutMs"].is<int>()) settings.cycleTeardownAckTimeoutMs = clampConnectionCycleTeardownAckTimeoutMsValue(doc["cycleTeardownAckTimeoutMs"]);
}

} // namespace

void applyBackupAlpAndGpsFields(const JsonDocument& doc, V1Settings& settings) {
    restoreBackupBool(doc, "alpEnabled", settings.alpEnabled);
    if (doc["alpAlertPersistSec"].is<int>()) settings.alpAlertPersistSec = clampU8(doc["alpAlertPersistSec"], 0, 5);
    restoreBackupBool(doc, "alpDisableV1LaserOnPush", settings.alpDisableV1LaserOnPush);
    restoreBackupBool(doc, "gpsEnabled", settings.gpsEnabled);
    if (doc["gpsBaud"].is<uint32_t>() || doc["gpsBaud"].is<int>())
        settings.gpsBaud = sanitizeGpsBaudValue(static_cast<uint32_t>(doc["gpsBaud"].as<int>()));
}

void healBackupRestoreConflicts(V1Settings& settings, const char* context) {
    if (settings.proxyBLE && settings.obdEnabled) {
        Serial.printf("[Settings] HEAL: %s proxyBLE+obdEnabled — keeping OBD, disabling proxy\n", context);
        settings.proxyBLE = false;
    }
}

bool applyBackupCriticalFieldsAtomically(const JsonDocument& doc, V1Settings& settings,
                                         StorageManager& storage,
                                         bool (*persist)(void* ctx), void* persistCtx) {
    PreparedNetworkFields network;
    PreparedProfileSlotFields slots;
    PreparedObdFields obd;
    V1Settings before;
    RestoreCredentialSnapshot credentialsBefore;
    if (!prepareNetworkFields(doc, BackupRestoreScope::CriticalRecovery, network) ||
        !prepareProfileSlotStrings(doc, slots) || !prepareObdFields(doc, obd) ||
        !before.copyFromChecked(settings) ||
        (network.mutatesCredentials && !captureRestoreCredentialSnapshot(storage, credentialsBefore, &settings))) {
        return false;
    }
    if (!applyPreparedNetworkFields(doc, network, settings, storage,
                                    BackupRestoreScope::CriticalRecovery, false)) {
        settings = std::move(before);
        if (network.mutatesCredentials) restoreCredentialSnapshot(storage, credentialsBefore);
        return false;
    }
    applyBackupDisplayFields(doc, settings, BackupRestoreScope::CriticalRecovery);
    applyBackupAudioFields(doc, settings, BackupRestoreScope::CriticalRecovery);
    applyBackupProfileSlotFields(doc, settings, BackupRestoreScope::CriticalRecovery, slots);
    applyPreparedObdFields(doc, settings, BackupRestoreScope::CriticalRecovery, obd);
    applyBackupAlpAndGpsFields(doc, settings);
    healBackupRestoreConflicts(settings, "recovered");
    if (persist && !persist(persistCtx)) {
        settings = std::move(before);
        if (network.mutatesCredentials && !restoreCredentialSnapshot(storage, credentialsBefore)) {
            Serial.println("[Settings] ERROR: Critical recovery credential rollback failed");
        }
        return false;
    }
    return true;
}

bool applyBackupWifiClientHealingAtomically(const JsonDocument& doc, V1Settings& settings,
                                            StorageManager& storage, bool& recovered,
                                            bool (*persist)(void* ctx), void* persistCtx) {
    recovered = false;
    PreparedNetworkFields network;
    if (!prepareNetworkFields(doc, BackupRestoreScope::CriticalRecovery, network)) return false;

    bool hasConfiguredSource = network.hasLegacySsid;
    for (size_t index = 0; index < kWifiStaSlotCount; ++index) {
        hasConfiguredSource = hasConfiguredSource || network.slots[index].configured;
    }
    if (!hasConfiguredSource) return true;

    // This healthy-NVS repair path owns only station state. AP credentials and
    // unrelated fields remain authoritative in NVS.
    network.hasApPassword = false;
    network.hasApSsid = false;
    network.hasProxyName = false;
    network.hasLastV1Address = false;
    network.hasWifiClientEnabled = true;
    network.wifiClientEnabled = true;

    V1Settings before;
    RestoreCredentialSnapshot credentialsBefore;
    if (!before.copyFromChecked(settings) ||
        !captureRestoreCredentialSnapshot(storage, credentialsBefore, &settings)) return false;
    if (!applyPreparedNetworkFields(doc, network, settings, storage,
                                    BackupRestoreScope::CriticalRecovery, false) ||
        (persist && !persist(persistCtx))) {
        settings = std::move(before);
        if (!restoreCredentialSnapshot(storage, credentialsBefore)) {
            Serial.println("[Settings] ERROR: WiFi healing credential rollback failed");
        }
        return false;
    }
    recovered = true;
    return true;
}

namespace {

bool jsonKeyEquals(JsonString actual, const char* expected) {
    const size_t expectedLength = std::strlen(expected);
    return actual.size() == expectedLength &&
           std::memcmp(actual.c_str(), expected, expectedLength) == 0;
}

bool jsonObjectHasOnlyKeys(JsonObjectConst object, const char* const* allowed, size_t allowedCount) {
    for (JsonPairConst pair : object) {
        bool known = false;
        for (size_t index = 0; index < allowedCount; ++index) {
            if (jsonKeyEquals(pair.key(), allowed[index])) {
                known = true;
                break;
            }
        }
        if (!known) return false;
    }
    return true;
}

bool optionalExactBool(const JsonDocument& doc, const char* key) {
    return doc[key].isUnbound() || doc[key].is<bool>();
}

bool optionalExactIntRange(const JsonDocument& doc, const char* key, int minimum, int maximum) {
    return doc[key].isUnbound() ||
           (doc[key].is<int>() && doc[key].as<int>() >= minimum && doc[key].as<int>() <= maximum);
}

bool optionalExactUint32Range(const JsonDocument& doc, const char* key, uint32_t minimum, uint32_t maximum) {
    return doc[key].isUnbound() ||
           (doc[key].is<uint32_t>() && doc[key].as<uint32_t>() >= minimum &&
            doc[key].as<uint32_t>() <= maximum);
}

bool optionalExactString(const JsonDocument& doc, const char* key) {
    return doc[key].isUnbound() || doc[key].is<const char*>();
}

bool currentJsonStringIsValid(JsonVariantConst value, size_t maxBytes, bool allowEmpty = true) {
    if (!value.is<const char*>()) return false;
    const JsonString text = value.as<JsonString>();
    return (allowEmpty || text.size() != 0) && text.size() <= maxBytes &&
           std::strlen(text.c_str()) == text.size() &&
           ExactJsonInput::validSemanticString(text.c_str(), text.size());
}

bool currentJsonStringIsTrimmed(JsonVariantConst value) {
    const JsonString text = value.as<JsonString>();
    return text.size() == 0 ||
           (!std::isspace(static_cast<unsigned char>(text.c_str()[0])) &&
            !std::isspace(static_cast<unsigned char>(text.c_str()[text.size() - 1u])));
}

bool currentJsonBleAddressIsValid(JsonVariantConst value) {
    const JsonString text = value.as<JsonString>();
    if (text.size() == 0) return true;
    if (text.size() != 17) return false;
    for (size_t index = 0; index < text.size(); ++index) {
        const unsigned char byte = static_cast<unsigned char>(text.c_str()[index]);
        if ((index + 1u) % 3u == 0u) {
            if (byte != ':') return false;
        } else if (!std::isxdigit(byte)) {
            return false;
        }
    }
    return true;
}

bool currentJsonProfileNameIsCanonical(JsonVariantConst value, bool allowEmpty = false) {
    if (!currentJsonStringIsValid(value, MAX_PROFILE_NAME_LEN, allowEmpty)) return false;
    const JsonString text = value.as<JsonString>();
    if (text.size() == 0) return allowEmpty;
    if (text.c_str()[0] == '.' || text.c_str()[0] == '_' || text.c_str()[0] == ' ' ||
        text.c_str()[text.size() - 1u] == ' ') return false;
    for (size_t index = 0; index < text.size(); ++index) {
        const unsigned char byte = static_cast<unsigned char>(text.c_str()[index]);
        if (byte == '/' || byte == '\\' || byte == ':' || byte == '*' || byte == '?' ||
            byte == '"' || byte == '<' || byte == '>' || byte == '|' ||
            (byte == '.' && index + 1u < text.size() && text.c_str()[index + 1u] == '.')) {
            return false;
        }
    }
    return true;
}

bool currentJsonProfileNamesCollide(JsonVariantConst lhs, JsonVariantConst rhs) {
    const JsonString left = lhs.as<JsonString>();
    const JsonString right = rhs.as<JsonString>();
    if (left.size() != right.size()) return false;
    for (size_t index = 0; index < left.size(); ++index) {
        unsigned char leftByte = static_cast<unsigned char>(left.c_str()[index]);
        unsigned char rightByte = static_cast<unsigned char>(right.c_str()[index]);
        if (leftByte >= 'A' && leftByte <= 'Z') leftByte = static_cast<unsigned char>(leftByte - 'A' + 'a');
        if (rightByte >= 'A' && rightByte <= 'Z') rightByte = static_cast<unsigned char>(rightByte - 'A' + 'a');
        if (leftByte != rightByte) return false;
    }
    return true;
}

bool currentJsonRawSettingsAreValid(JsonVariantConst value) {
    if (!value.is<JsonArrayConst>() || value.size() != V1SettingsJson::kSettingsByteCount) return false;
    for (JsonVariantConst byte : value.as<JsonArrayConst>()) {
        if (!byte.is<int>() || byte.as<int>() < 0 || byte.as<int>() > 255) return false;
    }
    return true;
}

bool currentJsonEncodedPasswordIsValid(JsonVariantConst value) {
    if (!value.is<const char*>()) return false;
    const JsonString encoded = value.as<JsonString>();
    static constexpr char prefix[] = "hex:";
    if (!encoded.c_str() || std::strlen(encoded.c_str()) != encoded.size() ||
        encoded.size() < sizeof(prefix) - 1u ||
        std::memcmp(encoded.c_str(), prefix, sizeof(prefix) - 1u) != 0) return false;
    const size_t hexLength = encoded.size() - (sizeof(prefix) - 1u);
    if ((hexLength & 1u) != 0u || hexLength / 2u < MIN_AP_PASSWORD_LEN ||
        hexLength / 2u > MAX_AP_PASSWORD_LEN) return false;
    char decodedBytes[MAX_AP_PASSWORD_LEN + 1u] = {};
    const size_t decodedLength = hexLength / 2u;
    const size_t keyLength = std::strlen(XOR_KEY);
    for (size_t decodedIndex = 0; decodedIndex < decodedLength; ++decodedIndex) {
        const char high = encoded.c_str()[sizeof(prefix) - 1u + decodedIndex * 2u];
        const char low = encoded.c_str()[sizeof(prefix) + decodedIndex * 2u];
        const auto canonicalNibble = [](char byte) -> int {
            if (byte >= '0' && byte <= '9') return byte - '0';
            if (byte >= 'A' && byte <= 'F') return byte - 'A' + 10;
            return -1;
        };
        const int highNibble = canonicalNibble(high);
        const int lowNibble = canonicalNibble(low);
        if (highNibble < 0 || lowNibble < 0) return false;
        const uint8_t obfuscated = static_cast<uint8_t>((highNibble << 4) | lowNibble);
        const uint8_t decoded = obfuscated ^ static_cast<uint8_t>(XOR_KEY[decodedIndex % keyLength]);
        decodedBytes[decodedIndex] = static_cast<char>(decoded);
    }
    decodedBytes[decodedLength] = '\0';
    // Candidate ranking must enforce the same semantic string contract as the
    // current writer. Otherwise a CRC-valid primary can suppress a valid
    // previous backup, apply bytes that later cannot be serialized, and leave
    // the device unable to produce its next authoritative backup.
    return ExactJsonInput::validSemanticString(decodedBytes, decodedLength);
}

template <typename Visitor>
void forEachDisplayBackupKey(Visitor&& visitor) {
    DisplaySettingsContract::forEachScalar([&](const auto& field) {
        visitor(field.backupKey);
        if (field.legacyBackupKey) visitor(field.legacyBackupKey);
    });
    for (const auto& bar : DisplaySettingsContract::kBars) visitor(bar.backupKey);
    for (const auto& bar : DisplaySettingsContract::kLegacyBars) visitor(bar.backupKey);
}

bool isDisplayBackupKey(JsonString key) {
    bool found = false;
    forEachDisplayBackupKey([&](const char* allowed) { if (!found) found = jsonKeyEquals(key, allowed); });
    return found;
}

bool currentDisplayBackupFieldsAreValid(const JsonDocument& doc) {
    bool valid = true;
    forEachDisplayBackupKey([&](const char* key) { valid &= !doc[key].isUnbound(); });
    DisplaySettingsContract::forEachColor([&](const DisplaySettingsContract::DisplayField<uint16_t>& field) {
        valid &= optionalExactIntRange(doc, field.backupKey, 1, 0xFFFF);
        if (field.legacyBackupKey) {
            valid &= optionalExactIntRange(doc, field.legacyBackupKey, 1, 0xFFFF);
            valid &= doc[field.backupKey].as<int>() == doc[field.legacyBackupKey].as<int>();
        }
    });
    for (const auto& field : DisplaySettingsContract::kFlags) valid &= optionalExactBool(doc, field.backupKey);
    valid &= optionalExactIntRange(doc, DisplaySettingsContract::kBrightness.backupKey,
                                  DisplaySettingsContract::kBrightnessMin, DisplaySettingsContract::kBrightnessMax);
    uint16_t colors[6];
    for (int index = 0; index < 6; ++index) {
        const char* key = DisplaySettingsContract::kBars[index].backupKey;
        valid &= optionalExactIntRange(doc, key, 1, 0xFFFF);
        colors[index] = doc[key].as<uint16_t>();
    }
    uint16_t shadow[8];
    DisplayVisualContract::expandSixBarColorsToEight(colors, shadow);
    for (int index = 0; index < 8; ++index) {
        const char* key = DisplaySettingsContract::kLegacyBars[index].backupKey;
        valid &= optionalExactIntRange(doc, key, 1, 0xFFFF);
        valid &= doc[key].as<uint16_t>() == shadow[index];
    }
    return valid;
}

bool validateCurrentBackupSchema(const JsonDocument& doc) {
    static constexpr const char* kTopLevelKeys[] = {
        "_type", "_version", "_timestamp", "timestamp", "_crc32",
        "apSSID", "apPassword", "wifiClientEnabled", "wifiClientSSID", "wifiStaSlots",
        "proxyBLE", "proxyName", "proxyDisplayLabel", "lastV1Address", "autoPowerOffMinutes", "apTimeoutMinutes",
        "obdEnabled", "obdSavedAddress", "obdSavedName", "obdSavedAddrType", "obdMinRssi",
        "obdScanWindowMs", "obdRetryIntervalMs", "proxyOpenWindowMs", "v1SettleQuietMs",
        "v1SettleFallbackMs", "cycleTeardownAckTimeoutMs", "alpEnabled", "alpAlertPersistSec",
        "alpDisableV1LaserOnPush", "gpsEnabled", "gpsBaud", "voiceAlertMode",
        "voiceDirectionEnabled", "announceBogeyCount", "muteVoiceIfVolZero", "voiceVolume",
        "announceSecondaryAlerts", "secondaryLaser", "secondaryKa", "secondaryK", "secondaryX",
        "alertVolumeFadeEnabled", "alertVolumeFadeDelaySec", "alertVolumeFadeVolume",
        "speedMuteEnabled", "speedMuteThresholdMph", "speedMuteHysteresisMph", "speedMuteVolume",
        "speedMuteVoice", "stealthEnabled", "autoPushEnabled", "autoPushProfileSchemaVersion",
        "activeSlot", "slot0Name", "slot0Color", "slot0Volume", "slot0MuteVolume",
        "slot0DarkMode", "slot0VolumeOverride", "slot0DarkModeOverride", "slot0MuteToZero", "slot0AlertPersist", "slot0PriorityArrow",
        "slot0ProfileName", "slot0Mode", "slot1Name", "slot1Color", "slot1Volume",
        "slot1MuteVolume", "slot1DarkMode", "slot1VolumeOverride", "slot1DarkModeOverride", "slot1MuteToZero", "slot1AlertPersist",
        "slot1PriorityArrow", "slot1ProfileName", "slot1Mode", "slot2Name", "slot2Color",
        "slot2Volume", "slot2MuteVolume", "slot2DarkMode", "slot2VolumeOverride", "slot2DarkModeOverride", "slot2MuteToZero",
        "slot2AlertPersist", "slot2PriorityArrow", "slot2ProfileName", "slot2Mode", "profiles",
    };
    const JsonObjectConst root = doc.as<JsonObjectConst>();
    for (JsonPairConst entry : root) {
        const JsonString key = entry.key();
        bool allowed = false;
        for (const char* candidate : kTopLevelKeys) {
            if (jsonKeyEquals(key, candidate)) {
                allowed = true;
                break;
            }
        }
        if (!allowed && !isDisplayBackupKey(key)) return false;
    }
    if (!currentDisplayBackupFieldsAreValid(doc)) return false;

    // Version 21 is the first exact backup schema. Every field emitted by its
    // respective writer is required so a truncated/current-looking document can
    // never turn an omitted setting into a successful partial restore.  The
    // only shape difference is deliberate: downloadable backups omit secrets
    // and CRC, while local SD backups require both.
    const bool httpBackup = exactV1JsonToken(doc["_type"], "v1simple_backup");
    const bool sdBackup = exactV1JsonToken(doc["_type"], "v1simple_sd_backup");
    if ((!httpBackup && !sdBackup) || !doc["_version"].is<int>() ||
        doc["_version"].as<int>() < SD_EXACT_BACKUP_MIN_VERSION ||
        doc["_version"].as<int>() > SD_BACKUP_VERSION) return false;
    const bool requiresSlotModifiers = doc["_version"].as<int>() >= 22;
    for (const char* key : kTopLevelKeys) {
        const bool transportSpecific = std::strcmp(key, "apPassword") == 0 ||
                                       std::strcmp(key, "_crc32") == 0;
        const bool slotModifier = std::strstr(key, "VolumeOverride") != nullptr ||
                                  std::strstr(key, "DarkModeOverride") != nullptr;
        if (std::strcmp(key, "proxyDisplayLabel") == 0 && doc["_version"].as<int>() < 24) {
            if (!doc[key].isUnbound()) return false;
            continue;
        }
        if (!transportSpecific && (requiresSlotModifiers || !slotModifier) && doc[key].isUnbound()) return false;
    }
    if (sdBackup) {
        if (doc["apPassword"].isUnbound() || doc["_crc32"].isUnbound()) return false;
    } else if (!doc["apPassword"].isUnbound() || !doc["_crc32"].isUnbound()) {
        return false;
    }

    static constexpr const char* kStringKeys[] = {
        "apSSID", "apPassword", "wifiClientSSID", "proxyName", "lastV1Address",
        "obdSavedAddress", "obdSavedName", "slot0Name", "slot0ProfileName", "slot1Name",
        "slot1ProfileName", "slot2Name", "slot2ProfileName",
    };
    for (const char* key : kStringKeys) {
        if (!optionalExactString(doc, key)) return false;
    }
    if (!doc["proxyDisplayLabel"].isUnbound()) {
        const JsonString label = doc["proxyDisplayLabel"].as<JsonString>();
        if (!isCanonicalProxyDisplayLabel(label.c_str(), label.size())) return false;
    }
    if (!currentJsonStringIsValid(doc["apSSID"], MAX_WIFI_SSID_LEN, false) ||
        !currentJsonStringIsValid(doc["wifiClientSSID"], MAX_WIFI_SSID_LEN) ||
        !currentJsonStringIsValid(doc["proxyName"], MAX_PROXY_NAME_LEN, false) ||
        !currentJsonStringIsValid(doc["lastV1Address"], 17) ||
        !currentJsonStringIsTrimmed(doc["lastV1Address"]) ||
        !currentJsonStringIsValid(doc["obdSavedAddress"], 17) ||
        !currentJsonBleAddressIsValid(doc["obdSavedAddress"]) ||
        !currentJsonStringIsValid(doc["obdSavedName"], 32) ||
        !currentJsonStringIsTrimmed(doc["obdSavedName"])) return false;
    const JsonString lastAddress = doc["lastV1Address"].as<JsonString>();
    for (size_t index = 0; index < lastAddress.size(); ++index) {
        const unsigned char byte = static_cast<unsigned char>(lastAddress.c_str()[index]);
        if (byte >= 'a' && byte <= 'z') return false;
    }
    if (sdBackup && !currentJsonEncodedPasswordIsValid(doc["apPassword"])) return false;

    static constexpr const char* kBoolKeys[] = {
        "wifiClientEnabled", "proxyBLE", "obdEnabled", "alpEnabled", "alpDisableV1LaserOnPush",
        "gpsEnabled",
        "voiceDirectionEnabled", "announceBogeyCount", "muteVoiceIfVolZero",
        "announceSecondaryAlerts", "secondaryLaser", "secondaryKa", "secondaryK", "secondaryX",
        "alertVolumeFadeEnabled", "speedMuteEnabled", "speedMuteVoice", "stealthEnabled",
        "autoPushEnabled", "slot0DarkMode", "slot0VolumeOverride", "slot0DarkModeOverride", "slot0MuteToZero", "slot0PriorityArrow",
        "slot1DarkMode", "slot1VolumeOverride", "slot1DarkModeOverride", "slot1MuteToZero", "slot1PriorityArrow", "slot2DarkMode",
        "slot2VolumeOverride", "slot2DarkModeOverride", "slot2MuteToZero", "slot2PriorityArrow",
    };
    for (const char* key : kBoolKeys) {
        if (!optionalExactBool(doc, key)) return false;
    }

    for (const char* key : {"slot0Color", "slot1Color", "slot2Color"}) {
        if (!optionalExactIntRange(doc, key, 1, 0xFFFF)) return false;
    }

    if (!optionalExactIntRange(doc, "autoPowerOffMinutes", 0, 60) ||
        !optionalExactIntRange(doc, "obdSavedAddrType", 0, 1) ||
        !optionalExactIntRange(doc, "obdMinRssi", -100, -40) ||
        !optionalExactIntRange(doc, "alpAlertPersistSec", 0, 5) ||
        !optionalExactIntRange(doc, "voiceAlertMode", VOICE_MODE_DISABLED, VOICE_MODE_BAND_FREQ) ||
        !optionalExactIntRange(doc, "voiceVolume", 0, 100) ||
        !optionalExactIntRange(doc, "alertVolumeFadeDelaySec", 1, 10) ||
        !optionalExactIntRange(doc, "alertVolumeFadeVolume", 1, 9) ||
        !optionalExactIntRange(doc, "speedMuteThresholdMph", 5, 60) ||
        !optionalExactIntRange(doc, "speedMuteHysteresisMph", 1, 10) ||
        !optionalExactIntRange(doc, "speedMuteVolume", 0, 9) ||
        !optionalExactIntRange(doc, "activeSlot", 0, 2)) return false;
    if (!doc["apTimeoutMinutes"].isUnbound()) {
        if (!doc["apTimeoutMinutes"].is<int>()) return false;
        const int value = doc["apTimeoutMinutes"].as<int>();
        if (value != 0 && (value < 5 || value > 60)) return false;
    }
    if (!doc["gpsBaud"].isUnbound()) {
        if (!doc["gpsBaud"].is<uint32_t>()) return false;
        const uint32_t value = doc["gpsBaud"].as<uint32_t>();
        if (value != 9600 && value != 38400 && value != 115200) return false;
    }
    if (!optionalExactUint32Range(doc, "_timestamp", 0, std::numeric_limits<uint32_t>::max()) ||
        !optionalExactUint32Range(doc, "timestamp", 0, std::numeric_limits<uint32_t>::max()) ||
        !optionalExactUint32Range(doc, "obdScanWindowMs", kConnectionCycleObdScanWindowMsMin,
                                  kConnectionCycleObdScanWindowMsMax) ||
        !optionalExactUint32Range(doc, "obdRetryIntervalMs", kConnectionCycleObdRetryIntervalMsMin,
                                  kConnectionCycleObdRetryIntervalMsMax) ||
        !optionalExactUint32Range(doc, "proxyOpenWindowMs", kConnectionCycleProxyOpenWindowMsMin,
                                  kConnectionCycleProxyOpenWindowMsMax) ||
        !optionalExactUint32Range(doc, "v1SettleQuietMs", kConnectionCycleV1SettleQuietMsMin,
                                  kConnectionCycleV1SettleQuietMsMax) ||
        !optionalExactUint32Range(doc, "v1SettleFallbackMs", kConnectionCycleV1SettleFallbackMsMin,
                                  kConnectionCycleV1SettleFallbackMsMax) ||
        !optionalExactUint32Range(doc, "cycleTeardownAckTimeoutMs", kConnectionCycleTeardownAckTimeoutMsMin,
                                  kConnectionCycleTeardownAckTimeoutMsMax)) return false;
    if (!doc["_timestamp"].isUnbound() && !doc["timestamp"].isUnbound() &&
        doc["_timestamp"].as<uint32_t>() != doc["timestamp"].as<uint32_t>()) return false;

    if (doc["proxyBLE"].as<bool>() && doc["obdEnabled"].as<bool>()) return false;
    const int expectedProfileSchema = doc["_version"].as<int>() >= 23
                                          ? V1_PROFILE_SCHEMA_VERSION : V1_PROFILE_V3_SCHEMA_VERSION;
    if (!doc["autoPushProfileSchemaVersion"].is<int>() ||
        doc["autoPushProfileSchemaVersion"].as<int>() != expectedProfileSchema) return false;
    constexpr bool profileOwnedMarker = true;

    for (int slot = 0; slot < 3; ++slot) {
        char key[24];
        std::snprintf(key, sizeof(key), "slot%dName", slot);
        const JsonString slotName = doc[key].as<JsonString>();
        if (!currentJsonStringIsValid(doc[key], MAX_SLOT_NAME_LEN) ||
            !isCanonicalSlotNameBytes(slotName.c_str(), slotName.size())) return false;
        std::snprintf(key, sizeof(key), "slot%dProfileName", slot);
        if (!currentJsonProfileNameIsCanonical(doc[key], true)) return false;
        std::snprintf(key, sizeof(key), "slot%dMode", slot);
        if (!optionalExactIntRange(doc, key, V1_MODE_UNKNOWN, V1_MODE_ADVANCED_LOGIC)) return false;
        if (profileOwnedMarker && doc[key].as<int>() != V1_MODE_UNKNOWN) return false;
        std::snprintf(key, sizeof(key), "slot%dAlertPersist", slot);
        if (!optionalExactIntRange(doc, key, 0, 5)) return false;
        char volumeKey[24], muteKey[24], darkKey[24], muteZeroKey[24];
        char volumeOverrideKey[32], darkOverrideKey[32];
        std::snprintf(volumeKey, sizeof(volumeKey), "slot%dVolume", slot);
        std::snprintf(muteKey, sizeof(muteKey), "slot%dMuteVolume", slot);
        std::snprintf(darkKey, sizeof(darkKey), "slot%dDarkMode", slot);
        std::snprintf(volumeOverrideKey, sizeof(volumeOverrideKey), "slot%dVolumeOverride", slot);
        std::snprintf(darkOverrideKey, sizeof(darkOverrideKey), "slot%dDarkModeOverride", slot);
        std::snprintf(muteZeroKey, sizeof(muteZeroKey), "slot%dMuteToZero", slot);
        const auto validVolume = [&](const char* volumeName) {
            if (doc[volumeName].isUnbound()) return true;
            if (!doc[volumeName].is<int>()) return false;
            const int value = doc[volumeName].as<int>();
            return (value >= 0 && value <= 9) || value == 0xFF;
        };
        if (!validVolume(volumeKey) || !validVolume(muteKey)) return false;
        if (!doc[volumeKey].isUnbound() && !doc[muteKey].isUnbound()) {
            const int volume = doc[volumeKey].as<int>();
            const int mute = doc[muteKey].as<int>();
            if ((volume == 0xFF) != (mute == 0xFF)) return false;
        }
        if (profileOwnedMarker) {
            const bool volumeOverride = doc[volumeOverrideKey].as<bool>();
            const bool darkOverride = doc[darkOverrideKey].as<bool>();
            const int volume = doc[volumeKey].as<int>();
            const int mute = doc[muteKey].as<int>();
            if ((volumeOverride ? (volume > 9 || mute > 9)
                                : (volume != 0xFF || mute != 0xFF)) ||
                (!darkOverride && doc[darkKey].as<bool>()) || doc[muteZeroKey].as<bool>()) return false;
        }
    }

    if (!doc["wifiStaSlots"].isUnbound()) {
        if (!doc["wifiStaSlots"].is<JsonArrayConst>() || doc["wifiStaSlots"].size() > kWifiStaSlotCount) {
            return false;
        }
        static constexpr const char* kWifiSlotKeys[] = {"index", "ssid", "label", "priority", "lastConnectedAtSec"};
        int primaryIndex = -1;
        int primaryPriority = 0;
        uint32_t primaryLastConnected = 0;
        const char* primarySsid = "";
        size_t primarySsidLength = 0;
        bool seen[kWifiStaSlotCount] = {};
        for (JsonVariantConst value : doc["wifiStaSlots"].as<JsonArrayConst>()) {
            if (!value.is<JsonObjectConst>()) return false;
            const JsonObjectConst slot = value.as<JsonObjectConst>();
            if (!jsonObjectHasOnlyKeys(slot, kWifiSlotKeys, sizeof(kWifiSlotKeys) / sizeof(kWifiSlotKeys[0])) ||
                slot.size() != sizeof(kWifiSlotKeys) / sizeof(kWifiSlotKeys[0]) ||
                !slot["index"].is<int>() || slot["index"].as<int>() < 0 ||
                slot["index"].as<int>() >= static_cast<int>(kWifiStaSlotCount) ||
                !slot["ssid"].is<const char*>() || !slot["label"].is<const char*>() ||
                !slot["priority"].is<int>() || slot["priority"].as<int>() < 0 ||
                slot["priority"].as<int>() > 255 || !slot["lastConnectedAtSec"].is<uint32_t>()) return false;
            const JsonString ssid = slot["ssid"].as<JsonString>();
            // The current writer represents an unused slot by omitting it.
            // Accepting an explicit empty record would let ignored metadata
            // disappear across a supposedly exact v21 round trip.
            const int index = slot["index"].as<int>();
            if (seen[index] || ssid.size() == 0 ||
                !currentJsonStringIsValid(slot["ssid"], MAX_WIFI_SSID_LEN, false) ||
                !currentJsonStringIsValid(slot["label"], MAX_WIFI_STA_LABEL_LEN, false) ||
                !currentJsonStringIsTrimmed(slot["label"])) return false;
            seen[index] = true;
            const int priority = slot["priority"].as<int>();
            const uint32_t lastConnected = slot["lastConnectedAtSec"].as<uint32_t>();
            if (primaryIndex < 0 || priority < primaryPriority ||
                (priority == primaryPriority && lastConnected > primaryLastConnected) ||
                (priority == primaryPriority && lastConnected == primaryLastConnected &&
                 index < primaryIndex)) {
                primaryIndex = index;
                primaryPriority = priority;
                primaryLastConnected = lastConnected;
                primarySsid = ssid.c_str();
                primarySsidLength = ssid.size();
            }
        }
        const JsonString alias = doc["wifiClientSSID"].as<JsonString>();
        if (alias.size() != primarySsidLength ||
            (primarySsidLength > 0 &&
             std::memcmp(alias.c_str(), primarySsid, primarySsidLength) != 0)) return false;
    }

    if (!doc["profiles"].isUnbound()) {
        if (!doc["profiles"].is<JsonArrayConst>() ||
            doc["profiles"].size() > V1_PROFILE_CATALOG_MAX_COUNT) return false;
        static constexpr const char* kVersionedProfileKeys[] = {
            "name", "description", "schemaVersion", "detector", "bytes", "inTheBox"};
        const JsonArrayConst catalog = doc["profiles"].as<JsonArrayConst>();
        size_t profileIndex = 0;
        for (JsonVariantConst value : catalog) {
            if (!value.is<JsonObjectConst>()) return false;
            const JsonObjectConst profile = value.as<JsonObjectConst>();
            const char* const* keys = kVersionedProfileKeys;
            const size_t count = expectedProfileSchema == V1_PROFILE_SCHEMA_VERSION ? 6u : 5u;
            if (profile.size() != count || !jsonObjectHasOnlyKeys(profile, keys, count) ||
                !currentJsonProfileNameIsCanonical(profile["name"]) ||
                !currentJsonStringIsValid(profile["description"], V1_PROFILE_DESCRIPTION_MAX_BYTES) ||
                !currentJsonRawSettingsAreValid(profile["bytes"])) return false;
            if (!profile["schemaVersion"].is<int>() ||
                profile["schemaVersion"].as<int>() != expectedProfileSchema ||
                !profile["detector"].is<JsonObjectConst>() ||
                !validateV1DetectorConfiguration(profile["detector"].as<JsonObjectConst>())) return false;
            V1InTheBoxSettings inTheBox;
            if (!parseV1ProfileInTheBox(profile, expectedProfileSchema, inTheBox)) return false;
            size_t priorIndex = 0;
            for (JsonVariantConst priorValue : catalog) {
                if (priorIndex++ >= profileIndex) break;
                if (currentJsonProfileNamesCollide(priorValue["name"], profile["name"])) return false;
            }
            ++profileIndex;
        }
        for (int slot = 0; slot < 3; ++slot) {
            char assignmentKey[24];
            std::snprintf(assignmentKey, sizeof(assignmentKey), "slot%dProfileName", slot);
            const JsonString assignment = doc[assignmentKey].as<JsonString>();
            if (assignment.size() == 0) continue;
            bool found = false;
            for (JsonVariantConst value : catalog) {
                const JsonString name = value["name"].as<JsonString>();
                found = found || (assignment.size() == name.size() &&
                                  std::memcmp(assignment.c_str(), name.c_str(), name.size()) == 0);
            }
            if (!found) return false;
        }
    }
    return true;
}

bool currentBackupReplacesProfileCatalog(const JsonDocument& doc) {
    // The exact current writer includes the complete catalog. Older partial
    // documents may omit profiles, so they retain their merge behavior.
    return doc["_version"].is<int>() && doc["_version"].as<int>() >= SD_EXACT_BACKUP_MIN_VERSION &&
           doc["_version"].as<int>() <= SD_BACKUP_VERSION;
}

bool parseBackupProfile(JsonObjectConst source, V1Profile& profile) {
    if (!source["name"].is<const char*>() ||
        !V1SettingsJson::parseRawBytes(source["bytes"], profile.settings.bytes)) {
        return false;
    }
    String rawName;
    String canonical;
    if (!exactV1JsonString(source["name"], rawName, MAX_PROFILE_NAME_LEN) ||
        canonicalizeProfileName(rawName, canonical) != ProfileNameStatus::Valid || canonical != rawName) {
        return false;
    }
    profile.name = canonical;
    const bool hasSchemaVersion = !source["schemaVersion"].isUnbound();
    const bool hasDetector = !source["detector"].isUnbound();
    if (hasSchemaVersion != hasDetector ||
        !parseV1ProfileInTheBox(source, hasSchemaVersion ? source["schemaVersion"].as<int>() : 1,
                               profile.inTheBox)) return false;
    if (hasSchemaVersion) {
        if (!source["schemaVersion"].is<int>() ||
            !isVersionedV1ProfileSchema(source["schemaVersion"].as<int>()) ||
            !source["detector"].is<JsonObjectConst>() ||
            !(source["schemaVersion"].as<int>() >= V1_PROFILE_V3_SCHEMA_VERSION
                  ? parseV1DetectorConfiguration(source["detector"].as<JsonObjectConst>(), profile.detector)
                  : parseV1DetectorConfigurationV2(source["detector"].as<JsonObjectConst>(), profile.detector))) {
            return false;
        }
        if (source["schemaVersion"].as<int>() == V1_PROFILE_PREVIOUS_SCHEMA_VERSION) {
            profile.detector = migrateV1DetectorConfigurationV2(profile.detector);
        }
        profile.schemaVersion = V1_PROFILE_SCHEMA_VERSION;
    } else {
        profile.schemaVersion = 1;
    }
    if (!source["description"].isNull()) {
        // Descriptions already accepted by profile storage must round trip,
        // including through the rollback journal that uses this parser.
        if (!exactV1JsonString(source["description"], profile.description,
                               V1_PROFILE_DESCRIPTION_MAX_BYTES)) return false;
    } else if (hasSchemaVersion) return false;
    if (!hasSchemaVersion && !source["displayOn"].isNull()) {
        bool displayOn = true;
        if (!parseBoolVariant(source["displayOn"], displayOn)) {
            return false;
        }
        profile.displayOn = displayOn;
    }
    const auto readVolume = [&](const char* key, uint8_t& target) {
        if (source[key].isNull()) {
            return true;
        }
        if (!source[key].is<int>()) {
            return false;
        }
        const int value = source[key].as<int>();
        if (!((value >= 0 && value <= 9) || value == 0xFF)) {
            return false;
        }
        target = static_cast<uint8_t>(value);
        return true;
    };
    if (hasSchemaVersion) {
        return source["displayOn"].isUnbound() && source["mainVolume"].isUnbound() &&
               source["mutedVolume"].isUnbound();
    }
    return readVolume("mainVolume", profile.mainVolume) && readVolume("mutedVolume", profile.mutedVolume);
}

bool validateBackupNetworkCredentialFields(const JsonDocument& doc, PreparedNetworkFields* output = nullptr) {
    PreparedNetworkFields prepared;
    if (!prepareNetworkFields(doc, BackupRestoreScope::Full, prepared)) return false;
    if (output) *output = std::move(prepared);
    return true;
}

bool validateBackupDocumentForApply(const JsonDocument& doc, const V1Settings& current, V1ProfileManager& profiles,
                                    std::vector<V1Profile>& incomingProfiles,
                                    std::vector<V1Profile>& existingProfiles, bool replaceProfiles,
                                    PreparedProfileSlotFields* preparedSlots = nullptr,
                                    PreparedNetworkFields* preparedNetwork = nullptr,
                                    PreparedObdFields* preparedObd = nullptr,
                                    SettingsBackupScope scope = SettingsBackupScope::Full) {
    if (!doc.is<JsonObjectConst>()) {
        return false;
    }
    if (!doc["_type"].isUnbound() &&
        (!doc["_type"].is<const char*>() ||
         !BackupPayloadBuilder::isRecognizedBackupType(doc["_type"]))) {
        return false;
    }
    if (!doc["_crc32"].isUnbound()) {
        if (!doc["_crc32"].is<uint32_t>() ||
            doc["_crc32"].as<uint32_t>() != BackupPayloadBuilder::computeBackupCrc32(doc)) {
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
    // Version 21 is the first exact-schema backup. Its writer marker is
    // `_version`; accepting the historical alias here would let a v21 claim
    // retain legacy open-ended semantics.
    if (claimsCurrentVersion &&
        (currentVersion.isUnbound() || !validateCurrentBackupSchema(doc))) return false;
    if ((replaceProfiles && !doc["profiles"].is<JsonArrayConst>()) ||
        (!doc["profiles"].isNull() && !doc["profiles"].is<JsonArrayConst>())) {
        return false;
    }
    if (doc["profiles"].is<JsonArrayConst>() &&
        doc["profiles"].size() > V1_PROFILE_CATALOG_MAX_COUNT) return false;
    if (!validateBackupNetworkCredentialFields(doc, preparedNetwork)) {
        return false;
    }
    PreparedObdFields localObd;
    if (!prepareObdFields(doc, localObd)) return false;
    if (preparedObd) *preparedObd = std::move(localObd);
    const JsonVariantConst profileSchemaMarker = doc["autoPushProfileSchemaVersion"];
    if (!profileSchemaMarker.isUnbound() &&
        (!profileSchemaMarker.is<int>() ||
         (profileSchemaMarker.as<int>() != 0 && !isVersionedV1ProfileSchema(profileSchemaMarker.as<int>())))) {
        return false;
    }

    if (profiles.isReady()) {
        const ProfileOperationResult snapshot = profiles.snapshotProfiles(existingProfiles, 250);
        if (!snapshot.success()) {
            return false;
        }
    }

    if (doc["profiles"].is<JsonArrayConst>()) {
        if (!profiles.isReady()) {
            return false;
        }
        try {
            incomingProfiles.reserve(doc["profiles"].size());
            for (JsonVariantConst value : doc["profiles"].as<JsonArrayConst>()) {
                if (!value.is<JsonObjectConst>()) {
                    return false;
                }
                V1Profile profile;
                if (!parseBackupProfile(value.as<JsonObjectConst>(), profile)) {
                    return false;
                }
                for (const V1Profile& prior : incomingProfiles) {
                    if (profileCanonicalNamesCollide(prior.name, profile.name)) {
                        return false;
                    }
                }
                incomingProfiles.push_back(std::move(profile));
            }
        } catch (const std::bad_alloc&) {
            incomingProfiles.clear();
            existingProfiles.clear();
            return false;
        }
    }

    size_t availableCount = incomingProfiles.size();
    if (!replaceProfiles) {
        for (const V1Profile& existing : existingProfiles) {
            bool replacedByIncoming = false;
            for (const V1Profile& incoming : incomingProfiles) {
                replacedByIncoming |= incoming.name == existing.name;
            }
            if (!replacedByIncoming) ++availableCount;
        }
    }
    if (availableCount > V1_PROFILE_CATALOG_MAX_COUNT) return false;

    const bool markerIsVersioned = profileSchemaMarker.is<int>() &&
        isVersionedV1ProfileSchema(profileSchemaMarker.as<int>());
    if (markerIsVersioned) {
        if (!doc["profiles"].is<JsonArrayConst>()) return false;
        for (const V1Profile& profile : incomingProfiles) {
            if (profile.schemaVersion != V1_PROFILE_SCHEMA_VERSION) return false;
        }
        for (int slot = 0; slot < 3; ++slot) {
            char modeKey[16], volumeKey[24], muteKey[24], darkKey[24], muteZeroKey[24];
            char volumeOverrideKey[32], darkOverrideKey[32];
            std::snprintf(modeKey, sizeof(modeKey), "slot%dMode", slot);
            std::snprintf(volumeKey, sizeof(volumeKey), "slot%dVolume", slot);
            std::snprintf(muteKey, sizeof(muteKey), "slot%dMuteVolume", slot);
            std::snprintf(darkKey, sizeof(darkKey), "slot%dDarkMode", slot);
            std::snprintf(muteZeroKey, sizeof(muteZeroKey), "slot%dMuteToZero", slot);
            std::snprintf(volumeOverrideKey, sizeof(volumeOverrideKey), "slot%dVolumeOverride", slot);
            std::snprintf(darkOverrideKey, sizeof(darkOverrideKey), "slot%dDarkModeOverride", slot);
            const bool volumeOverride = doc[volumeOverrideKey].as<bool>();
            const bool darkOverride = doc[darkOverrideKey].as<bool>();
            // The USB adapter has already validated its complete profile-only
            // bundle; it does not claim the full-backup envelope. Full restores
            // still require the exact backup version that introduced modifiers.
            const bool modifiersAllowed =
                (scope == SettingsBackupScope::ProfilesOnly ||
                 (currentVersion.is<int>() && currentVersion.as<int>() >= 22)) &&
                profileSchemaMarker.as<int>() >= V1_PROFILE_V3_SCHEMA_VERSION;
            if ((!doc[modeKey].isUnbound() && (!doc[modeKey].is<int>() || doc[modeKey].as<int>() != 0)) ||
                ((volumeOverride || darkOverride) && !modifiersAllowed) ||
                (!doc[volumeKey].isUnbound() &&
                 (!doc[volumeKey].is<int>() ||
                  (volumeOverride ? doc[volumeKey].as<int>() > 9 : doc[volumeKey].as<int>() != 255))) ||
                (!doc[muteKey].isUnbound() &&
                 (!doc[muteKey].is<int>() ||
                  (volumeOverride ? doc[muteKey].as<int>() > 9 : doc[muteKey].as<int>() != 255))) ||
                (!doc[darkKey].isUnbound() &&
                 (!doc[darkKey].is<bool>() || (!darkOverride && doc[darkKey].as<bool>()))) ||
                (!doc[muteZeroKey].isUnbound() &&
                 (!doc[muteZeroKey].is<bool>() || doc[muteZeroKey].as<bool>()))) {
                return false;
            }
        }
    } else {
        for (const V1Profile& profile : incomingProfiles) {
            if (profile.schemaVersion != 1) return false;
        }
    }

    const String* currentAssignmentSources[3] = {&current.slot0_default.profileName,
                                                 &current.slot1_highway.profileName,
                                                 &current.slot2_comfort.profileName};
    for (int slot = 0; slot < 3; ++slot) {
        char key[24];
        std::snprintf(key, sizeof(key), "slot%dProfileName", slot);
        String assigned;
        if (!exactStringCopy(*currentAssignmentSources[slot], assigned)) return false;
        if (!doc[key].isUnbound()) {
            const ExactV1JsonStringStatus stringStatus =
                exactV1JsonStringChecked(doc[key], assigned, MAX_PROFILE_NAME_LEN);
            if (stringStatus != ExactV1JsonStringStatus::Valid) return false;
            String canonicalAssigned;
            if (assigned.length() > 0 &&
                (canonicalizeProfileName(assigned, canonicalAssigned) != ProfileNameStatus::Valid ||
                 canonicalAssigned != assigned)) return false;
        }
        const bool hasDocumentAssignment = !doc[key].isUnbound();
        if (assigned.length() == 0) {
            if (hasDocumentAssignment && preparedSlots) {
                preparedSlots->hasProfileName[slot] = true;
                preparedSlots->profileNames[slot] = String();
            }
            std::snprintf(key, sizeof(key), "slot%dName", slot);
            if (!doc[key].isUnbound()) {
                String displayName;
                if (exactV1JsonStringChecked(doc[key], displayName, MAX_SLOT_NAME_LEN) !=
                    ExactV1JsonStringStatus::Valid) return false;
                if (preparedSlots) {
                    preparedSlots->hasDisplayName[slot] = true;
                    preparedSlots->displayNames[slot] = std::move(displayName);
                }
            }
            continue;
        }
        String canonical;
        if (canonicalizeProfileName(assigned, canonical) != ProfileNameStatus::Valid || canonical != assigned) {
            return false;
        }
        // References must preserve the catalog spelling used by profile loads
        // and USB export; case folding is only for detecting name collisions.
        bool found = false;
        for (const V1Profile& incoming : incomingProfiles) {
            found |= incoming.name == canonical;
        }
        if (!replaceProfiles) {
            for (const V1Profile& existing : existingProfiles) {
                found |= existing.name == canonical;
            }
        }
        if (!found) {
            return false;
        }
        if (markerIsVersioned) {
            bool foundInV2Document = false;
            for (const V1Profile& candidate : incomingProfiles) {
                foundInV2Document |= candidate.name == canonical &&
                                     candidate.schemaVersion == V1_PROFILE_SCHEMA_VERSION;
            }
            if (!foundInV2Document) return false;
        }
        if (hasDocumentAssignment && preparedSlots) {
            preparedSlots->hasProfileName[slot] = true;
            preparedSlots->profileNames[slot] = std::move(assigned);
        }

        std::snprintf(key, sizeof(key), "slot%dName", slot);
        if (!doc[key].isUnbound()) {
            String displayName;
            if (exactV1JsonStringChecked(doc[key], displayName, MAX_SLOT_NAME_LEN) !=
                ExactV1JsonStringStatus::Valid) return false;
            if (preparedSlots) {
                preparedSlots->hasDisplayName[slot] = true;
                preparedSlots->displayNames[slot] = std::move(displayName);
            }
        }
    }
    return true;
}

bool restoreProfileSnapshot(V1ProfileManager& profiles, const std::vector<V1Profile>& before) {
    std::vector<V1Profile> current;
    if (!profiles.snapshotProfiles(current, 250).success()) {
        return false;
    }
    bool restored = true;
    for (const V1Profile& profile : current) {
        bool existedBefore = false;
        for (const V1Profile& prior : before) {
            existedBefore |= prior.name == profile.name;
        }
        if (!existedBefore) {
            restored = profiles.deleteProfileResult(profile.name, 250).success() && restored;
        }
    }
    for (const V1Profile& profile : before) {
        restored = profiles.saveProfile(profile).success && restored;
    }
    return restored;
}

constexpr const char* RESTORE_TRANSACTION_PATH = "/v1restore_transaction.json";
constexpr const char* RESTORE_TRANSACTION_TMP_PATH = "/v1restore_transaction.tmp";
constexpr const char* RESTORE_TRANSACTION_TYPE = "v1simple_restore_transaction";
constexpr int RESTORE_TRANSACTION_VERSION = 4;
constexpr size_t RESTORE_TRANSACTION_MAX_BYTES = 128 * 1024;

constexpr const char* PROFILE_DELETE_TRANSACTION_PATH = "/v1profile_delete_transaction.json";
constexpr const char* PROFILE_DELETE_TRANSACTION_TMP_PATH = "/v1profile_delete_transaction.tmp";
constexpr const char* PROFILE_DELETE_TRANSACTION_TYPE = "v1simple_profile_delete_transaction";
constexpr int PROFILE_DELETE_TRANSACTION_VERSION = 4;
// The measured maximal schema-v4 delete journal is pinned by native tests.
// Round its compact representation to the next 4 KiB quantum so deleting a
// legal maximal profile remains available, including as the over-cap prune
// path for grandfathered catalogs.
constexpr size_t PROFILE_DELETE_TRANSACTION_MAX_BYTES = 16 * 1024;

enum class JournalStorage : uint8_t { Legacy, LittleFS, SD, Mirrored };

struct JournalOrigin {
    JournalStorage storage = JournalStorage::Legacy;
    uint64_t cardWitness = 0;
    uint64_t device = 0;
};

enum class JournalPhase : uint64_t { None, Preparing, Pending, RolledBack };

struct JournalOwnerRecord {
    uint64_t token = 0;
    uint64_t cardWitness = 0;
    JournalPhase phase = JournalPhase::None;
};
static_assert(sizeof(JournalOwnerRecord) == 3 * sizeof(uint64_t));

struct JournalLocation {
    const char* path;
    const char* tempPath;
    const char* cardPath;
    const char* ownerKey;
    size_t maxBytes;
};

constexpr JournalLocation restoreJournalLocation = {
    RESTORE_TRANSACTION_PATH, RESTORE_TRANSACTION_TMP_PATH,
    "/v1restore_transaction.card", "restoreJournal", RESTORE_TRANSACTION_MAX_BYTES,
};
constexpr JournalLocation deleteJournalLocation = {
    PROFILE_DELETE_TRANSACTION_PATH, PROFILE_DELETE_TRANSACTION_TMP_PATH,
    "/v1profile_delete_transaction.card", "deleteJournal", PROFILE_DELETE_TRANSACTION_MAX_BYTES,
};

struct RestoreTransactionJournal {
    uint64_t token = 0;
    JournalOrigin origin;
    bool credentialsMutated = false;
    RestoreCredentialSnapshot credentialsBefore;
    bool profilesMutated = false;
    std::vector<V1Profile> profilesBefore;
};

struct ProfileDeleteTransactionJournal {
    uint64_t token = 0;
    JournalOrigin origin;
    bool hadReferences = false;
    V1Profile profile;
};

enum class JournalCopyStatus : uint8_t {
    Missing,
    Invalid,
    Unavailable,
    Foreign,
    Parsed,
    Valid,
};

struct JournalCopy {
    JournalCopyStatus status = JournalCopyStatus::Missing;
    PsramJson::Document doc;
};

struct JournalMirrors {
    fs::FS* primaryFs = nullptr;
    fs::FS* secondaryFs = nullptr;
    JournalCopy primary;
    JournalCopy secondary;
};

bool jsonHasExactSize(JsonObjectConst object, size_t expected) {
    return object.size() == expected;
}

bool profileSnapshotsEqual(const V1Profile& lhs, const V1Profile& rhs) {
    return lhs.name == rhs.name && lhs.description == rhs.description && lhs.schemaVersion == rhs.schemaVersion &&
           lhs.detector == rhs.detector && v1InTheBoxSettingsEqual(lhs.inTheBox, rhs.inTheBox) && lhs.displayOn == rhs.displayOn &&
           lhs.mainVolume == rhs.mainVolume && lhs.mutedVolume == rhs.mutedVolume &&
           memcmp(lhs.settings.bytes, rhs.settings.bytes, sizeof(lhs.settings.bytes)) == 0;
}

bool credentialSnapshotsEqual(const RestoreCredentialSnapshot& lhs, const RestoreCredentialSnapshot& rhs) {
    for (size_t i = 0; i < kWifiStaSlotCount; ++i) {
        if (lhs.passwordPresent[i] != rhs.passwordPresent[i] ||
            (lhs.passwordPresent[i] && lhs.passwordValues[i] != rhs.passwordValues[i])) {
            return false;
        }
    }
    return lhs.legacyPasswordPresent == rhs.legacyPasswordPresent &&
           (!lhs.legacyPasswordPresent || lhs.legacyPasswordValue == rhs.legacyPasswordValue) &&
           lhs.sdRelevant == rhs.sdRelevant && lhs.sdFilePresent == rhs.sdFilePresent &&
           (!(lhs.sdRelevant && lhs.sdFilePresent) || lhs.sdFileBytes == rhs.sdFileBytes);
}

bool journalOriginsEqual(const JournalOrigin& lhs, const JournalOrigin& rhs) {
    return lhs.storage == rhs.storage && lhs.cardWitness == rhs.cardWitness && lhs.device == rhs.device;
}

bool restoreJournalsEqual(const RestoreTransactionJournal& lhs, const RestoreTransactionJournal& rhs) {
    if (lhs.token != rhs.token || !journalOriginsEqual(lhs.origin, rhs.origin) ||
        lhs.credentialsMutated != rhs.credentialsMutated ||
        lhs.profilesMutated != rhs.profilesMutated ||
        (lhs.credentialsMutated && !credentialSnapshotsEqual(lhs.credentialsBefore, rhs.credentialsBefore)) ||
        lhs.profilesBefore.size() != rhs.profilesBefore.size()) {
        return false;
    }
    for (size_t i = 0; i < lhs.profilesBefore.size(); ++i) {
        if (!profileSnapshotsEqual(lhs.profilesBefore[i], rhs.profilesBefore[i])) {
            return false;
        }
    }
    return true;
}

bool deleteJournalsEqual(const ProfileDeleteTransactionJournal& lhs,
                         const ProfileDeleteTransactionJournal& rhs) {
    return lhs.token == rhs.token && journalOriginsEqual(lhs.origin, rhs.origin) &&
           lhs.hadReferences == rhs.hadReferences &&
           profileSnapshotsEqual(lhs.profile, rhs.profile);
}

void writeProfileToJournal(JsonObject target, const V1Profile& profile) {
    target["schemaVersion"] = V1_PROFILE_SCHEMA_VERSION;
    target["name"] = profile.name;
    target["description"] = profile.description;
    appendV1DetectorConfiguration(target["detector"].to<JsonObject>(), profile.detector);
    appendV1InTheBoxSettings(target["inTheBox"].to<JsonObject>(), profile.inTheBox);
    JsonArray bytes = target["bytes"].to<JsonArray>();
    for (uint8_t byte : profile.settings.bytes) {
        bytes.add(byte);
    }
}

bool readProfileFromJournal(JsonObjectConst source, V1Profile& profile) {
    const bool legacy = source["schemaVersion"].isUnbound();
    const size_t expectedSize = legacy || source["schemaVersion"].as<int>() == V1_PROFILE_SCHEMA_VERSION ? 6 : 5;
    return jsonHasExactSize(source, expectedSize) && source["name"].is<const char*>() &&
           source["description"].is<const char*>() && source["bytes"].is<JsonArrayConst>() &&
           (legacy ? (source["displayOn"].is<bool>() && source["mainVolume"].is<uint8_t>() &&
                      source["mutedVolume"].is<uint8_t>())
                   : source["detector"].is<JsonObjectConst>()) &&
           parseBackupProfile(source, profile);
}

void writeCredentialSnapshotToJournal(JsonObject target, const RestoreCredentialSnapshot& snapshot) {
    JsonArray slots = target["slots"].to<JsonArray>();
    for (size_t i = 0; i < kWifiStaSlotCount; ++i) {
        JsonObject slot = slots.add<JsonObject>();
        slot["present"] = snapshot.passwordPresent[i];
        if (snapshot.passwordPresent[i]) {
            slot["value"] = snapshot.passwordValues[i];
        }
    }
    target["legacyPresent"] = snapshot.legacyPasswordPresent;
    if (snapshot.legacyPasswordPresent) {
        target["legacyValue"] = snapshot.legacyPasswordValue;
    }
    target["sdRelevant"] = snapshot.sdRelevant;
    target["sdPresent"] = snapshot.sdFilePresent;
    if (snapshot.sdRelevant && snapshot.sdFilePresent) {
        target["sdBytes"] = snapshot.sdFileBytes;
    }
}

bool readCredentialSnapshotFromJournal(JsonObjectConst source, RestoreCredentialSnapshot& snapshot) {
    if (!source["slots"].is<JsonArrayConst>() || source["slots"].size() != kWifiStaSlotCount ||
        !source["legacyPresent"].is<bool>() || !source["sdRelevant"].is<bool>() ||
        !source["sdPresent"].is<bool>()) {
        return false;
    }
    size_t index = 0;
    for (JsonVariantConst value : source["slots"].as<JsonArrayConst>()) {
        if (!value.is<JsonObjectConst>()) {
            return false;
        }
        JsonObjectConst slot = value.as<JsonObjectConst>();
        if (!slot["present"].is<bool>()) {
            return false;
        }
        snapshot.passwordPresent[index] = slot["present"].as<bool>();
        if (!jsonHasExactSize(slot, snapshot.passwordPresent[index] ? 2 : 1)) {
            return false;
        }
        if (snapshot.passwordPresent[index]) {
            String parsed;
            if (!exactV1JsonString(slot["value"], parsed, RESTORE_TRANSACTION_MAX_BYTES)) {
                return false;
            }
            snapshot.passwordValues[index] = std::move(parsed);
        }
        ++index;
    }
    snapshot.legacyPasswordPresent = source["legacyPresent"].as<bool>();
    if (snapshot.legacyPasswordPresent) {
        String parsed;
        if (!exactV1JsonString(source["legacyValue"], parsed, RESTORE_TRANSACTION_MAX_BYTES)) {
            return false;
        }
        snapshot.legacyPasswordValue = std::move(parsed);
    }
    snapshot.sdRelevant = source["sdRelevant"].as<bool>();
    snapshot.sdFilePresent = source["sdPresent"].as<bool>();
    if (!snapshot.sdRelevant && snapshot.sdFilePresent) {
        return false;
    }
    if (snapshot.sdRelevant && snapshot.sdFilePresent) {
        String parsed;
        if (!exactV1JsonString(source["sdBytes"], parsed, RESTORE_TRANSACTION_MAX_BYTES)) {
            return false;
        }
        snapshot.sdFileBytes = std::move(parsed);
    }
    const size_t expectedKeys = 4 + (snapshot.legacyPasswordPresent ? 1 : 0) +
                                ((snapshot.sdRelevant && snapshot.sdFilePresent) ? 1 : 0);
    return jsonHasExactSize(source, expectedKeys);
}

void stampJournalCrc(JsonDocument& doc) {
    doc.remove("_crc32");
    doc["_crc32"] = BackupPayloadBuilder::computeBackupCrc32(doc);
}

bool journalCrcValid(const JsonDocument& doc) {
    return doc["_crc32"].is<uint32_t>() &&
           doc["_crc32"].as<uint32_t>() == BackupPayloadBuilder::computeBackupCrc32(doc);
}

bool readJournalOwner(const char* key, JournalOwnerRecord& owner) {
    owner = {};
    SettingsNvsReader meta(SETTINGS_NS_META);
    if (meta.error() == ESP_ERR_NVS_NOT_FOUND) return true;
    if (!meta.good()) return false;
    const bool present = meta.isKey(key);
    return meta.good() && (!present ||
        (meta.getFixedBlob(key, &owner, sizeof(owner)) && owner.token > 0 &&
         owner.token <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) &&
         owner.phase >= JournalPhase::Preparing && owner.phase <= JournalPhase::RolledBack));
}

bool writeJournalOwner(const char* key, const JournalOwnerRecord& owner) {
    Preferences meta;
    if (!meta.begin(SETTINGS_NS_META, false)) return false;
    const bool written = meta.putBytes(key, &owner, sizeof(owner)) == sizeof(owner);
    meta.end();
    JournalOwnerRecord verified;
    return written && readJournalOwner(key, verified) && verified.token == owner.token &&
           verified.cardWitness == owner.cardWitness && verified.phase == owner.phase;
}

bool readCardWitness(fs::FS& filesystem, const char* path, const JournalOwnerRecord& expected) {
    File file = filesystem.open(path, FILE_READ);
    JournalOwnerRecord actual;
    return file && file.size() == sizeof(actual) &&
           file.read(reinterpret_cast<uint8_t*>(&actual), sizeof(actual)) == sizeof(actual) &&
           actual.token == expected.token && actual.cardWitness == expected.cardWitness &&
           actual.phase == JournalPhase::Preparing;
}

bool writeCardWitness(StorageManager& storage, const char* path, const JournalOwnerRecord& owner) {
    StorageManager::SDLockBlocking lock(storage.getSDMutex());
    fs::FS* filesystem = storage.getFilesystem();
    if (!lock || !filesystem || !storage.isSDCard()) return false;
    File file = filesystem->open(path, FILE_WRITE);
    if (!file) return false;
    const size_t written = file.write(reinterpret_cast<const uint8_t*>(&owner), sizeof(owner));
    file.flush();
    file.close();
    return written == sizeof(owner) && readCardWitness(*filesystem, path, owner);
}

uint64_t journalDevice() {
#ifdef UNIT_TEST
    return 1;
#else
    uint8_t address[6];
    if (esp_efuse_mac_get_default(address) != ESP_OK) return 0;
    uint64_t identity = 14695981039346656037ull;
    for (uint8_t byte : address) identity = (identity ^ byte) * 1099511628211ull;
    return identity;
#endif
}

JournalOrigin currentJournalOrigin(StorageManager& storage) {
    if (!storage.isSDCard()) return {JournalStorage::LittleFS, 0, journalDevice()};
    const bool mirrored = storage.getLittleFS() && storage.getLittleFS() != storage.getFilesystem();
    // A board's transaction sequence is local to NVS. The separate witness
    // also distinguishes cards that happen to carry the same sequence value.
    const uint64_t witness = (static_cast<uint64_t>(esp_random()) << 32) | esp_random();
    return {mirrored ? JournalStorage::Mirrored : JournalStorage::SD, witness ? witness : 1, journalDevice()};
}

void writeJournalOrigin(JsonDocument& doc, const JournalOrigin& origin) {
    doc["storage"] = static_cast<uint8_t>(origin.storage);
    doc["cardWitness"] = origin.cardWitness;
    doc["device"] = origin.device;
}

bool readJournalOrigin(const JsonDocument& doc, bool legacy, JournalOrigin& origin) {
    if (legacy) return true;
    if (!doc["storage"].is<uint8_t>() || !doc["cardWitness"].is<uint64_t>() ||
        !doc["device"].is<uint64_t>() || doc["device"].as<uint64_t>() == 0) return false;
    const uint8_t source = doc["storage"].as<uint8_t>();
    if (source < static_cast<uint8_t>(JournalStorage::LittleFS) ||
        source > static_cast<uint8_t>(JournalStorage::Mirrored)) return false;
    origin.storage = static_cast<JournalStorage>(source);
    origin.cardWitness = doc["cardWitness"].as<uint64_t>();
    origin.device = doc["device"].as<uint64_t>();
    return (origin.storage == JournalStorage::LittleFS) == (origin.cardWitness == 0);
}

bool writeJournalAtomically(StorageManager& storage, const char* path, const char* tempPath,
                            size_t maxBytes, const JsonDocument& doc) {
    const size_t expected = measureJson(doc);
    if (!storage.isReady() || !path || !tempPath || doc.overflowed() || expected == 0 || expected > maxBytes) {
        return false;
    }
    StorageManager::SDLockBlocking lock(storage.getSDMutex());
    if (!lock) {
        return false;
    }
    const auto writeOne = [&](fs::FS* fs) {
        if (!fs) {
            return false;
        }
        if (fs->exists(tempPath)) {
            fs->remove(tempPath);
        }
        File file = fs->open(tempPath, FILE_WRITE);
        if (!file) {
            return false;
        }
        const size_t written = serializeJson(doc, file);
        file.flush();
        file.close();
        if (written != expected) {
            fs->remove(tempPath);
            return false;
        }
        File verify = fs->open(tempPath, FILE_READ);
        const size_t verifySize = verify ? verify.size() : 0;
        PsramJson::Buffer bytes(verifySize);
        PsramJson::Document verified;
        const bool valid = verify && verifySize == written && bytes &&
                           verify.read(bytes.data(), verifySize) == verifySize &&
                           ExactJsonInput::validate(bytes.data(), verifySize) == ExactJsonInput::Status::Ok &&
                           !deserializeJson(verified, bytes.data(), verifySize) && !verified.overflowed() &&
                           journalCrcValid(verified);
        if (verify) {
            verify.close();
        }
        if (!valid || !StorageManager::promoteTempFileWithRollback(*fs, tempPath, path)) {
            fs->remove(tempPath);
            return false;
        }
        return true;
    };

    fs::FS* primary = storage.getFilesystem();
    fs::FS* secondary = storage.getLittleFS();
    if (!writeOne(primary)) {
        return false;
    }
    if (secondary && secondary != primary && !writeOne(secondary)) {
        primary->remove(path);
        return false;
    }
    return true;
}

bool reserveJournal(StorageManager& storage, const JournalLocation& location, uint64_t token,
                    const JournalOrigin& origin, JsonDocument& doc) {
    if (origin.device == 0 || doc.overflowed()) return false;
    JournalOwnerRecord owner{token, origin.cardWitness, JournalPhase::Preparing};
    writeJournalOrigin(doc, origin);
    stampJournalCrc(doc);
    if (!writeJournalOwner(location.ownerKey, owner) ||
        (origin.cardWitness != 0 && !writeCardWitness(storage, location.cardPath, owner)) ||
        !writeJournalAtomically(storage, location.path, location.tempPath, location.maxBytes, doc)) return false;
    owner.phase = JournalPhase::Pending;
    return writeJournalOwner(location.ownerKey, owner);
}

bool loadJournalMirrors(StorageManager& storage, const char* path, size_t maxBytes, JournalMirrors& mirrors,
                        uint32_t lockTimeoutMs = 500) {
    if (!path || maxBytes == 0) {
        return false;
    }
    if (!storage.isReady()) {
        return true;
    }
    mirrors.primaryFs = storage.getFilesystem();
    mirrors.secondaryFs = storage.getLittleFS();
    if (mirrors.secondaryFs == mirrors.primaryFs) {
        mirrors.secondaryFs = nullptr;
    }
    // Only explicit absence authorizes the no-journal fast path. Arduino
    // exists() also returns false when opening a present journal fails.
    const auto pathStatus = [&](fs::FS* filesystem) {
        return filesystem ? storagePathStatus(*filesystem, path) : StoragePathStatus::Missing;
    };
    const StoragePathStatus primaryPath = pathStatus(mirrors.primaryFs);
    const StoragePathStatus secondaryPath = pathStatus(mirrors.secondaryFs);
    if (primaryPath == StoragePathStatus::Unavailable || secondaryPath == StoragePathStatus::Unavailable) {
        return false;
    }
    if (primaryPath == StoragePathStatus::Missing && secondaryPath == StoragePathStatus::Missing) return true;
    StorageManager::SDLockTimed lock(storage.getSDMutex(), lockTimeoutMs);
    if (!lock) {
        return false;
    }
    const auto readOne = [&](fs::FS* filesystem, JournalCopy& copy) {
        struct stat details {};
        const StoragePathStatus status = filesystem ? storagePathStatus(*filesystem, path, &details)
                                                    : StoragePathStatus::Missing;
        if (status == StoragePathStatus::Missing) {
            copy.status = JournalCopyStatus::Missing;
            return;
        }
        if (status == StoragePathStatus::Unavailable) {
            copy.status = JournalCopyStatus::Unavailable;
            return;
        }
        File file = filesystem->open(path, FILE_READ);
        if (!file) {
            copy.status = JournalCopyStatus::Unavailable;
            return;
        }
        // A failed VFS size cache must not hide a pending journal in favor of
        // an older mirror. Only checked metadata can establish invalid size.
        if (details.st_size <= 0 || static_cast<uint64_t>(details.st_size) > maxBytes) {
            file.close();
            copy.status = JournalCopyStatus::Invalid;
            return;
        }
        const size_t fileSize = static_cast<size_t>(details.st_size);
        PsramJson::Buffer bytes(fileSize);
        if (!bytes) {
            file.close();
            copy.status = JournalCopyStatus::Unavailable;
            return;
        }
        const size_t bytesRead = file.read(bytes.data(), fileSize);
        file.close();
        if (bytesRead != fileSize) {
            copy.status = JournalCopyStatus::Unavailable;
            return;
        }
        const ExactJsonInput::Status exact = ExactJsonInput::validate(bytes.data(), fileSize);
        if (exact != ExactJsonInput::Status::Ok) {
            copy.status = exact == ExactJsonInput::Status::MemoryUnavailable
                              ? JournalCopyStatus::Unavailable
                              : JournalCopyStatus::Invalid;
            return;
        }
        const DeserializationError error = deserializeJson(copy.doc, bytes.data(), fileSize);
        if (error == DeserializationError::NoMemory || copy.doc.overflowed()) {
            copy.status = JournalCopyStatus::Unavailable;
            return;
        }
        if (error) {
            copy.status = JournalCopyStatus::Invalid;
            return;
        }
        copy.status = JournalCopyStatus::Parsed;
    };
    readOne(mirrors.primaryFs, mirrors.primary);
    readOne(mirrors.secondaryFs, mirrors.secondary);
    return mirrors.primary.status != JournalCopyStatus::Unavailable &&
           mirrors.secondary.status != JournalCopyStatus::Unavailable;
}

bool removeJournalAfterConvergence(StorageManager& storage, const JournalLocation& location,
                                   JournalCopyStatus primaryStatus = JournalCopyStatus::Valid,
                                   JournalCopyStatus secondaryStatus = JournalCopyStatus::Valid) {
    if (!storage.isReady()) {
        return false;
    }
    StorageManager::SDLockBlocking lock(storage.getSDMutex());
    if (!lock) {
        return false;
    }
    fs::FS* primary = storage.getFilesystem();
    fs::FS* secondary = storage.getLittleFS();
    if (!primary) {
        return false;
    }
    if (secondary == primary) {
        secondary = nullptr;
    }
    const auto removeOne = [&](fs::FS* fs) { return !fs || storageRemoveFileIfPresent(*fs, location.path); };
    // Remove an invalid/missing mirror before the sole valid recovery record.
    // With two valid mirrors either may go first; a failed second removal still
    // leaves the other valid record for an idempotent retry.
    // Leave the fixed-size witness available across partial cleanup. The next
    // transaction on that card replaces it after its own NVS preparation.
    return primaryStatus == JournalCopyStatus::Valid && secondaryStatus != JournalCopyStatus::Valid
               ? removeOne(secondary) && removeOne(primary)
               : removeOne(primary) && removeOne(secondary);
}

uint64_t allocateTransactionId(const char* sequenceKey, const JournalLocation& location, uint64_t selectedWatermark) {
    JournalOwnerRecord owner;
    if (!readJournalOwner(location.ownerKey, owner)) return 0;
    SettingsNvsReader reader(SETTINGS_NS_META);
    const int64_t storedSequence = reader.good() ? reader.getLong64(sequenceKey, 0) : 0;
    if (!reader.good() && reader.error() != ESP_ERR_NVS_NOT_FOUND) return 0;
    Preferences meta;
    if (!meta.begin(SETTINGS_NS_META, false)) {
        return 0;
    }
    const uint64_t sequence = storedSequence > 0 ? static_cast<uint64_t>(storedSequence) : 0;
    const uint64_t floor = std::max(owner.token, std::max(sequence, selectedWatermark));
    if (floor >= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        meta.end();
        return 0;
    }
    const uint64_t token = floor + 1u;
    const bool stored = meta.putLong64(sequenceKey, static_cast<int64_t>(token)) == sizeof(int64_t) &&
                        meta.getLong64(sequenceKey, 0) == static_cast<int64_t>(token);
    meta.end();
    return stored ? token : 0;
}

bool writeRestoreTransactionJournal(StorageManager& storage, uint64_t token, bool credentialsMutated,
                                    const RestoreCredentialSnapshot& credentialsBefore, bool profilesMutated,
                                    const std::vector<V1Profile>& profilesBefore) {
    PsramJson::Document doc;
    doc["_type"] = RESTORE_TRANSACTION_TYPE;
    doc["_version"] = RESTORE_TRANSACTION_VERSION;
    doc["token"] = token;
    doc["credentialsMutated"] = credentialsMutated;
    if (credentialsMutated) {
        writeCredentialSnapshotToJournal(doc["credentialsBefore"].to<JsonObject>(), credentialsBefore);
    }
    doc["profilesMutated"] = profilesMutated;
    if (profilesMutated) {
        JsonArray profiles = doc["profilesBefore"].to<JsonArray>();
        for (const V1Profile& profile : profilesBefore) {
            writeProfileToJournal(profiles.add<JsonObject>(), profile);
        }
    }
    return reserveJournal(storage, restoreJournalLocation, token, currentJournalOrigin(storage), doc);
}

JournalCopyStatus readRestoreTransactionJournal(const JsonDocument& doc,
                                                RestoreTransactionJournal& journal) {
    const int version = doc["_version"].as<int>();
    const bool legacy = version == 2 || version == 3;
    if (!exactV1JsonToken(doc["_type"], RESTORE_TRANSACTION_TYPE) ||
        !doc["_version"].is<int>() || (!legacy && version != RESTORE_TRANSACTION_VERSION) ||
        !doc["token"].is<int64_t>() || doc["token"].as<int64_t>() <= 0 ||
        !doc["credentialsMutated"].is<bool>() || !doc["profilesMutated"].is<bool>() ||
        !journalCrcValid(doc) || !readJournalOrigin(doc, legacy, journal.origin)) {
        return JournalCopyStatus::Invalid;
    }
    journal.token = static_cast<uint64_t>(doc["token"].as<int64_t>());
    journal.credentialsMutated = doc["credentialsMutated"].as<bool>();
    if (journal.credentialsMutated &&
        (!doc["credentialsBefore"].is<JsonObjectConst>() ||
         !readCredentialSnapshotFromJournal(doc["credentialsBefore"].as<JsonObjectConst>(),
                                            journal.credentialsBefore))) {
        return JournalCopyStatus::Invalid;
    }
    journal.profilesMutated = doc["profilesMutated"].as<bool>();
    if (journal.profilesMutated) {
        if (!doc["profilesBefore"].is<JsonArrayConst>() ||
            doc["profilesBefore"].size() > V1_PROFILE_CATALOG_MAX_COUNT) {
            return JournalCopyStatus::Invalid;
        }
        try {
            journal.profilesBefore.reserve(doc["profilesBefore"].size());
            for (JsonVariantConst value : doc["profilesBefore"].as<JsonArrayConst>()) {
                if (!value.is<JsonObjectConst>()) {
                    return JournalCopyStatus::Invalid;
                }
                V1Profile profile;
                if (!readProfileFromJournal(value.as<JsonObjectConst>(), profile)) {
                    return JournalCopyStatus::Invalid;
                }
                journal.profilesBefore.push_back(std::move(profile));
            }
        } catch (const std::bad_alloc&) {
            journal.profilesBefore.clear();
            return JournalCopyStatus::Unavailable;
        }
    }
    if (!legacy && journal.credentialsMutated && journal.credentialsBefore.sdRelevant !=
        (journal.origin.storage != JournalStorage::LittleFS)) return JournalCopyStatus::Invalid;
    if (legacy && journal.credentialsMutated && !journal.credentialsBefore.sdRelevant) {
        journal.origin.storage = JournalStorage::LittleFS;
    }
    const size_t expectedKeys = (legacy ? 6 : 9) + (journal.credentialsMutated ? 1 : 0) +
                                (journal.profilesMutated ? 1 : 0);
    if (!legacy && journal.origin.device != journalDevice()) return JournalCopyStatus::Foreign;
    return jsonHasExactSize(doc.as<JsonObjectConst>(), expectedKeys)
               ? JournalCopyStatus::Valid
               : JournalCopyStatus::Invalid;
}

bool writeProfileDeleteTransactionJournal(StorageManager& storage, uint64_t token, const V1Profile& profile,
                                          bool hadReferences) {
    PsramJson::Document doc;
    doc["_type"] = PROFILE_DELETE_TRANSACTION_TYPE;
    doc["_version"] = PROFILE_DELETE_TRANSACTION_VERSION;
    doc["token"] = static_cast<int64_t>(token);
    doc["hadReferences"] = hadReferences;
    writeProfileToJournal(doc["profile"].to<JsonObject>(), profile);
    return reserveJournal(storage, deleteJournalLocation, token, currentJournalOrigin(storage), doc);
}

JournalCopyStatus readProfileDeleteTransactionJournal(const JsonDocument& doc,
                                                      ProfileDeleteTransactionJournal& journal) {
    const int version = doc["_version"].as<int>();
    const bool legacy = version == 2 || version == 3;
    if (!exactV1JsonToken(doc["_type"], PROFILE_DELETE_TRANSACTION_TYPE) ||
        !doc["_version"].is<int>() || (!legacy && version != PROFILE_DELETE_TRANSACTION_VERSION) ||
        !doc["token"].is<int64_t>() || doc["token"].as<int64_t>() <= 0 ||
        !doc["hadReferences"].is<bool>() || !doc["profile"].is<JsonObjectConst>() ||
        !journalCrcValid(doc) || !readJournalOrigin(doc, legacy, journal.origin) ||
        !jsonHasExactSize(doc.as<JsonObjectConst>(), legacy ? 6 : 9)) {
        return JournalCopyStatus::Invalid;
    }
    if (!legacy && journal.origin.device != journalDevice()) return JournalCopyStatus::Foreign;
    journal.token = static_cast<uint64_t>(doc["token"].as<int64_t>());
    journal.hadReferences = doc["hadReferences"].as<bool>();
    return readProfileFromJournal(doc["profile"].as<JsonObjectConst>(), journal.profile)
               ? JournalCopyStatus::Valid
               : JournalCopyStatus::Invalid;
}

struct MirroredJournalMessages {
    const char* invalidCopies;
    const char* ambiguousPendingCopies;
    const char* committedOrObsolete;
    const char* cleanupRetry;
};

bool journalParticipantsAvailable(StorageManager& storage, const JournalLocation& location,
                                  const JournalOrigin& origin, uint64_t token, bool matchingLegacyMirrors,
                                  uint32_t lockTimeoutMs) {
    if (origin.storage == JournalStorage::LittleFS) return !storage.isSDCard();
    if (!storage.isSDCard()) return false;
    // A sole legacy SD copy can be a pending original or an obsolete copy
    // left after an older firmware rolled back without the card. Without
    // matching peers, replay could undo later acknowledged edits.
    if (origin.storage == JournalStorage::Legacy) return matchingLegacyMirrors;
    if (origin.storage == JournalStorage::Mirrored && !storage.getLittleFS()) return false;
    StorageManager::SDLockTimed lock(storage.getSDMutex(), lockTimeoutMs);
    fs::FS* card = storage.getFilesystem();
    return lock && card && readCardWitness(*card, location.cardPath,
        {token, origin.cardWitness, JournalPhase::Preparing});
}

template <typename Journal, typename ReadJournal, typename JournalsEqual, typename RecoverPending>
bool resolveMirroredTransactionJournal(StorageManager& storage, const JournalLocation& location,
                                       uint64_t commitWatermark,
                                       const MirroredJournalMessages& messages, ReadJournal readJournal,
                                       JournalsEqual journalsEqual, RecoverPending recoverPending, bool apply,
                                       bool* pendingEffects = nullptr) {
    if (pendingEffects) *pendingEffects = true;
    JournalOwnerRecord owner;
    if (!readJournalOwner(location.ownerKey, owner)) return false;
    if (owner.token != 0) {
        // Preparation cannot begin while an earlier transaction of this kind
        // is unresolved. Retain that fact even after the owner slot advances.
        const uint64_t settled = owner.phase == JournalPhase::RolledBack ? owner.token : owner.token - 1u;
        commitWatermark = std::max(commitWatermark, settled);
    }
    const bool preparing = owner.phase == JournalPhase::Preparing && owner.token > commitWatermark;
    const bool recoveryReserved = owner.phase == JournalPhase::Pending && owner.token > commitWatermark;
    const auto recordRollback = [&](uint64_t token, uint64_t cardWitness) {
        return writeJournalOwner(location.ownerKey, {token, cardWitness, JournalPhase::RolledBack});
    };

    JournalMirrors mirrors;
    const uint32_t lockTimeoutMs = apply ? 500 : 0;
    if (!loadJournalMirrors(storage, location.path, location.maxBytes, mirrors, lockTimeoutMs)) {
        return false;
    }
    if (mirrors.primary.status == JournalCopyStatus::Missing &&
        mirrors.secondary.status == JournalCopyStatus::Missing) {
        if (pendingEffects) *pendingEffects = recoveryReserved;
        return !recoveryReserved && (!preparing || !apply || recordRollback(owner.token, owner.cardWitness));
    }

    Journal primaryJournal;
    Journal secondaryJournal;
    const auto validateCopy = [&](JournalCopy& copy, Journal& journal) {
        if (copy.status == JournalCopyStatus::Parsed) {
            copy.status = readJournal(copy.doc, journal);
        }
    };
    validateCopy(mirrors.primary, primaryJournal);
    validateCopy(mirrors.secondary, secondaryJournal);

    // A journal that could not be read or staged is still authoritative
    // unknown state, not corrupt input. Never discard it in favor of another
    // mirror or remove it as an invalid copy.
    if (mirrors.primary.status == JournalCopyStatus::Unavailable ||
        mirrors.secondary.status == JournalCopyStatus::Unavailable ||
        mirrors.primary.status == JournalCopyStatus::Foreign ||
        mirrors.secondary.status == JournalCopyStatus::Foreign) {
        return false;
    }

    const bool primaryValid = mirrors.primary.status == JournalCopyStatus::Valid;
    const bool secondaryValid = mirrors.secondary.status == JournalCopyStatus::Valid;
    if (!primaryValid && !secondaryValid) {
        Serial.println(messages.invalidCopies);
        return false;
    }

    const Journal* journal = primaryValid ? &primaryJournal : &secondaryJournal;
    if (primaryValid && secondaryValid && !journalsEqual(primaryJournal, secondaryJournal)) {
        const bool primaryCommitted = primaryJournal.token <= commitWatermark;
        const bool secondaryCommitted = secondaryJournal.token <= commitWatermark;
        if (primaryCommitted && secondaryCommitted) {
            journal = nullptr;
        } else if (primaryCommitted != secondaryCommitted) {
            journal = primaryCommitted ? &secondaryJournal : &primaryJournal;
        } else {
            Serial.println(messages.ambiguousPendingCopies);
            return false;
        }
    }

    // A corrupt SD payload can be replaced by its good mirror only when the
    // independent witness identifies the mounted card as that participant.
    // Do not delete an unrelated corrupt record during local-only cleanup.
    if (storage.isSDCard() && mirrors.primary.status == JournalCopyStatus::Invalid &&
        (!journal || journal->origin.cardWitness == 0 ||
         !journalParticipantsAvailable(storage, location, journal->origin, journal->token, false,
                                       lockTimeoutMs))) return false;

    // Settled records are cleanup-only. A prepared local record may also be
    // retired without replay because no external effect was admitted yet.
    if (journal && journal->token > commitWatermark) {
        const bool matchingOwner = journal->token == owner.token && journal->origin.cardWitness == owner.cardWitness;
        if (((preparing || recoveryReserved) && !matchingOwner) ||
            (journal->origin.device != 0 && !preparing && !recoveryReserved)) {
            Serial.println("[Settings] Transaction journal disagrees with its NVS recovery record");
            return false;
        }
        if (!preparing) {
            const bool matchingLegacyMirrors = primaryValid && secondaryValid &&
                journalsEqual(primaryJournal, secondaryJournal);
            if (!journalParticipantsAvailable(storage, location, journal->origin, journal->token,
                                              matchingLegacyMirrors, lockTimeoutMs)) {
                Serial.println("[Settings] Waiting for transaction storage participants");
                return false;
            }
            if (!apply) return true;
            if (!recoverPending(*journal)) return false;
        }
        if (pendingEffects) *pendingEffects = false;
        if (!apply) return true;
        if (!recordRollback(journal->token, journal->origin.cardWitness)) return false;
    } else {
        if (recoveryReserved || (preparing && apply && !recordRollback(owner.token, owner.cardWitness))) return false;
        if (pendingEffects) *pendingEffects = false;
        if (!apply) return true;
        Serial.println(messages.committedOrObsolete);
    }

    if (!removeJournalAfterConvergence(storage, location, mirrors.primary.status,
                                       mirrors.secondary.status)) {
        if (messages.cleanupRetry) {
            Serial.println(messages.cleanupRetry);
        }
        return false;
    }
    return true;
}

ProfileOperationResult profileOperationResult(ProfileStorageStatus status, const String& error = "") {
    ProfileOperationResult result;
    result.status = status;
    result.error = error;
    return result;
}

bool captureRestoreCredentialSnapshot(StorageManager& storage, RestoreCredentialSnapshot& snapshot,
                                      const V1Settings* settings) {
    SettingsNvsReader prefs(WIFI_CLIENT_NS);
    if (!prefs.good() && prefs.error() != ESP_ERR_NVS_NOT_FOUND) return false;
    if (prefs.good()) {
        const auto read = [&](const char* key, bool& present, String& encoded) {
            present = prefs.isKey(key);
            if (!prefs.good()) return false;
            if (!present) return true;
            encoded = prefs.getString(key, "", true);
            String decoded;
            return prefs.good() && encoded.length() <= kMaxEncodedWifiPasswordBytes &&
                   decodeStoredObfuscatedChecked(encoded, decoded);
        };
        for (size_t i = 0; i < kWifiStaSlotCount; ++i) {
            if (!read(kNvsWifiStaSlotPassword[i], snapshot.passwordPresent[i], snapshot.passwordValues[i])) return false;
        }
        if (!read(kNvsWifiPassword, snapshot.legacyPasswordPresent, snapshot.legacyPasswordValue)) return false;
    }

    snapshot.sdRelevant = storage.isReady() && storage.isSDCard();
    if (!snapshot.sdRelevant) {
        return true;
    }
    StorageManager::SDLockBlocking lock(storage.getSDMutex());
    if (!lock) {
        return false;
    }
    fs::FS* fs = storage.getFilesystem();
    if (!fs) {
        return false;
    }
    PsramJson::Document secretDocument;
    String secretPath;
    const WifiClientSecretReadStatus secretStatus = readWifiClientSecretDocument(fs, secretDocument, secretPath);
    if (secretStatus == WifiClientSecretReadStatus::Unavailable ||
        secretStatus == WifiClientSecretReadStatus::Invalid) return false;
    snapshot.sdFilePresent = secretStatus == WifiClientSecretReadStatus::Valid;
    if (!snapshot.sdFilePresent) {
        lock.release();
        // A legacy settings backup may be the only password store. Recovery
        // refreshes that backup after rollback, so retain its effective password
        // in the existing NVS rollback record before any replacement occurs.
        // Existing NVS (including explicit empty) and sidecar bytes stay exact.
        if (settings) for (size_t index = 0; index < kWifiStaSlotCount; ++index) {
            if (!settings->wifiStaSlots[index].isConfigured() || snapshot.passwordPresent[index] ||
                (index == 0 && snapshot.legacyPasswordPresent)) continue;
            String decoded;
            if (!readRecoverableWifiPassword(storage, index, *settings,
                                            snapshot.passwordValues[index], snapshot.passwordPresent[index]) ||
                (snapshot.passwordPresent[index] &&
                 !decodeStoredObfuscatedChecked(snapshot.passwordValues[index], decoded))) return false;
        }
        return true;
    }
    File file = fs->open(secretPath, FILE_READ);
    if (!file) {
        return false;
    }
    const size_t expected = file.size();
    if (expected == 0 || expected > kMaxWifiSecretSnapshotBytes) {
        file.close();
        return false;
    }
    snapshot.sdFileBytes.reserve(expected);
    while (file.available() > 0) {
        const int value = file.read();
        if (value < 0) {
            break;
        }
        snapshot.sdFileBytes += static_cast<char>(value);
    }
    file.close();
    return snapshot.sdFileBytes.length() == expected;
}

bool restoreCredentialSnapshot(StorageManager& storage, const RestoreCredentialSnapshot& snapshot) {
    if (snapshot.sdRelevant && (!storage.isReady() || !storage.isSDCard())) return false;
    Preferences prefs;
    if (!prefs.begin(WIFI_CLIENT_NS, false)) {
        return false;
    }
    bool restored = true;
    const auto restoreKey = [&](const char* key, bool present, const String& value) {
        restored = writeCheckedNvsString(prefs, WIFI_CLIENT_NS, key, present, value) && restored;
    };
    for (size_t i = 0; i < kWifiStaSlotCount; ++i) {
        restoreKey(kNvsWifiStaSlotPassword[i], snapshot.passwordPresent[i], snapshot.passwordValues[i]);
    }
    restoreKey(kNvsWifiPassword, snapshot.legacyPasswordPresent, snapshot.legacyPasswordValue);
    prefs.end();
    if (!restored || !snapshot.sdRelevant) {
        return restored;
    }

    StorageManager::SDLockBlocking lock(storage.getSDMutex());
    if (!lock) {
        return false;
    }
    fs::FS* fs = storage.getFilesystem();
    if (!fs) {
        return false;
    }
    constexpr const char* tempPath = "/v1wifi_secret.restore.tmp";
    if (!snapshot.sdFilePresent) {
        const String rollbackPath = StorageManager::rollbackPathFor(WIFI_CLIENT_SD_SECRET_PATH);
        const StoragePathStatus liveStatus = storagePathStatus(*fs, WIFI_CLIENT_SD_SECRET_PATH);
        if (liveStatus == StoragePathStatus::Unavailable ||
            !storageRemoveFileIfPresent(*fs, rollbackPath)) return false;
        if (liveStatus == StoragePathStatus::Present &&
            !fs->rename(WIFI_CLIENT_SD_SECRET_PATH, rollbackPath.c_str())) return false;
        return storageRemoveFileIfPresent(*fs, rollbackPath) &&
               storagePathStatus(*fs, WIFI_CLIENT_SD_SECRET_PATH) == StoragePathStatus::Missing && restored;
    }
    if (!prepareWifiClientSecretReplacement(fs)) return false;
    if (fs->exists(tempPath)) {
        fs->remove(tempPath);
    }
    File file = fs->open(tempPath, FILE_WRITE);
    if (!file) {
        return false;
    }
    const size_t written = file.write(reinterpret_cast<const uint8_t*>(snapshot.sdFileBytes.c_str()),
                                      snapshot.sdFileBytes.length());
    file.flush();
    file.close();
    if (written != snapshot.sdFileBytes.length()) {
        fs->remove(tempPath);
        return false;
    }
    const auto matchesSnapshot = [&](const char* path) {
        File readback = fs->open(path, FILE_READ);
        if (!readback || readback.size() != snapshot.sdFileBytes.length()) return false;
        for (size_t index = 0; index < snapshot.sdFileBytes.length(); ++index) {
            if (readback.read() != static_cast<uint8_t>(snapshot.sdFileBytes[index])) return false;
        }
        return true;
    };
    return matchesSnapshot(tempPath) &&
           StorageManager::promoteTempFileWithRollback(*fs, tempPath, WIFI_CLIENT_SD_SECRET_PATH) &&
           matchesSnapshot(WIFI_CLIENT_SD_SECRET_PATH);
}

} // namespace

bool validateCurrentBackupDocumentShape(const JsonDocument& doc) {
    return validateCurrentBackupSchema(doc);
}

bool backupDocumentCanApply(const JsonDocument& doc, const V1Settings& current, V1ProfileManager& profiles) {
    std::vector<V1Profile> incomingProfiles;
    std::vector<V1Profile> existingProfiles;
    return validateBackupDocumentForApply(doc, current, profiles, incomingProfiles, existingProfiles,
                                          currentBackupReplacesProfileCatalog(doc));
}

bool SettingsManager::resolveRestoreTransaction(bool apply) {
    const MirroredJournalMessages messages = {
        "[Settings] ERROR: Restore journals exist but neither mirror is valid",
        "[Settings] ERROR: Divergent pending restore journals are ambiguous",
        "[Settings] Recovered committed/obsolete restore transaction",
        "[Settings] WARN: Restore journal cleanup will retry",
    };
    return resolveMirroredTransactionJournal<RestoreTransactionJournal>(
        *storage_, restoreJournalLocation, restoreCommitWatermark_, messages,
        readRestoreTransactionJournal, restoreJournalsEqual,
        [this](const RestoreTransactionJournal& journal) {
            bool recovered = true;
            if (journal.credentialsMutated) {
                recovered = restoreCredentialSnapshot(*storage_, journal.credentialsBefore) && recovered;
            }
            if (journal.profilesMutated) {
                if (!profiles_ || !profiles_->isReady()) {
                    profileReferenceRecoveryPending_ = true;
                    Serial.println("[Settings] Restore transaction recovery waiting for profile storage");
                    return false;
                }
                recovered = restoreProfileSnapshot(*profiles_, journal.profilesBefore) && recovered;
            }
            if (!recovered) {
                profileReferenceRecoveryPending_ = true;
                Serial.println("[Settings] ERROR: Pending restore transaction rollback incomplete");
                return false;
            }
            Serial.println("[Settings] Rolled back interrupted restore transaction");
            return true;
        }, apply, &restoreCredentialRecoveryPending_);
}

bool SettingsManager::resolveProfileDeleteTransaction(bool apply) {
    const MirroredJournalMessages messages = {
        "[Settings] ERROR: Profile-delete journals exist but neither mirror is valid",
        "[Settings] ERROR: Divergent pending profile-delete journals are ambiguous",
        "[Settings] Recovered committed/obsolete profile delete",
        nullptr,
    };
    return resolveMirroredTransactionJournal<ProfileDeleteTransactionJournal>(
        *storage_, deleteJournalLocation, profileDeleteCommitWatermark_, messages,
        readProfileDeleteTransactionJournal, deleteJournalsEqual,
        [this](const ProfileDeleteTransactionJournal& journal) {
            if (!profiles_->isReady()) {
                profileReferenceRecoveryPending_ = true;
                Serial.println("[Settings] Profile delete recovery waiting for profile storage");
                return false;
            }
            if (!profiles_->restoreProfileForTransaction(journal.profile).success) {
                profileReferenceRecoveryPending_ = true;
                Serial.printf("[Settings] ERROR: Could not restore profile '%s' after interrupted delete\n",
                              journal.profile.name.c_str());
                return false;
            }
            Serial.printf("[Settings] Restored profile '%s' after interrupted delete\n",
                          journal.profile.name.c_str());
            return true;
        }, apply);
}

bool SettingsManager::canOpenProfileStorage() {
    // Catalog initialization reconciles mirrored files before the settings
    // rollback can run. Admit that write only on the transaction's own media.
    return resolveRestoreTransaction(false) && resolveProfileDeleteTransaction(false);
}

SettingsManager::StorageMutationAdmission SettingsManager::admitStorageMutation() {
    if (!ensureSettingsLoaded()) return StorageMutationAdmission::SettingsUnavailable;
    if (!resolveWifiCredentialTransaction()) {
        return StorageMutationAdmission::WifiCredentialRecoveryPending;
    }
    if (!resolveRestoreTransaction() || !resolveProfileDeleteTransaction()) {
        return StorageMutationAdmission::StorageRecoveryPending;
    }
    return StorageMutationAdmission::Ready;
}

bool SettingsManager::resolveStorageTransactionsForMutation() {
    return admitStorageMutation() == StorageMutationAdmission::Ready;
}

bool SettingsManager::prepareBackupSnapshot() {
    if (!ensureSettingsLoaded()) return false;
    // Backups contain settings and profiles, not password-store bytes. A
    // synchronous backup can run inside a committed credential save; do not
    // replay or clear that transaction before its own caller finishes.
    return resolveRestoreTransaction() && resolveProfileDeleteTransaction();
}

ProfileOperationResult SettingsManager::deleteProfileAndReferences(const String& canonicalProfileName) {
    if (!ensureSettingsLoaded()) {
        return profileOperationResult(ProfileStorageStatus::IoError, "Settings recovery pending");
    }
    if (!resolveRestoreTransaction() || !resolveProfileDeleteTransaction()) {
        return profileOperationResult(ProfileStorageStatus::IoError, "Storage recovery pending");
    }

    V1Profile profile;
    const ProfileOperationResult loaded = profiles_->loadProfileResult(canonicalProfileName, profile, 0);
    if (!loaded.success()) {
        return loaded;
    }
    const bool hadReferences = settings_.slot0_default.profileName == profile.name ||
                               settings_.slot1_highway.profileName == profile.name ||
                               settings_.slot2_comfort.profileName == profile.name;
    const uint64_t token = allocateTransactionId(kNvsProfileDeleteTransactionSequence, deleteJournalLocation,
                                                 profileDeleteCommitWatermark_);
    if (token == 0 || !writeProfileDeleteTransactionJournal(*storage_, token, profile, hadReferences)) {
        return profileOperationResult(ProfileStorageStatus::IoError, "Failed to prepare profile delete");
    }

#ifdef UNIT_TEST
    if (profileDeleteInterruptAfterJournal_) {
        profileDeleteInterruptAfterJournal_ = false;
        return profileOperationResult(ProfileStorageStatus::IoError,
                                      "Simulated reset after profile delete journal");
    }
#endif

    const ProfileOperationResult deleted = profiles_->deleteProfileResult(profile.name, 250);
    if (!deleted.success()) {
        if (deleted.status == ProfileStorageStatus::Busy) {
            JournalOwnerRecord owner;
            if (!readJournalOwner(deleteJournalLocation.ownerKey, owner) ||
                owner.token != token || owner.phase != JournalPhase::Pending ||
                !writeJournalOwner(deleteJournalLocation.ownerKey, {owner.token, owner.cardWitness, JournalPhase::RolledBack}) ||
                !removeJournalAfterConvergence(*storage_, deleteJournalLocation)) {
                return profileOperationResult(ProfileStorageStatus::IoError,
                                              "Failed to cancel busy profile delete");
            }
            return deleted;
        }
        // An I/O failure can occur after part of the profile transaction was
        // attempted. Persisted assignments are still old, so recovery restores
        // the snapshotted profile before reporting the failure when possible.
        resolveProfileDeleteTransaction();
        return deleted;
    }

#ifdef UNIT_TEST
    if (profileDeleteInterruptAfterProfile_) {
        profileDeleteInterruptAfterProfile_ = false;
        return profileOperationResult(ProfileStorageStatus::IoError,
                                      "Simulated reset after profile delete");
    }
#endif

    V1Settings settingsBeforeDelete;
    if (!settingsBeforeDelete.copyFromChecked(settings_)) {
        resolveProfileDeleteTransaction();
        return profileOperationResult(ProfileStorageStatus::IoError,
                                      "Settings snapshot memory unavailable during profile delete");
    }
    const uint64_t deleteWatermarkBefore = profileDeleteCommitWatermark_;
    for (int slotIndex = 0; slotIndex < 3; ++slotIndex) {
        V1Settings::AutoPushSlotView slot = settings_.autoPushSlotView(slotIndex);
        if (slot.config.profileName == profile.name) {
            slot.config.profileName = "";
            // The slot editor requires an assigned profile for a volume override.
            // Clear the pair in this same commit. Legacy slot volumes stand alone.
            if (settings_.autoPushProfileSchemaVersion >= V1_PROFILE_V3_SCHEMA_VERSION && slot.volumeOverride) {
                slot.volumeOverride = false;
                slot.volume = slot.muteVolume = 0xFF;
            }
        }
    }
    profileDeleteCommitWatermark_ = token;
    // The authority commit is required even when the profile was unassigned;
    // otherwise a stale delete journal could later target a same-name profile.
    if (!saveDeferredBackup()) {
        settings_ = std::move(settingsBeforeDelete);
        profileDeleteCommitWatermark_ = deleteWatermarkBefore;
        clearDeferredPersistState();
        // The selected settings copy still contains the old assignments.
        // Recovery therefore restores the profile. If that compensation also
        // fails, the journal remains for the next boot to retry.
        resolveProfileDeleteTransaction();
        return profileOperationResult(ProfileStorageStatus::IoError,
                                      "Failed to persist cleared profile assignments");
    }


#ifdef UNIT_TEST
    if (profileDeleteInterruptAfterReferences_) {
        profileDeleteInterruptAfterReferences_ = false;
        return profileOperationResult(ProfileStorageStatus::IoError,
                                      "Simulated reset after profile assignment commit");
    }
#endif

    // At this point profile deletion and assignment clearing are both durable.
    // The settings watermark makes a leftover journal cleanup-only.
    bool leaveJournal = false;
#ifdef UNIT_TEST
    leaveJournal = leaveProfileDeleteJournalAfterCommit_;
    leaveProfileDeleteJournalAfterCommit_ = false;
#endif
    if (!leaveJournal && !removeJournalAfterConvergence(*storage_, deleteJournalLocation)) {
        Serial.println("[Settings] WARN: Committed profile delete journal cleanup will retry");
    }
    return profileOperationResult(ProfileStorageStatus::Success);
}

SettingsBackupApplyResult SettingsManager::applyBackupDocument(const JsonDocument& doc, bool deferBackupRewrite,
                                                               const SettingsRestoreWatchdog& watchdog,
                                                               SettingsBackupScope scope) {
    SettingsBackupApplyResult result;
    switch (admitStorageMutation()) {
    case StorageMutationAdmission::SettingsUnavailable:
        return result;
    case StorageMutationAdmission::WifiCredentialRecoveryPending:
        Serial.println("[Settings] ERROR: Cannot restore while WiFi credential recovery is pending");
        return result;
    case StorageMutationAdmission::StorageRecoveryPending:
        Serial.println("[Settings] ERROR: Cannot restore while storage recovery is pending");
        return result;
    case StorageMutationAdmission::Ready:
        break;
    }

    // Feed at restore phase boundaries and after completed profile transactions.
    auto feedWatchdog = [&watchdog]() {
        if (watchdog.feed) {
            watchdog.feed(watchdog.ctx);
        }
    };

    std::unique_ptr<RestoreApplyStaging> staging;
#ifdef UNIT_TEST
    if (restoreApplyStagingAllocationFailure_) {
        restoreApplyStagingAllocationFailure_ = false;
        Serial.println("[Settings] ERROR: Restore transaction staging memory unavailable");
        return result;
    }
#endif
    staging.reset(new (std::nothrow) RestoreApplyStaging());
    if (!staging) {
        Serial.println("[Settings] ERROR: Restore transaction staging memory unavailable");
        return result;
    }

    V1Settings& settingsBefore = staging->settingsBefore;
    std::vector<V1Profile>& incomingProfiles = staging->incomingProfiles;
    std::vector<V1Profile>& profilesBefore = staging->profilesBefore;
    PreparedProfileSlotFields& preparedSlots = staging->preparedSlots;
    PreparedNetworkFields& preparedNetwork = staging->preparedNetwork;
    PreparedObdFields& preparedObd = staging->preparedObd;
    RestoreCredentialSnapshot& credentialsBefore = staging->credentialsBefore;
    if (!settingsBefore.copyFromChecked(settings_)) {
        Serial.println("[Settings] ERROR: Settings snapshot memory unavailable before restore");
        return result;
    }
    const bool restorePendingBefore = restorePending_;
    const uint64_t restoreWatermarkBefore = restoreCommitWatermark_;
    const bool profilesOnly = scope == SettingsBackupScope::ProfilesOnly;
    const bool replaceProfiles = profilesOnly || currentBackupReplacesProfileCatalog(doc);
    if (!validateBackupDocumentForApply(doc, settingsBefore, *profiles_, incomingProfiles, profilesBefore,
                                        replaceProfiles, &preparedSlots, &preparedNetwork, &preparedObd, scope)) {
        Serial.println("[Settings] ERROR: Backup document failed transaction validation");
        return result;
    }
    if (!profilesOnly && !captureRestoreCredentialSnapshot(*storage_, credentialsBefore, &settingsBefore)) {
        Serial.println("[Settings] ERROR: Failed to snapshot credential stores before restore");
        return result;
    }

    const bool credentialsMutated = !profilesOnly && preparedNetwork.mutatesCredentials;
    const bool profilesMutated = !incomingProfiles.empty() || (replaceProfiles && !profilesBefore.empty());
    const bool externalStoresMutated = credentialsMutated || profilesMutated;
    bool journalWritten = false;
    uint64_t restoreToken = 0;
    if (externalStoresMutated) {
        restoreToken = allocateTransactionId(kNvsRestoreTransactionSequence, restoreJournalLocation,
                                             restoreCommitWatermark_);
        if (restoreToken == 0 ||
            !writeRestoreTransactionJournal(*storage_, restoreToken, credentialsMutated, credentialsBefore,
                                            profilesMutated, profilesBefore)) {
            Serial.println("[Settings] ERROR: Failed to prepare durable restore transaction");
            return result;
        }
        journalWritten = true;
    }

    const auto rollback = [&]() {
        settings_ = std::move(settingsBefore);
        restorePending_ = restorePendingBefore;
        restoreCommitWatermark_ = restoreWatermarkBefore;
        if (journalWritten && !resolveRestoreTransaction()) {
            profileReferenceRecoveryPending_ = true;
            Serial.println("[Settings] ERROR: Restore rollback incomplete");
        }
    };

    if (!profilesOnly &&
        !applyPreparedNetworkFields(doc, preparedNetwork, settings_, *storage_, BackupRestoreScope::Full,
                                    deferBackupRewrite)) {
        Serial.println("[Settings] ERROR: Network credential restore failed; rolling back document");
        rollback();
        return result;
    }
    feedWatchdog();

#ifdef UNIT_TEST
    if (restoreInterruptAfterCredentials_) {
        restoreInterruptAfterCredentials_ = false;
        Serial.println("[Settings] TEST: Simulating reset after restore credential writes");
        return result;
    }
#endif

    if (!profilesOnly) {
        applyBackupDisplayFields(doc, settings_, BackupRestoreScope::Full);
        applyBackupAudioFields(doc, settings_, BackupRestoreScope::Full);
    }
    applyBackupProfileSlotFields(doc, settings_, BackupRestoreScope::Full, preparedSlots, scope);
    if (!profilesOnly) {
        applyPreparedObdFields(doc, settings_, BackupRestoreScope::Full, preparedObd);
        applyBackupAlpAndGpsFields(doc, settings_);
        healBackupRestoreConflicts(settings_, "restored");
    } else {
        const auto beforeSlot = settingsBefore.autoPushSlotView(settingsBefore.activeSlot);
        const auto afterSlot = settings_.autoPushSlotView(settings_.activeSlot);
        // As with ordinary settings setters, count an attempted A -> B -> A
        // even if persistence later rolls back; this is not a durable revision.
        if ((settingsBefore.activeSlot != settings_.activeSlot || beforeSlot.alertPersist != afterSlot.alertPersist ||
             beforeSlot.priorityArrow != afterSlot.priorityArrow) && displayConfigurationRevision_ != UINT32_MAX) {
            ++displayConfigurationRevision_;
        }
    }
    feedWatchdog();

    if (replaceProfiles) {
        // Exact catalog replacement shares the same rollback snapshot and NVS
        // commit watermark as the profile writes below. Retire absent names
        // first so a case-only name replacement can be saved and recovered.
        for (const V1Profile& prior : profilesBefore) {
            bool retained = false;
            for (const V1Profile& incoming : incomingProfiles) {
                retained |= prior.name == incoming.name;
            }
            if (!retained && !profiles_->deleteProfileResult(prior.name, 250).success()) {
                Serial.println("[Settings] ERROR: Profile replacement failed; rolling back document");
                rollback();
                return result;
            }
            feedWatchdog();
        }
    }

    for (const V1Profile& profile : incomingProfiles) {
        const ProfileSaveResult saveResult = profiles_->saveProfile(profile);
        if (!saveResult.success) {
            Serial.println("[Settings] ERROR: Profile restore failed; rolling back document");
            rollback();
            return result;
        }
        // A mirrored save is a complete storage transaction. Give the next
        // profile a fresh window without masking a stall within one save.
        feedWatchdog();
    }

#ifdef UNIT_TEST
    if (restoreInterruptAfterProfiles_) {
        restoreInterruptAfterProfiles_ = false;
        Serial.println("[Settings] TEST: Simulating reset after restore profile writes");
        return result;
    }
#endif

    const bool wasRestorePending = restorePending_;
    clearRestorePending();
    if (journalWritten) {
        // This value becomes authoritative only when the A/B settings generation
        // commits. Until then the filesystem journal remains rollback intent.
        restoreCommitWatermark_ = restoreToken;
    }

    // Phase 4 done: profile writes are finished and the A/B NVS rewrite below is
    // about to start with a full watchdog window in front of it.  The rewrite
    // itself lives in persistSettingsAtomically()/saveDeferredBackup() and is
    // not instrumented here.
    feedWatchdog();

    if (deferBackupRewrite) {
        if (!saveDeferredBackup()) {
            restorePending_ = wasRestorePending;
            Serial.println("[Settings] ERROR: Failed to persist restored settings_");
            rollback();
            return result;
        }
    } else {
        if (!persistSettingsAtomically()) {
            restorePending_ = wasRestorePending;
            Serial.println("[Settings] ERROR: Failed to persist restored settings_");
            rollback();
            return result;
        }
        noteNvsCommitWithoutBackupIntent();
    }

    // Phase 5 done: persist finished; hand the caller a fresh window to build
    // and send its response on.
    feedWatchdog();

    if (journalWritten) {
        bool leaveJournal = false;
#ifdef UNIT_TEST
        leaveJournal = leaveRestoreJournalAfterCommit_;
        leaveRestoreJournalAfterCommit_ = false;
#endif
        if (!leaveJournal &&
            !removeJournalAfterConvergence(*storage_, restoreJournalLocation)) {
            Serial.println("[Settings] WARN: Committed restore journal cleanup will retry on boot");
        }
    }

    result.success = true;
    result.profilesRestored = static_cast<int>(incomingProfiles.size());
    return result;
}

bool SettingsManager::migrateAutoPushProfilesToV2(bool* currentReferencesValidated) {
    if (currentReferencesValidated) *currentReferencesValidated = false;
    if (profileReferenceRecoveryPending_) {
        Serial.println("[Settings] Profile recovery incomplete; deferring profile migration");
        return false;
    }
    if (!profiles_ || !profiles_->isReady() || !resolveStorageTransactionsForMutation()) return false;

    std::vector<V1Profile> catalog;
    // Pre-cap installations may contain more profiles than the supported
    // complete-catalog envelope. Migration may inspect that catalog, but it
    // never writes a lossy/truncated replacement; the operator can delete
    // profiles until the bounded migration is representable.
    if (!profiles_->snapshotProfiles(catalog, 250, true).success()) return false;
    if (catalog.size() > V1_PROFILE_CATALOG_MAX_COUNT) return false;
    if (settings_.autoPushProfileSchemaVersion == V1_PROFILE_SCHEMA_VERSION) {
        for (const V1Profile& profile : catalog) {
            if (profile.schemaVersion != V1_PROFILE_SCHEMA_VERSION) return false;
        }
        const V1Settings& state = settings_;
        for (int slotIndex = 0; slotIndex < 3; ++slotIndex) {
            const auto slot = state.autoPushSlotView(slotIndex);
            if (slot.config.mode != V1_MODE_UNKNOWN ||
                (slot.volumeOverride ? !isConfiguredSlotVolumePair(slot.volume, slot.muteVolume)
                                     : slot.volume != 0xFF || slot.muteVolume != 0xFF) ||
                (slot.darkMode && !slot.darkModeOverride) || slot.muteToZero) {
                return false;
            }
            if (slot.config.profileName.length() == 0) continue;
            bool found = false;
            for (const V1Profile& profile : catalog) found |= profile.name == slot.config.profileName;
            if (!found) return false;
        }
        if (currentReferencesValidated) *currentReferencesValidated = true;
        return true;
    }
    if (isVersionedV1ProfileSchema(settings_.autoPushProfileSchemaVersion)) {
        const bool preserveModifiers = settings_.autoPushProfileSchemaVersion >= V1_PROFILE_V3_SCHEMA_VERSION;
        // Profile-file reads already validated each old schema and migrated
        // its object in memory. Re-emit the complete catalog as v4
        // through the existing atomic ProfilesOnly restore transaction.
        for (const V1Profile& profile : catalog) {
            if (profile.schemaVersion != V1_PROFILE_SCHEMA_VERSION) return false;
        }
        PsramJson::Document migration;
        migration["autoPushEnabled"] = settings_.autoPushEnabled;
        migration["activeSlot"] = settings_.activeSlot;
        migration["autoPushProfileSchemaVersion"] = V1_PROFILE_SCHEMA_VERSION;
        for (int slotIndex = 0; slotIndex < 3; ++slotIndex) {
            const auto slot = settings_.autoPushSlotView(slotIndex);
            char key[32];
            std::snprintf(key, sizeof(key), "slot%dProfileName", slotIndex);
            migration[key] = slot.config.profileName;
            std::snprintf(key, sizeof(key), "slot%dMode", slotIndex);
            migration[key] = 0;
            std::snprintf(key, sizeof(key), "slot%dVolume", slotIndex);
            migration[key] = preserveModifiers ? slot.volume : 255;
            std::snprintf(key, sizeof(key), "slot%dMuteVolume", slotIndex);
            migration[key] = preserveModifiers ? slot.muteVolume : 255;
            std::snprintf(key, sizeof(key), "slot%dDarkMode", slotIndex);
            migration[key] = preserveModifiers && slot.darkMode;
            std::snprintf(key, sizeof(key), "slot%dVolumeOverride", slotIndex);
            migration[key] = preserveModifiers && slot.volumeOverride;
            std::snprintf(key, sizeof(key), "slot%dDarkModeOverride", slotIndex);
            migration[key] = preserveModifiers && slot.darkModeOverride;
            std::snprintf(key, sizeof(key), "slot%dMuteToZero", slotIndex);
            migration[key] = false;
        }
        JsonArray migratedProfiles = migration["profiles"].to<JsonArray>();
        for (const V1Profile& profile : catalog) {
            JsonObject entry = migratedProfiles.add<JsonObject>();
            entry["schemaVersion"] = V1_PROFILE_SCHEMA_VERSION;
            entry["name"] = profile.name;
            entry["description"] = profile.description;
            appendV1DetectorConfiguration(entry["detector"].to<JsonObject>(), profile.detector);
            appendV1InTheBoxSettings(entry["inTheBox"].to<JsonObject>(), profile.inTheBox);
            JsonArray bytes = entry["bytes"].to<JsonArray>();
            for (uint8_t byte : profile.settings.bytes) bytes.add(byte);
        }
        if (migration.overflowed()) return false;
#ifdef UNIT_TEST
        if (autoPushMigrationInterruptAfterProfiles_) {
            autoPushMigrationInterruptAfterProfiles_ = false;
            restoreInterruptAfterProfiles_ = true;
        }
#endif
        V1Settings preMigrationSettings;
        if (!preMigrationSettings.copyFromChecked(settings_)) return false;
        const SettingsBackupApplyResult migrated =
            applyBackupDocument(migration, true, SettingsRestoreWatchdog{},
                                SettingsBackupScope::ProfilesOnly);
        if (!migrated.success) settings_ = std::move(preMigrationSettings);
        return migrated.success;
    }
    struct Variant {
        String sourceName;
        String effectiveName;
        V1Profile profile;
    };
    std::vector<V1Profile> legacyCatalog;
    std::vector<Variant> variants;
    try {
        // Secure every STL growth needed by legacy migration before changing
        // the local candidate or entering applyBackupDocument(), whose journal
        // makes later failures transactional rather than safely retryable.
        catalog.reserve(V1_PROFILE_CATALOG_MAX_COUNT);
        legacyCatalog.reserve(catalog.size());
        variants.reserve(3);
    } catch (const std::bad_alloc&) {
        return false;
    }
    for (const V1Profile& source : catalog) {
        V1Profile copy = source;
        if (!profileStringFieldsEqual(source, copy)) return false;
        try {
            legacyCatalog.push_back(std::move(copy));
        } catch (const std::bad_alloc&) {
            return false;
        }
        if (!profileStringFieldsEqual(source, legacyCatalog.back())) return false;
    }

    // Upgrade unassigned catalog entries without activating the old, unused
    // profile metadata fields. User bytes were the only profile-owned command
    // in the legacy executor.
    for (V1Profile& profile : catalog) {
        profile.schemaVersion = V1_PROFILE_SCHEMA_VERSION;
        profile.detector = V1DetectorConfiguration{};
    }

    const auto findLegacy = [&](const String& name) -> const V1Profile* {
        for (const V1Profile& profile : legacyCatalog) {
            if (profile.name == name) return &profile;
        }
        return nullptr;
    };
    const auto catalogIndex = [&](const String& name) -> int {
        for (size_t i = 0; i < catalog.size(); ++i) {
            if (catalog[i].name == name) return static_cast<int>(i);
        }
        return -1;
    };
    const auto nameAvailable = [&](const String& name) {
        for (const V1Profile& profile : catalog) {
            if (profileCanonicalNamesCollide(profile.name, name)) return false;
        }
        return true;
    };
    const auto uniqueName = [&](const String& stem, const char* fixedSuffix) {
        for (unsigned collisionOrdinal = 1; collisionOrdinal < 1000; ++collisionOrdinal) {
            String candidate;
            if (!buildMigratedProfileNameCandidate(stem, fixedSuffix, collisionOrdinal, candidate)) {
                return String();
            }
            if (nameAvailable(candidate)) return candidate;
        }
        return String();
    };
    const auto sameApplication = [](const V1Profile& lhs, const V1Profile& rhs) {
        return lhs.detector == rhs.detector &&
               memcmp(lhs.settings.bytes, rhs.settings.bytes, sizeof(lhs.settings.bytes)) == 0;
    };

    String assignedNames[3];
    V1Settings legacySettings;
    if (!legacySettings.copyFromChecked(settings_)) return false;
    const V1Settings& legacySettingsView = legacySettings;
    for (int slotIndex = 0; slotIndex < 3; ++slotIndex) {
        const V1Settings::ConstAutoPushSlotView slot = legacySettingsView.autoPushSlotView(slotIndex);
        const V1Profile* source = findLegacy(slot.config.profileName);
        V1Profile effective = source ? *source : V1Profile();
        if (source && !profileStringFieldsEqual(*source, effective)) return false;
        effective.schemaVersion = V1_PROFILE_SCHEMA_VERSION;
        effective.detector = V1DetectorConfiguration{};
        effective.detector.userSettingsPolicy = source ? V1UserSettingsPolicy::Value
                                                       : V1UserSettingsPolicy::Unchanged;
        if (source) {
            // This is the exact legacy applySlotMuteToZero transform.
            if (slot.muteToZero) {
                effective.settings.bytes[0] &= static_cast<uint8_t>(~0x10u);
            } else {
                effective.settings.bytes[0] |= 0x10u;
            }
        }
        if (slot.config.mode != V1_MODE_UNKNOWN) {
            effective.detector.modePolicy = V1ModePolicy::Value;
            effective.detector.mode = static_cast<uint8_t>(slot.config.mode);
        }
        // Legacy Auto-Push always sent one display command, including for an
        // otherwise-empty slot. Off means the legacy completely-dark command.
        effective.detector.displayPolicy = slot.darkMode ? V1DisplayPolicy::Off : V1DisplayPolicy::On;
        if (slot.darkMode) effective.detector.bluetoothLedPolicy = V1BluetoothLedPolicy::Off;
        if (isConfiguredSlotVolumePair(slot.volume, slot.muteVolume)) {
            effective.detector.volumePolicy = V1VolumePolicy::Temporary;
            effective.detector.mainVolume = slot.volume;
            effective.detector.mutedVolume = slot.muteVolume;
        }

        String sourceKey;
        if (source && !exactStringCopy(source->name, sourceKey)) return false;
        bool reused = false;
        for (size_t variantIndex = 0; variantIndex < variants.size(); ++variantIndex) {
            const Variant& variant = variants[variantIndex];
            if (variant.sourceName == sourceKey && sameApplication(variant.profile, effective)) {
                if (!exactStringCopy(variant.effectiveName, assignedNames[slotIndex])) return false;
                reused = true;
                break;
            }
        }
        if (reused) continue;

        String effectiveName;
        const bool firstSourceVariant = [&]() {
            for (size_t variantIndex = 0; variantIndex < variants.size(); ++variantIndex) {
                const Variant& variant = variants[variantIndex];
                if (variant.sourceName == sourceKey) return false;
            }
            return true;
        }();
        if (source && firstSourceVariant) {
            if (!exactStringCopy(source->name, effectiveName)) return false;
            const int index = catalogIndex(effectiveName);
            if (index < 0) return false;
            effective.name = effectiveName;
            if (effective.name.length() != effectiveName.length() || effective.name != effectiveName) return false;
            catalog[static_cast<size_t>(index)] = effective;
            if (!profileStringFieldsEqual(catalog[static_cast<size_t>(index)], effective)) return false;
        } else {
            // Slot labels intentionally allow display characters that profile
            // names reject. Use a stable safe suffix rather than laundering a
            // legal label into an invalid filesystem name.
            char safeSlotBytes[8];
            const int safeSlotLength = std::snprintf(safeSlotBytes, sizeof(safeSlotBytes), "Slot %d", slotIndex + 1);
            if (safeSlotLength <= 0 || static_cast<size_t>(safeSlotLength) >= sizeof(safeSlotBytes)) return false;
            String safeSlot(safeSlotBytes);
            if (safeSlot.length() != static_cast<size_t>(safeSlotLength)) return false;
            String stem = source ? source->name : String("Auto-Push");
            if (stem.length() != (source ? source->name.length() : std::strlen("Auto-Push"))) return false;
            String fixedSuffix = source ? String(" - ") : String(" ");
            if (fixedSuffix.length() != (source ? 3u : 1u)) return false;
            const size_t expectedSuffixLength = fixedSuffix.length() + safeSlot.length();
            fixedSuffix += safeSlot;
            if (fixedSuffix.length() != expectedSuffixLength) return false;
            effectiveName = uniqueName(stem, fixedSuffix.c_str());
            if (effectiveName.length() == 0) return false;
            effective.name = effectiveName;
            if (effective.name.length() != effectiveName.length() || effective.name != effectiveName) return false;
            if (!source) {
                effective.description = "Migrated Auto-Push detector configuration";
                if (effective.description.length() !=
                    std::strlen("Migrated Auto-Push detector configuration")) return false;
            }
            if (catalog.size() >= V1_PROFILE_CATALOG_MAX_COUNT) return false;
            catalog.push_back(effective);
            if (!profileStringFieldsEqual(catalog.back(), effective)) return false;
        }
        if (variants.size() >= 3) return false;
        variants.emplace_back();
        Variant& variant = variants.back();
        if (!exactStringCopy(sourceKey, variant.sourceName) ||
            !exactStringCopy(effectiveName, variant.effectiveName)) return false;
        variant.profile = effective;
        if (!profileStringFieldsEqual(variant.profile, effective)) return false;
        if (variant.sourceName != sourceKey || variant.effectiveName != effectiveName ||
            !profileStringFieldsEqual(variant.profile, effective)) return false;
        if (!exactStringCopy(effectiveName, assignedNames[slotIndex])) return false;
    }

    PsramJson::Document migration;
    migration["autoPushEnabled"] = settings_.autoPushEnabled;
    migration["activeSlot"] = settings_.activeSlot;
    migration["autoPushProfileSchemaVersion"] = V1_PROFILE_SCHEMA_VERSION;
    for (int slotIndex = 0; slotIndex < 3; ++slotIndex) {
        char key[32];
        std::snprintf(key, sizeof(key), "slot%dProfileName", slotIndex);
        migration[key] = assignedNames[slotIndex];
        std::snprintf(key, sizeof(key), "slot%dMode", slotIndex);
        migration[key] = 0;
        std::snprintf(key, sizeof(key), "slot%dVolume", slotIndex);
        migration[key] = 255;
        std::snprintf(key, sizeof(key), "slot%dMuteVolume", slotIndex);
        migration[key] = 255;
        std::snprintf(key, sizeof(key), "slot%dDarkMode", slotIndex);
        migration[key] = false;
        std::snprintf(key, sizeof(key), "slot%dMuteToZero", slotIndex);
        migration[key] = false;
    }
    JsonArray profiles = migration["profiles"].to<JsonArray>();
    for (const V1Profile& profile : catalog) {
        JsonObject entry = profiles.add<JsonObject>();
        entry["schemaVersion"] = V1_PROFILE_SCHEMA_VERSION;
        entry["name"] = profile.name;
        entry["description"] = profile.description;
        appendV1DetectorConfiguration(entry["detector"].to<JsonObject>(), profile.detector);
        appendV1InTheBoxSettings(entry["inTheBox"].to<JsonObject>(), profile.inTheBox);
        JsonArray bytes = entry["bytes"].to<JsonArray>();
        for (uint8_t byte : profile.settings.bytes) bytes.add(byte);
    }
    if (migration.overflowed()) return false;

#ifdef UNIT_TEST
    if (autoPushMigrationInterruptAfterProfiles_) {
        autoPushMigrationInterruptAfterProfiles_ = false;
        restoreInterruptAfterProfiles_ = true;
    }
#endif

    const SettingsBackupApplyResult result =
        applyBackupDocument(migration, true, SettingsRestoreWatchdog{}, SettingsBackupScope::ProfilesOnly);
    if (!result.success) {
        // The profile transaction may have staged the v2 document in RAM
        // before its durable authority commit. Keep the running executor on
        // the legacy command source until recovery proves that commit.
        settings_ = std::move(legacySettings);
        Serial.println("[Settings] Auto-Push profile schema migration did not commit; retaining legacy commands");
        return false;
    }
    Serial.printf("[Settings] Migrated Auto-Push detector ownership to %d profile(s)\n",
                  result.profilesRestored);
    return true;
}

WifiClientKeyPresence readWifiClientKeyPresence(const char* settingsNamespace) {
    WifiClientKeyPresence presence;
    if (!settingsNamespace || settingsNamespace[0] == '\0') {
        return presence;
    }

    SettingsNvsReader prefs(settingsNamespace);
    if (!prefs.good()) return presence;
    presence.enabledKeyPresent = prefs.isKey(kNvsWifiClientEnabled);
    const bool slotSsidPresent = prefs.isKey(kNvsWifiStaSlotSsid[0]);
    const bool legacySsidPresent = prefs.isKey(kNvsWifiClientSsid);
    presence.ssidKeyPresent = slotSsidPresent || legacySsidPresent;
    presence.available = prefs.good();
    return presence;
}
