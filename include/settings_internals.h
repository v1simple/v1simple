#pragma once

#include "settings.h"
#include "settings_namespace_ids.h"
#include "../src/settings_keys.h"
#include "settings_sanitize.h"
#include "storage_manager.h"
#include "v1_profiles.h"
#include <ArduinoJson.h>
#include <algorithm>

extern const char* SETTINGS_BACKUP_PATH;
extern const char* SETTINGS_BACKUP_TMP_PATH;
extern const char* SETTINGS_BACKUP_PREV_PATH;
inline constexpr int SD_BACKUP_VERSION = 24;
inline constexpr int SD_EXACT_BACKUP_MIN_VERSION = 21;

// Unversioned backups predate the version field. Zero denotes a rejected claim.
inline int checkedBackupVersion(const JsonDocument& doc) {
    const JsonVariantConst current = doc["_version"];
    const JsonVariantConst legacy = doc["version"];
    const auto valid = [](JsonVariantConst field) {
        return field.isUnbound() ||
               (field.is<int>() && field.as<int>() >= 1 && field.as<int>() <= SD_BACKUP_VERSION);
    };
    if (!valid(current) || !valid(legacy)) return 0;
    if (current.isUnbound()) return legacy.isUnbound() ? 1 : legacy.as<int>();
    const int version = current.as<int>();
    return legacy.isUnbound() || legacy.as<int>() == version ? version : 0;
}

extern const size_t SETTINGS_BACKUP_MAX_BYTES;
extern const char* WIFI_CLIENT_NS;
extern const char* WIFI_CLIENT_SD_SECRET_PATH;
extern const char* WIFI_CLIENT_SD_SECRET_TYPE;
extern const int WIFI_CLIENT_SD_SECRET_VERSION;
extern const char* const SETTINGS_BACKUP_CANDIDATES[];
extern const size_t SETTINGS_BACKUP_CANDIDATES_COUNT;

extern const char XOR_KEY[];
// v12: the display returns to six physical segments. colorBar1..6 are again
// authoritative; v11 colorBarS1..8 values are collapsed without resetting the
// user's theme, and an eight-value shadow is still written for downgrade/API
// compatibility.
inline constexpr int SETTINGS_VERSION = 12;
extern const char* OBFUSCATION_HEX_PREFIX;

VoiceAlertMode clampVoiceAlertModeValue(int raw);
String sanitizeLastV1AddressValue(const String& raw);
bool prepareObdSavedName(const String& raw, String& output);

enum class BackupDocumentLoadStatus : uint8_t {
    Success,
    NotFound,
    Invalid,
    NewerSchema,
    MemoryUnavailable,
    IoError,
};

bool isSupportedBackupType(const JsonDocument& doc);
bool hasBackupSignature(const JsonDocument& doc);
bool parseBackupFile(fs::FS* fs, const char* path, JsonDocument& doc, bool verboseErrors = true,
                     BackupDocumentLoadStatus* outStatus = nullptr);
bool validateCurrentBackupDocumentShape(const JsonDocument& doc);
int backupDocumentVersion(const JsonDocument& doc);
int backupCriticalFieldScore(const JsonDocument& doc);
int backupCandidateScore(const JsonDocument& doc);
bool loadBestBackupDocument(fs::FS* fs, JsonDocument& outDoc, const char** outPath = nullptr,
                            bool verboseErrors = false, BackupDocumentLoadStatus* outStatus = nullptr,
                            bool protectNewerRotationFiles = false);
bool parseBoolVariant(const JsonVariantConst& value, bool& out);

// Read only: use the same NVS/SD/legacy precedence as credential transactions.
// An absent key with offline SD remains absent; an explicit empty key is present.
bool preserveLegacyWifiBackupSecrets(StorageManager& storage, const V1Settings& settings);
bool readRecoverableWifiPassword(StorageManager& storage, size_t index, const V1Settings& settings,
                                 String& encoded, bool& present);

struct SerializedSettingsBackupPayload {
    char* data = nullptr;
    size_t capacity = 0;
    size_t length = 0;
    bool inPsram = false;
    bool protectExistingBackupFromProvisionalNvs = false;
    uint32_t snapshotMs = 0;
    uint32_t backupRevision = 0;
    uint32_t requestToken = 0;
    // Immutable observation identity; these do not change durable revision or
    // retry semantics, and are never exposed as device identifiers.
    uint32_t observedSettingsRevision = 0;
    uint32_t observedCatalogRevision = 0;
    int profilesBackedUp = 0;
};

bool buildSerializedSdBackupPayload(SerializedSettingsBackupPayload& payload, const V1Settings& settings,
                                    const V1ProfileManager& profileManager, uint32_t snapshotMs);
void releaseSerializedSettingsBackupPayload(SerializedSettingsBackupPayload& payload);
bool writeBackupAtomically(fs::FS* fs, const SerializedSettingsBackupPayload& payload);

// Signals the deferred-backup writer task to drain its queue and exit, and
// blocks (up to timeoutMs) for the task to terminate. Subsequent calls to
// SettingsManager backup APIs become no-ops because the writer task will not
// be respawned after shutdown is requested. Intended for graceful portable
// power-off; tests reset the shutdown flag via resetDeferredSettingsBackupStateForTest().
void shutdownDeferredSettingsBackupWriter(uint32_t timeoutMs);

// Reopens writer admission when the hardware shutdown tail aborts. Existing
// queue/task and pending-retry state are preserved for normal lazy recovery.
void resumeDeferredSettingsBackupWriterAfterAbortedShutdown();

#ifdef UNIT_TEST
void resetDeferredSettingsBackupStateForTest();
bool runDeferredSettingsBackupWriterOnceForTest(StorageManager& storage);
size_t deferredSettingsBackupQueueDepthForTest();
bool deferredSettingsBackupPendingForTest();
#endif

bool attemptNvsRecovery(const char* activeNs);
int namespaceHealthScore(const char* ns);
bool isKnownSettingsNamespace(const String& ns);

struct SettingsNamespaceCleanupPlan {
    bool shouldCleanup = false;
    const char* inactiveNamespace = nullptr;
    bool clearLegacyNamespace = false;
};

inline SettingsNamespaceCleanupPlan buildSettingsNamespaceCleanupPlan(uint32_t usedPct, const String& activeNs,
                                                                      bool hasSdBackup) {
    SettingsNamespaceCleanupPlan plan;
    if (usedPct <= 80) {
        return plan;
    }

    if (activeNs == SETTINGS_NS_A) {
        plan.shouldCleanup = true;
        plan.inactiveNamespace = SETTINGS_NS_B;
        plan.clearLegacyNamespace = hasSdBackup;
        return plan;
    }
    if (activeNs == SETTINGS_NS_B) {
        plan.shouldCleanup = true;
        plan.inactiveNamespace = SETTINGS_NS_A;
        plan.clearLegacyNamespace = hasSdBackup;
        return plan;
    }

    // If the active namespace is legacy or unknown, avoid destructive cleanup.
    return plan;
}

String xorObfuscate(const String& input);
char hexDigit(uint8_t nibble);
int hexNibble(char c);
bool hexToBytes(const String& input, String& out);
String encodeObfuscatedForStorage(const String& plainText);
bool encodeObfuscatedForStorage(const String& plainText, String& encoded);
String decodeObfuscatedFromStorage(const String& stored);

// CRC32 (IEEE 802.3 polynomial 0xEDB88320).
// Standard check value: computeCrc32("123456789", 9) == 0xCBF43926.
uint32_t computeCrc32(const uint8_t* data, size_t length);

bool saveWifiClientSecretToSD(StorageManager& storage, size_t slotIndex, const String& ssid,
                              const String& encodedPassword);
String loadWifiClientSecretFromSD(StorageManager& storage, const String& expectedSsid,
                                  size_t expectedSlotIndex = kWifiStaSlotCount);
bool removeWifiClientSecretFromSD(StorageManager& storage, size_t slotIndex, const String& ssid);
bool clearWifiClientSecretFromSD(StorageManager& storage);
bool storeWifiClientPasswordObfToNvs(const String& encodedPassword, size_t slotIndex = 0);
