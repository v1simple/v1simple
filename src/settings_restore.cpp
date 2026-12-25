#include "settings_internals.h"
#include "settings_nvs_reader.h"
#include <nvs.h>
#include "backup_payload_builder.h"
#include "psram_json_document.h"
#include "settings_backup_doc.h"
#include "v1_settings_json.h"

namespace {

enum class ProfileRecoveryStatus : uint8_t { Restored, NotFound, Invalid, Unavailable };

ProfileRecoveryStatus restoreProfileEntryFromBackup(const JsonDocument& backup, const String& canonicalName,
                                                     V1ProfileManager& profiles) {
    if (!backup["profiles"].is<JsonArrayConst>()) {
        return ProfileRecoveryStatus::NotFound;
    }
    for (JsonObjectConst entry : backup["profiles"].as<JsonArrayConst>()) {
        if (!entry["name"].is<const char*>()) {
            return ProfileRecoveryStatus::Invalid;
        }
        String entryName;
        const ExactV1JsonStringStatus nameStatus =
            exactV1JsonStringChecked(entry["name"], entryName, MAX_PROFILE_NAME_LEN);
        if (nameStatus == ExactV1JsonStringStatus::Unavailable) return ProfileRecoveryStatus::Unavailable;
        if (nameStatus != ExactV1JsonStringStatus::Valid) return ProfileRecoveryStatus::Invalid;
        if (entryName != canonicalName) {
            continue;
        }
        V1Profile profile;
        profile.name = std::move(entryName);
        if (!V1SettingsJson::parseRawBytes(entry["bytes"], profile.settings.bytes)) {
            Serial.printf("[Settings] Backup profile corrupt name='%s'\n", canonicalName.c_str());
            return ProfileRecoveryStatus::Invalid;
        }
        const bool hasSchema = !entry["schemaVersion"].isUnbound();
        const bool hasDetector = !entry["detector"].isUnbound();
        if (!entry["description"].isUnbound()) {
            const ExactV1JsonStringStatus descriptionStatus = exactV1JsonStringChecked(
                entry["description"], profile.description, V1_PROFILE_DESCRIPTION_MAX_BYTES);
            if (descriptionStatus == ExactV1JsonStringStatus::Unavailable) {
                return ProfileRecoveryStatus::Unavailable;
            }
            if (descriptionStatus != ExactV1JsonStringStatus::Valid) return ProfileRecoveryStatus::Invalid;
        } else if (hasSchema) {
            return ProfileRecoveryStatus::Invalid;
        }
        if (hasSchema != hasDetector ||
            (hasSchema && (!entry["schemaVersion"].is<int>() ||
                           !isVersionedV1ProfileSchema(entry["schemaVersion"].as<int>()) ||
                           !entry["detector"].is<JsonObjectConst>() ||
                           !(entry["schemaVersion"].as<int>() >= V1_PROFILE_V3_SCHEMA_VERSION
                                 ? parseV1DetectorConfiguration(entry["detector"].as<JsonObjectConst>(), profile.detector)
                                 : parseV1DetectorConfigurationV2(entry["detector"].as<JsonObjectConst>(), profile.detector))))) {
            Serial.printf("[Settings] Backup profile schema invalid name='%s'\n", canonicalName.c_str());
            return ProfileRecoveryStatus::Invalid;
        }
        if (!parseV1ProfileInTheBox(entry, hasSchema ? entry["schemaVersion"].as<int>() : 1,
                                   profile.inTheBox)) return ProfileRecoveryStatus::Invalid;
        if (hasSchema) {
            if (entry["schemaVersion"].as<int>() == V1_PROFILE_PREVIOUS_SCHEMA_VERSION) {
                migrateV1DetectorConfigurationV2InPlace(profile.detector);
            }
            profile.schemaVersion = V1_PROFILE_SCHEMA_VERSION;
        } else {
            profile.schemaVersion = 1;
            bool displayOn = true;
            if (!entry["displayOn"].isUnbound()) {
                if (!parseBoolVariant(entry["displayOn"], displayOn)) return ProfileRecoveryStatus::Invalid;
                profile.displayOn = displayOn;
            }
            const auto readVolume = [&](const char* key, uint8_t& target) {
                if (entry[key].isUnbound()) return true;
                if (!entry[key].is<int>()) return false;
                const int value = entry[key].as<int>();
                if (!((value >= 0 && value <= 9) || value == 0xFF)) return false;
                target = static_cast<uint8_t>(value);
                return true;
            };
            if (!readVolume("mainVolume", profile.mainVolume) ||
                !readVolume("mutedVolume", profile.mutedVolume) ||
                ((profile.mainVolume == 0xFF) != (profile.mutedVolume == 0xFF))) {
                return ProfileRecoveryStatus::Invalid;
            }
        }
        const ProfileSaveResult saved = profiles.saveProfile(profile);
        if (saved.success) {
            Serial.printf("[Settings] Recovered configured profile name='%s' from validated SD backup\n",
                          canonicalName.c_str());
            return ProfileRecoveryStatus::Restored;
        }
        Serial.printf("[Settings] Failed to persist recovered profile name='%s' status=%d\n", canonicalName.c_str(),
                      static_cast<int>(saved.status));
        return ProfileRecoveryStatus::Unavailable;
    }
    return ProfileRecoveryStatus::NotFound;
}

} // namespace

bool shouldSkipProfileReferenceValidation(size_t availableProfileCount, bool hasConfiguredSlotReferences) {
    return availableProfileCount == 0 && hasConfiguredSlotReferences;
}

void SettingsManager::recoverCriticalSettingsAfterFullRestoreFailure(fs::FS* fs, bool hasSdBackup,
                                                                     const JsonDocument& backupDoc) {
    if (!storage_->isReady() || !storage_->isSDCard()) return;

    if (hasSdBackup && !backupDocumentCanApply(backupDoc, settings_, *profiles_)) {
        Serial.println("[Settings] Rejecting partial recovery from transactionally invalid backup");
        return;
    }

    if (hasSdBackup) {
        Serial.println("[Settings] Attempting partial recovery from SD backup");
        if (!applyBackupCriticalFieldsAtomically(
                backupDoc, settings_, *storage_,
                [](void* ctx) { return static_cast<SettingsManager*>(ctx)->save(); }, this)) {
            Serial.println("[Settings] Partial recovery failed; leaving settings and credentials unchanged");
            return;
        }
        Serial.println("[Settings] Partial recovery from SD backup applied");
    }

    if (settings_.wifiClientSSID.length() == 0) {
        const WifiClientSecretPresence secret = readWifiClientSecretPresence(fs);
        if (secret.valid() && secret.ssid.length() > 0) {
            PsramJson::Document secretDoc;
            secretDoc["wifiClientSSID"] = secret.ssid;
            if (secretDoc.overflowed()) {
                Serial.println("[Settings] WiFi secret staging unavailable; preserving current state");
                return;
            }
            bool recoveredFromSecret = false;
            if (!applyBackupWifiClientHealingAtomically(
                    secretDoc, settings_, *storage_, recoveredFromSecret,
                    [](void* ctx) { return static_cast<SettingsManager*>(ctx)->save(); }, this) ||
                !recoveredFromSecret) {
                Serial.println("[Settings] WiFi secret healing failed; preserving current state");
                return;
            }
            Serial.println("[Settings] HEAL: recovered WiFi SSID from wifi_secret");
        }
    }
}

bool SettingsManager::healWifiClientSettings(fs::FS* fs, bool hasSdBackup, const JsonDocument& backupDoc) {
    const WifiClientKeyPresence keyPresence = readWifiClientKeyPresence(getActiveNamespace().c_str());
    if (!keyPresence.available) return false;
    const bool legacySsidKeyRequired = settings_.wifiClientEnabled || settings_.hasConfiguredWifiStaSlot();
    const bool keysMissing = !keyPresence.enabledKeyPresent || (legacySsidKeyRequired && !keyPresence.ssidKeyPresent);
    const bool missingCurrentSsid = settings_.wifiClientSSID.length() == 0;

    // A successful Forget may precede its SD backup. Healthy, explicitly
    // disabled NVS is authoritative even while the card still has old slots.
    if (keyPresence.enabledKeyPresent && !settings_.wifiClientEnabled) return true;

    if (keysMissing && !missingCurrentSsid) {
        Serial.println("[Settings] HEAL: repairing missing WiFi client keys from in-memory SSID");
        return setWifiClientEnabled(true).success;
    }
    if (!missingCurrentSsid) return true;

    if (hasSdBackup) {
        bool recoveredFromBackup = false;
        if (!applyBackupWifiClientHealingAtomically(
                backupDoc, settings_, *storage_, recoveredFromBackup,
                [](void* ctx) { return static_cast<SettingsManager*>(ctx)->save(); }, this)) {
            Serial.println("[Settings] WiFi backup healing failed; preserving current state");
            return false;
        }
        if (recoveredFromBackup) {
            Serial.println("[Settings] HEAL: recovered WiFi client config from settings backup");
            return true;
        }
    }

    const WifiClientSecretPresence secret = readWifiClientSecretPresence(fs);
    if (secret.status == WifiClientSecretReadStatus::Unavailable) {
        Serial.println("[Settings] WiFi secret unavailable; preserving current WiFi state");
        return false;
    }
    const bool secretHasSsid = secret.valid() && secret.ssid.length() > 0;
    if (secretHasSsid) {
        PsramJson::Document secretDoc;
        secretDoc["wifiClientSSID"] = secret.ssid;
        if (secretDoc.overflowed()) {
            Serial.println("[Settings] WiFi secret staging unavailable; preserving current state");
            return false;
        }
        bool recoveredFromSecret = false;
        if (!applyBackupWifiClientHealingAtomically(
                secretDoc, settings_, *storage_, recoveredFromSecret,
                [](void* ctx) { return static_cast<SettingsManager*>(ctx)->save(); }, this) ||
            !recoveredFromSecret) {
            Serial.println("[Settings] WiFi secret healing failed; preserving current state");
            return false;
        }
        Serial.printf("[Settings] HEAL: recovered WiFi client config from wifi_secret (keysMissing=%s)\n",
                      keysMissing ? "yes" : "no");
    } else if (settings_.wifiClientEnabled) {
        Serial.println("[Settings] HEAL: wifiClientEnabled=true but no SSID anywhere — disabling");
        return setWifiClientEnabled(false).success;
    } else if (keysMissing) {
        Serial.println("[Settings] WARN: WiFi client keys missing and no SSID recovery source found");
    }
    return true;
}

void SettingsManager::synchronizeSdBackup(bool hasSdBackup, const char* backupPath,
                                          const JsonDocument& backupDoc) {
    if (!hasSdBackup) {
        Serial.println("[Settings] No valid SD backup found; creating backup from current settings_");
        if (!backupToSD()) requestDeferredBackupFromCurrentState();
        return;
    }
    const int version = backupDocumentVersion(backupDoc);
    bool matches = false;
    if (version == SD_BACKUP_VERSION) {
        PsramJson::Document current;
        const auto built = BackupPayloadBuilder::buildBackupDocument(
            current, settings_, *profiles_, BackupPayloadBuilder::BackupTransport::SdBackup, millis());
        if (!built.safeToCommit || current.overflowed()) {
            requestDeferredBackupFromCurrentState();
            return;
        }
        // Compare every field emitted for SD, including the AP credential and
        // full profile/slot documents. The timestamp aliases and their checksum
        // identify the write itself. Legacy input-only keys do not belong to
        // the current schema and follow the existing upgrade path.
        matches = true;
        for (JsonPairConst field : current.as<JsonObjectConst>()) {
            const char* key = field.key().c_str();
            if (!std::strcmp(key, "_timestamp") || !std::strcmp(key, "timestamp") || !std::strcmp(key, "_crc32")) continue;
            if (backupDoc[key] != field.value()) {
                matches = false;
                break;
            }
        }
    }
    if (!matches) {
        Serial.printf("[Settings] Refreshing SD backup (path=%s version=%d)\n",
                      backupPath ? backupPath : "(unknown)", version);
        // A schema upgrade may remove legacy station-password fields. Preserve
        // their SD authority before retiring the old backup.
        bool legacyStationPasswords = !backupDoc["wifiClientPasswordObf"].isUnbound();
        for (JsonObjectConst slot : backupDoc["wifiStaSlots"].as<JsonArrayConst>()) {
            legacyStationPasswords |= !slot["passwordObf"].isUnbound();
        }
        if (legacyStationPasswords && !preserveLegacyWifiBackupSecrets(*storage_, settings_)) {
            profileReferenceRecoveryPending_ = true;
            return;
        }
        if (!backupToSD()) requestDeferredBackupFromCurrentState();
    }
}

bool SettingsManager::checkAndRestoreFromSD() {
    if (!ensureSettingsLoaded()) {
        maintenanceApSourceConfirmed_ = false;
        profileReferenceRecoveryPending_ = true;
        return false;
    }
    maintenanceApSourceConfirmed_ = false;
    profileReferenceRecoveryPending_ = false;
    if (!resolveWifiCredentialTransaction() || !resolveRestoreTransaction()) {
        profileReferenceRecoveryPending_ = true;
        Serial.println("[Settings] Storage transaction recovery remains pending");
        return false;
    }
    if (storage_->isReady() && (!profiles_ || !profiles_->isReady())) {
        profileReferenceRecoveryPending_ = true;
        return false;
    }
    if (!resolveProfileDeleteTransaction()) {
        profileReferenceRecoveryPending_ = true;
        Serial.println("[Settings] Storage transaction recovery remains pending");
        return false;
    }
    bool discoveryUnavailable = false;
    bool localApBaselineKnown = false;
    bool needsRestore = checkNeedsRestore(discoveryUnavailable, localApBaselineKnown);
    if (discoveryUnavailable) {
        profileReferenceRecoveryPending_ = true;
        return false;
    }
    // Healthy flash owns the AP settings even if an unrelated profile or station
    // backup later needs repair. A requested restore must resolve its source first.
    if (!needsRestore) maintenanceApSourceConfirmed_ = true;
    fs::FS* fs = nullptr;
    bool hasSdBackup = false;
    PsramJson::Document bestBackupDoc;
    PsramJson::Document primaryBackupDoc;
    PsramJson::Document previousBackupDoc;
    bool hasPrimaryBackup = false;
    bool hasPreviousBackup = false;
    BackupDocumentLoadStatus bestBackupStatus = BackupDocumentLoadStatus::NotFound;
    BackupDocumentLoadStatus primaryBackupStatus = BackupDocumentLoadStatus::NotFound;
    BackupDocumentLoadStatus previousBackupStatus = BackupDocumentLoadStatus::NotFound;
    const char* bestBackupPath = nullptr;
    if (storage_->isReady() && storage_->isSDCard()) {
        fs = storage_->getFilesystem();
        StorageManager::SDLockTimed lock(storage_->getSDMutex(), 500);
        if (lock) {
            hasSdBackup = loadBestBackupDocument(fs, bestBackupDoc, &bestBackupPath, false, &bestBackupStatus);
            hasPrimaryBackup =
                parseBackupFile(fs, SETTINGS_BACKUP_PATH, primaryBackupDoc, false, &primaryBackupStatus);
            hasPreviousBackup =
                parseBackupFile(fs, SETTINGS_BACKUP_PREV_PATH, previousBackupDoc, false, &previousBackupStatus);
        } else {
            profileReferenceRecoveryPending_ = true;
            Serial.println("[Settings] SD busy while reading recovery backups; preserving profile references");
            if (!needsRestore) return false;
        }
    }

    if (bestBackupStatus == BackupDocumentLoadStatus::MemoryUnavailable ||
        bestBackupStatus == BackupDocumentLoadStatus::IoError ||
        primaryBackupStatus == BackupDocumentLoadStatus::MemoryUnavailable ||
        primaryBackupStatus == BackupDocumentLoadStatus::IoError ||
        previousBackupStatus == BackupDocumentLoadStatus::MemoryUnavailable ||
        previousBackupStatus == BackupDocumentLoadStatus::IoError) {
        profileReferenceRecoveryPending_ = true;
        Serial.println("[Settings] Backup recovery source unavailable; preserving NVS and SD state");
        return false;
    }

    if (needsRestore && apFlashSnapshot_ == ApFlashSnapshot::ConfirmedLocal && localApBaselineKnown &&
        !hasSdBackup && !profileReferenceRecoveryPending_ && storage_->isReady() && storage_->isSDCard()) {
        // This unit was set up without a card. The first card has nothing to
        // restore, so its settings stand and normal backups can start.
        Serial.println("[Settings] Card has no backup to restore; keeping this unit's settings");
        clearRestorePending();
        if (!persistSettingsAtomically()) {
            markRestorePending("card adoption was not saved");
        } else {
            noteNvsCommitWithoutBackupIntent();
            needsRestore = false;
            maintenanceApSourceConfirmed_ = true;
        }
    }

    if (needsRestore) {
        Serial.println("[Settings] Checking for SD backup restore...");
        if (restoreFromSD()) {
            maintenanceApSourceConfirmed_ = true;
            profileReferenceRecoveryPending_ = false;
            Serial.println("[Settings] Restored settings_ from SD backup!");
            // Immediately re-emit backup in current schema after a successful restore.
            backupToSD();
            cleanupNamespacesIfNeeded(true);
            return true;
        }
        Serial.println("[Settings] Restore requested but no valid SD backup was applied");
        profileReferenceRecoveryPending_ |= hasSdBackup;

        recoverCriticalSettingsAfterFullRestoreFailure(fs, hasSdBackup, bestBackupDoc);
        // A new or previously confirmed local setup can run without an SD backup.
        // An unreadable, invalid, or uncommitted backup can still own the password.
        if (localApBaselineKnown && storage_->isReady() && !profileReferenceRecoveryPending_ &&
            bestBackupStatus == BackupDocumentLoadStatus::NotFound) {
            maintenanceApSourceConfirmed_ = true;
        }
    } else if (hasSdBackup) {
        // Keep user/NVS state authoritative unless corruption is detected.
        // Slot/profile healing is handled separately by validateProfileReferences().
        Serial.println("[Settings] NVS healthy; skipping automatic SD settings_ restore");
    }

    bool configuredProfilesResolved = true;
    if (!needsRestore && storage_->isReady() && storage_->isSDCard()) {
        AutoPushSlot* slots[] = {&settings_.slot0_default, &settings_.slot1_highway, &settings_.slot2_comfort};
        for (AutoPushSlot* slot : slots) {
            if (!slot || slot->profileName.length() == 0) continue;
            String canonical;
            if (canonicalizeProfileName(slot->profileName, canonical) != ProfileNameStatus::Valid) {
                configuredProfilesResolved = false;
                continue;
            }
            slot->profileName = std::move(canonical);
            V1Profile existing;
            const ProfileOperationResult loaded = profiles_->loadProfileResult(slot->profileName, existing, 0);
            if (loaded.status == ProfileStorageStatus::Success) continue;
            if (loaded.status != ProfileStorageStatus::NotFound) {
                profileReferenceRecoveryPending_ = true;
                configuredProfilesResolved = false;
                continue;
            }
            ProfileRecoveryStatus recovery = ProfileRecoveryStatus::NotFound;
            if (hasPrimaryBackup) {
                recovery = restoreProfileEntryFromBackup(primaryBackupDoc, slot->profileName, *profiles_);
            }
            if ((recovery == ProfileRecoveryStatus::NotFound || recovery == ProfileRecoveryStatus::Invalid) &&
                hasPreviousBackup) {
                recovery = restoreProfileEntryFromBackup(previousBackupDoc, slot->profileName, *profiles_);
            }
            const bool restored = recovery == ProfileRecoveryStatus::Restored;
            if (recovery == ProfileRecoveryStatus::Unavailable) profileReferenceRecoveryPending_ = true;
            if (!restored) configuredProfilesResolved = false;
        }
    }

    if (!needsRestore && storage_->isReady() && storage_->isSDCard()) {
        if (!healWifiClientSettings(fs, hasSdBackup, bestBackupDoc)) {
            profileReferenceRecoveryPending_ = true;
            Serial.println("[Settings] WiFi healing deferred; preserving recovery sources");
            return false;
        }
    }
    if (!needsRestore && configuredProfilesResolved && storage_->isReady() && storage_->isSDCard()) {
        if (primaryBackupStatus == BackupDocumentLoadStatus::NewerSchema ||
            previousBackupStatus == BackupDocumentLoadStatus::NewerSchema) {
            Serial.println("[Settings] Newer SD backup schema; preserving both recovery files");
        } else {
            synchronizeSdBackup(hasSdBackup, bestBackupPath, bestBackupDoc);
        }
    } else if (!needsRestore && !configuredProfilesResolved) {
        Serial.println("[Settings] Preserving SD backup until configured profile recovery can complete");
    }
    cleanupNamespacesIfNeeded(hasSdBackup);
    return false;
}

void SettingsManager::cleanupNamespacesIfNeeded(bool hasSdBackup) {
    nvs_stats_t stats;
    if (nvs_get_stats(NULL, &stats) != ESP_OK || stats.total_entries == 0) {
        return;
    }

    const uint32_t usedPct = (stats.used_entries * 100u) / stats.total_entries;
    const String activeNs = getActiveNamespace();
    if (activeNs.length() == 0) return;
    const SettingsNamespaceCleanupPlan plan = buildSettingsNamespaceCleanupPlan(usedPct, activeNs, hasSdBackup);

    if (!plan.shouldCleanup) {
        if (usedPct > 80) {
            Serial.printf("[Settings] NVS high usage (%lu%%); deferring cleanup (active=%s backup=%s)\n",
                          static_cast<unsigned long>(usedPct), activeNs.c_str(), hasSdBackup ? "yes" : "no");
        }
        return;
    }

    auto clearNamespaceIfPresent = [](const char* ns, const char* label) {
        if (!ns || ns[0] == '\0' || namespaceHealthScore(ns) <= 0) {
            return;
        }
        Preferences prefs;
        if (prefs.begin(ns, false)) {
            prefs.clear();
            prefs.end();
            Serial.printf("[Settings] Cleared %s namespace %s\n", label, ns);
        }
    };

    Serial.printf("[Settings] NVS high usage (%lu%%); cleaning stale namespaces after active resolution (active=%s)\n",
                  static_cast<unsigned long>(usedPct), activeNs.c_str());
    clearNamespaceIfPresent(plan.inactiveNamespace, "inactive");
    if (plan.clearLegacyNamespace) {
        clearNamespaceIfPresent(SETTINGS_NS_LEGACY, "legacy");
    }
}

bool SettingsManager::checkNeedsRestore(bool& unavailable, bool& localApBaselineKnown) {
    unavailable = false;
    bool namespacePresent = false;
    const String activeNs = getActiveNamespace(nullptr, &namespacePresent, &localApBaselineKnown);
    if (activeNs.length() == 0) {
        unavailable = true;
        return false;
    }
    if (!namespacePresent) {
        markRestorePending("NVS empty before SD restore");
        return true;
    }
    SettingsNvsReader checkPrefs(activeNs.c_str());
    if (!checkPrefs.good()) {
        unavailable = true;
        return false;
    }

    int nvsMarker = checkPrefs.getInt(kNvsValid, 0);
    int settingsVer = checkPrefs.getInt(kNvsSettingsVer, 0);
    const bool persistedRestorePending = checkPrefs.getBool(kNvsRestorePending, false);
    bool missingCriticalKey = false;
    static constexpr const char* kCriticalKeys[] = {kNvsProxyBle, kNvsProxyName, kNvsBrightness, kNvsAutoPush};
    for (const char* key : kCriticalKeys) {
        if (!checkPrefs.isKey(key)) {
            missingCriticalKey = true;
            Serial.printf("[Settings] Missing critical key '%s' in active namespace\n", key);
        }
    }
    if (!checkPrefs.good()) {
        unavailable = true;
        return false;
    }

    if (persistedRestorePending || restorePending_) {
        // A provisional generation written while the backup was missing can be
        // complete and have valid-looking factory values. Only a previously
        // confirmed local AP can continue on subsequent cardless boots.
        localApBaselineKnown = apFlashSnapshot_ == ApFlashSnapshot::ConfirmedLocal && nvsMarker != 0 && !missingCriticalKey;
        markRestorePending("restore-pending marker set");
        return true;
    }

    if (nvsMarker == 0 && settingsVer == 0) {
        Serial.println("[Settings] NVS appears empty (no version markers)");
        markRestorePending("NVS empty before SD restore");
        return true;
    }

    // A missing validity marker plus a legacy version is sufficient evidence;
    // display values may legitimately equal or differ from their defaults.
    if (nvsMarker == 0 && settingsVer <= 1) {
        Serial.println("[Settings] Legacy NVS has no validity marker");
        markRestorePending("legacy/default NVS before SD restore");
        return true;
    }

    // Any missing critical key means this namespace is not trustworthy,
    // regardless of marker/version combinations.
    if (missingCriticalKey) {
        Serial.println("[Settings] NVS appears partial/corrupt (critical keys missing)");
        markRestorePending("critical NVS keys missing");
        return true;
    }

    // A current payload without its completion marker cannot be used.
    if (nvsMarker == 0 && settingsVer >= SETTINGS_VERSION) {
        Serial.println("[Settings] NVS appears incomplete (settingsVer present but nvsValid missing)");
        markRestorePending("incomplete NVS write detected");
        return true;
    }

    return false;
}

bool SettingsManager::restoreFromSD() {
    if (!ensureSettingsLoaded()) return false;
    if (!storage_->isReady() || !storage_->isSDCard()) {
        return false;
    }

    StorageManager::SDLockBlocking sdLock(storage_->getSDMutex());
    if (!sdLock) {
        Serial.println("[Settings] Failed to acquire SD mutex for restore");
        return false;
    }

    fs::FS* fs = storage_->getFilesystem();
    if (!fs)
        return false;

    const char* backupPath = nullptr;
    PsramJson::Document doc;
    if (!loadBestBackupDocument(fs, doc, &backupPath, true)) {
        backupPath = nullptr;
    }

    if (!backupPath) {
        Serial.println("[Settings] No valid SD backup found");
        return false;
    }

    Serial.printf("[Settings] Using backup file: %s\n", backupPath);

    int backupVersion = doc["_version"] | doc["version"] | 1;
    Serial.printf("[Settings] Restoring from SD backup (version %d)\n", backupVersion);
    bool backupAutoPush = false;
    const bool hasAutoPush = parseBoolVariant(doc["autoPushEnabled"], backupAutoPush);
    const bool backupSlot0Configured =
        doc["slot0ProfileName"].is<const char*>() && doc["slot0ProfileName"].as<const char*>()[0] != '\0';
    const int backupSlot0Mode = doc["slot0Mode"].is<int>() ? doc["slot0Mode"].as<int>() : -1;
    Serial.printf("[Settings] Backup fields: autoPush=%s slot0ProfileConfigured=%s slot0Mode=%d\n",
                  hasAutoPush ? (backupAutoPush ? "true" : "false") : "missing", backupSlot0Configured ? "yes" : "no",
                  backupSlot0Mode);

    // The validated document is now memory-resident. Release the SD transaction
    // before profile restore, whose storage boundary acquires the same mutex.
    sdLock.release();
    const SettingsBackupApplyResult applyResult = applyBackupDocument(doc, false);
    if (!applyResult.success) {
        return false;
    }
    Serial.printf("[Settings] Restored modes from backup: slot0Mode=%d (in json: %s), slot1Mode=%d (in json: %s), "
                  "slot2Mode=%d (in json: %s)\n",
                  settings_.slot0_default.mode, doc["slot0Mode"].is<int>() ? "yes" : "NO", settings_.slot1_highway.mode,
                  doc["slot1Mode"].is<int>() ? "yes" : "NO", settings_.slot2_comfort.mode,
                  doc["slot2Mode"].is<int>() ? "yes" : "NO");
    Serial.printf("[Settings] ✅ Full restore from SD backup complete (%d profiles)\n", applyResult.profilesRestored);
    return true;
}

void SettingsManager::validateProfileReferences(V1ProfileManager& profileMgr) {
    if (profileReferenceRecoveryPending_) {
        Serial.println("[Settings] Profile recovery incomplete; preserving slot profile references");
        return;
    }
    if (!ensureSettingsLoaded()) return;
    if (!profileMgr.isReady()) {
        Serial.println("[Settings] Profile manager not ready; skipping profile reference validation");
        return;
    }

    const bool hasConfiguredSlotReferences = settings_.slot0_default.profileName.length() > 0 ||
                                             settings_.slot1_highway.profileName.length() > 0 ||
                                             settings_.slot2_comfort.profileName.length() > 0;
    const ProfileListResult catalog = profileMgr.listProfilesResult(0);
    if (!catalog.success()) {
        Serial.printf("[Settings] Profile catalog unavailable status=%d; preserving slot profile references\n",
                      static_cast<int>(catalog.status));
        return;
    }
    if (shouldSkipProfileReferenceValidation(catalog.profiles.size(), hasConfiguredSlotReferences)) {
        Serial.println("[Settings] Profile catalog genuinely empty; preserving configured references for recovery");
        return;
    }

    bool needsSave = false;

    auto validateSlot = [&](AutoPushSlot& slot, const char* slotName) {
        if (slot.profileName.length() > 0) {
            V1Profile testProfile;
            const ProfileOperationResult loaded = profileMgr.loadProfileResult(slot.profileName, testProfile, 0);
            if (loaded.status == ProfileStorageStatus::NotFound) {
                Serial.printf("[Settings] WARN: Profile reference for %s does not exist - clearing reference\n",
                              slotName);
                slot.profileName = "";
                needsSave = true;
            } else if (!loaded.success()) {
                Serial.printf("[Settings] Profile reference for %s could not be validated status=%d; preserving\n",
                              slotName, static_cast<int>(loaded.status));
            } else {
                Serial.printf("[Settings] Profile reference for %s validated OK\n", slotName);
            }
        }
    };

    validateSlot(settings_.slot0_default, "Slot 0 (Default)");
    validateSlot(settings_.slot1_highway, "Slot 1 (Highway)");
    validateSlot(settings_.slot2_comfort, "Slot 2 (Comfort)");

    if (needsSave) {
        if (persistSettingsAtomically()) {
            noteNvsCommitWithoutBackupIntent();
            Serial.println("[Settings] Cleared invalid profile references and saved");
        } else {
            Serial.println("[Settings] ERROR: Failed to persist cleared profile references");
        }
    }

}
