// Load and save operations run on the main thread.

#pragma once
#ifndef SETTINGS_H
#define SETTINGS_H

#include <ArduinoJson.h>
#include <FS.h>
#include <Preferences.h>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "settings_types.h"
#include "settings_recovery_status.h"

class StorageManager;
class V1ProfileManager;
class V1DeviceStore;
struct ProfileOperationResult;
struct V1DeviceMutationResult;

class SettingsManager {
  public:
    SettingsManager(StorageManager& storage, V1ProfileManager& profiles);

    void begin();

    const V1Settings& get() const { return settings_; }
#ifdef UNIT_TEST
    // Test-only mutable access for fixture seeding.
    V1Settings& mutableSettings() { return settings_; }
    void utSetDisplayConfigurationRevision(uint32_t revision) { displayConfigurationRevision_ = revision; }
    void utInterruptWifiCredentialBeforeSettingsCommit(bool enabled) {
        wifiCredentialInterruptBeforeSettingsCommit_ = enabled;
    }
    void utInterruptRestoreAfterCredentials(bool enabled) {
        restoreInterruptAfterCredentials_ = enabled;
    }
    void utInterruptRestoreAfterProfiles(bool enabled) {
        restoreInterruptAfterProfiles_ = enabled;
    }
    void utInterruptAutoPushMigrationAfterProfiles(bool enabled) {
        autoPushMigrationInterruptAfterProfiles_ = enabled;
    }
    void utInterruptProfileDeleteAfterJournal(bool enabled) {
        profileDeleteInterruptAfterJournal_ = enabled;
    }
    void utInterruptProfileDeleteAfterProfile(bool enabled) {
        profileDeleteInterruptAfterProfile_ = enabled;
    }
    void utInterruptProfileDeleteAfterReferences(bool enabled) {
        profileDeleteInterruptAfterReferences_ = enabled;
    }
    void utLeaveRestoreJournalAfterCommit(bool enabled) {
        leaveRestoreJournalAfterCommit_ = enabled;
    }
    void utLeaveProfileDeleteJournalAfterCommit(bool enabled) {
        leaveProfileDeleteJournalAfterCommit_ = enabled;
    }
    void utFailRestoreApplyStagingAllocation(bool enabled) {
        restoreApplyStagingAllocationFailure_ = enabled;
    }
#endif
    uint32_t backupRevision() const { return backupRevisionCounter_; }
    uint32_t backupDueRevision() const { return backupDueRevision_; }
    // Normal-runtime display policy mutations, independent of NVS success.
    // Saturation means continuity can no longer be established from this value.
    uint32_t displayConfigurationRevision() const { return displayConfigurationRevision_; }
    // A delayed boot recovery can replace settings after runtime consumers
    // initialized. They must reapply cached configuration when this changes.
    uint32_t recoveryRevision() const { return recoveryRevision_; }
    // A maintenance listener may start only after boot has resolved the AP credential source.
    bool maintenanceApSettingsReady() const;
    bool recoveryPending() const {
        return nvsLoadPending_ || nvsRecoveryPending_ || profileReferenceRecoveryPending_;
    }

    uint8_t getApTimeoutMinutes() const { return settings_.apTimeoutMinutes; }
    SettingsPersistResult setActiveSlot(int slot,
                                        SettingsPersistMode persistMode = SettingsPersistMode::Immediate);
    SettingsPersistResult setStealthEnabled(bool enabled,
                                            SettingsPersistMode persistMode = SettingsPersistMode::Immediate);
    void setLastV1Address(const String& addr);
    // One-key NVS safety net used only when filesystem-backed V1DeviceStore is
    // unavailable. Writes are deferred through serviceDeferredPersist().
    String loadLastV1AddressFallback();
    void requestLastV1AddressFallbackPersist(const String& addr);
    bool clearLastV1AddressFallback(const String& addressFilter = "");
    // Couple the runtime NVS fallback with the filesystem-backed device row.
    // Once its intent marker is durable, interruption is reported as pending
    // and boot resumes the same idempotent delete before fallback bootstrap.
    V1DeviceMutationResult deleteV1DeviceTransactional(const String& address, V1DeviceStore& devices);
    bool resolvePendingV1DeviceDelete(V1DeviceStore& devices);

    const AutoPushSlot& getSlot(int slotNum) const;

    // 0xFF means "no change".
    uint8_t getSlotVolume(int slotNum) const;
    uint8_t getSlotMuteVolume(int slotNum) const;

    bool getSlotDarkMode(int slotNum) const;
    bool getSlotVolumeOverride(int slotNum) const;
    bool getSlotDarkModeOverride(int slotNum) const;
    bool getSlotMuteToZero(int slotNum) const;
    uint8_t getSlotAlertPersistSec(int slotNum) const;
    bool getSlotPriorityArrowOnly(int slotNum) const;

    // ALP display persistence — global (not per-slot) because ALP is a peer
    // source, independent of V1 auto-push profiles. Clamped 0..5 like V1.
    uint8_t getAlpAlertPersistSec() const { return settings_.alpAlertPersistSec; }

    SettingsPersistResult applyDeviceSettingsUpdate(
        const DeviceSettingsUpdate& update, SettingsPersistMode persistMode = SettingsPersistMode::Immediate);
    SettingsPersistResult applyDisplaySettingsUpdate(
        const DisplaySettingsUpdate& update, SettingsPersistMode persistMode = SettingsPersistMode::Immediate);
    SettingsPersistResult resetDisplaySettings(SettingsPersistMode persistMode = SettingsPersistMode::Immediate);
    SettingsPersistResult applyAudioSettingsUpdate(
        const AudioSettingsUpdate& update, SettingsPersistMode persistMode = SettingsPersistMode::Immediate);
    SettingsPersistResult applyObdSettingsUpdate(
        const ObdSettingsUpdate& update, SettingsPersistMode persistMode = SettingsPersistMode::Immediate);
    AutoPushPersistResult applyAutoPushSlotUpdatePersisted(const AutoPushSlotUpdate& update);
    SettingsPersistResult applyAutoPushStateUpdate(
        const AutoPushStateUpdate& update, SettingsPersistMode persistMode = SettingsPersistMode::Immediate);

    // Updating brightness here requires an explicit save().
    void updateBrightness(uint8_t brightness) {
        if (ensureSettingsLoaded()) settings_.brightness = brightness;
    }
    uint8_t localSliderBrightness() const { return pendingSliderBrightness_.value_or(settings_.brightness); }
    uint8_t localSliderVoiceVolume() const { return pendingSliderVoiceVolume_.value_or(settings_.voiceVolume); }
    // Missing fields are untouched. User edits survive pending startup recovery
    // in RAM and merge into authoritative settings before the next save.
    bool saveLocalSliderAdjustments(std::optional<uint8_t> brightness, std::optional<uint8_t> voiceVolume,
                                    bool deferPersistence);
    // Persist settings atomically to NVS, then synchronously back them up to SD.
    // Reserve this for explicit durability boundaries outside latency-sensitive
    // loop paths.
    bool save();

    // Delete a profile and its slot assignments as one recoverable operation.
    // A reset or write failure converges to either the old profile+assignments
    // or the deleted profile+cleared assignments, never a dangling reference.
    ProfileOperationResult deleteProfileAndReferences(const String& canonicalProfileName);
    // Persist settings atomically to NVS, then coalesce a deferred SD backup.
    // Returns false when the NVS persist failed (settings remain RAM-only).
    bool saveDeferredBackup();
    void requestDeferredPersist();
    void serviceDeferredPersist(uint32_t nowMs);
    bool deferredPersistPending() const;
    bool deferredPersistRetryScheduled() const;
    uint32_t deferredPersistNextAttemptAtMs() const;

    void load();

    String getWifiClientPassword();
    // Optional status distinguishes failed NVS reads from an empty password.
    // It does not describe SD backup availability.
    String getWifiStaSlotPassword(size_t index, bool* nvsReadFailed = nullptr);
    SettingsPersistResult setWifiClientEnabled(bool enabled);
    bool setWifiClientCredentials(const String& ssid, const String& password);
    bool setWifiStaSlotCredentials(size_t index, const String& ssid, const String& password, const String& label,
                                   uint8_t priority, bool preservePassword = false);
    bool markWifiStaSlotConnected(size_t index);
    bool clearWifiStaSlot(size_t index);
    bool clearWifiClientCredentials();
    SettingsPersistResult applyWifiStaPriorityUpdates(const std::vector<WifiStaPriorityUpdate>& updates);

    bool backupToSD();
    // Download snapshots share the same journal admission as SD snapshots.
    bool buildHttpBackupDocument(JsonDocument& doc, uint32_t snapshotMs);
    void requestDeferredBackupFromCurrentState();
    // Back up after the owner saves a profile. The catalog has no settings
    // field, so this also records the change when an SD restore is pending.
    void backupOwnerProfileChange();
    enum class BackupAssembly : uint8_t { Inline, Worker };
    void serviceDeferredBackup(uint32_t nowMs, BackupAssembly assembly = BackupAssembly::Inline);
    bool deferredBackupPending() const;
    bool deferredBackupRetryScheduled() const;
    uint32_t deferredBackupNextAttemptAtMs() const;
    SettingsRecoveryStatus recoveryStatus() const;
    SettingsBackupApplyResult applyBackupDocument(const JsonDocument& doc, bool deferBackupRewrite,
                                                  const SettingsRestoreWatchdog& watchdog = SettingsRestoreWatchdog{},
                                                  SettingsBackupScope scope = SettingsBackupScope::Full,
                                                  bool keepRestorePending = false);
    bool migrateAutoPushProfilesToV2(bool* currentReferencesValidated = nullptr);
    bool restoreFromSD();
    bool checkAndRestoreFromSD();
    // Before starting a new external mutation, converge every recoverable
    // storage transaction or fail closed while its rollback evidence remains.
    bool resolveStorageTransactionsForMutation();
    bool canOpenProfileStorage();

    struct NvsDiagnostic {
        bool available = false;
        String activeNamespace;
        int nvsValidMarker = 0;
        int settingsVersion = 0;
        uint8_t nvsBrightness = 0;
        bool nvsProxyBle = false;
        bool nvsAutoPush = false;
        bool healthy = false;
    };
    NvsDiagnostic getNvsDiagnostic() const;

    void validateProfileReferences(V1ProfileManager& profileMgr);

  private:
    StorageManager* storage_;
    V1ProfileManager* profiles_;
    V1Settings settings_;
    uint32_t displayConfigurationRevision_ = 0;
    uint32_t backupRevisionCounter_ = 1;
    uint32_t backupDueRevision_ = 0;
    uint32_t backupCompletedRevision_ = 0;
    SettingsSaveObservation lastInternalSave_ = SettingsSaveObservation::Unknown;
    bool deferredPersistPending_ = false;
    bool deferredPersistRetryScheduled_ = false;
    uint32_t deferredPersistNextAttemptAtMs_ = 0;
    std::optional<uint8_t> pendingSliderBrightness_;
    std::optional<uint8_t> pendingSliderVoiceVolume_;
    String pendingLastV1AddressFallback_;
    bool lastV1AddressFallbackPending_ = false;
    uint32_t lastV1AddressFallbackNextAttemptAtMs_ = 0;
    enum class ApFlashSnapshot { Unread, Checked, ConfirmedLocal };
    ApFlashSnapshot apFlashSnapshot_ = ApFlashSnapshot::Unread;
    bool maintenanceApSourceConfirmed_ = false;
    bool restorePending_ = false;
    // Defaults/previous RAM remain provisional when the newest NVS generation
    // could not be determined. No persistence may use them until load succeeds.
    bool nvsLoadPending_ = false;
    uint32_t nvsLoadRetryAtMs_ = 0;
    // Loading NVS after a boot failure must still complete SD/profile recovery
    // before an external mutation can replace its recovery sources.
    bool nvsRecoveryPending_ = false;
    bool nvsRecoveryInProgress_ = false;
    uint32_t recoveryRevision_ = 0;
    // Boot profile migration, reference cleanup and incomplete transaction
    // rollback wait for recovery. Recomputed by the next SD recovery attempt.
    bool profileReferenceRecoveryPending_ = false;
    bool restoreCredentialRecoveryPending_ = false;
    uint64_t restoreCommitWatermark_ = 0;
    uint64_t profileDeleteCommitWatermark_ = 0;
    uint32_t wifiCredentialCommitGeneration_ = 0;
#ifdef UNIT_TEST
    bool wifiCredentialInterruptBeforeSettingsCommit_ = false;
    bool restoreInterruptAfterCredentials_ = false;
    bool restoreInterruptAfterProfiles_ = false;
    bool autoPushMigrationInterruptAfterProfiles_ = false;
    bool profileDeleteInterruptAfterJournal_ = false;
    bool profileDeleteInterruptAfterProfile_ = false;
    bool profileDeleteInterruptAfterReferences_ = false;
    bool leaveRestoreJournalAfterCommit_ = false;
    bool leaveProfileDeleteJournalAfterCommit_ = false;
    bool restoreApplyStagingAllocationFailure_ = false;
#endif
    void recoverCriticalSettingsAfterFullRestoreFailure(fs::FS* fs, bool hasSdBackup,
                                                        const JsonDocument& backupDoc);
    bool healWifiClientSettings(fs::FS* fs, bool hasSdBackup, const JsonDocument& backupDoc);
    void synchronizeSdBackup(bool hasSdBackup, const char* backupPath, const JsonDocument& backupDoc);
    void noteNvsCommitWithoutBackupIntent();
    bool persistSettingsWithBackupIntent();
    static uint32_t readBackupRevisionCompleted();
    void clearDeferredPersistState();
    SettingsPersistResult finishSettingsMutation(V1Settings& before, bool changed,
                                                  SettingsPersistMode persistMode);
    void noteDisplayConfigurationMutation();
    bool ensureSettingsLoaded();
    void mergeLocalSliderAdjustments();
    void markRestorePending(const char* reason);
    void clearRestorePending();
    // Save a change the owner made on this unit. It outranks an SD backup that
    // is still waiting to be restored; a failed save leaves the backup in charge.
    bool saveOwnerChange(bool (SettingsManager::*persist)());
    enum class StorageMutationAdmission {
        Ready,
        SettingsUnavailable,
        WifiCredentialRecoveryPending,
        StorageRecoveryPending,
    };
    StorageMutationAdmission admitStorageMutation();
    bool resolveWifiCredentialTransaction();
    bool resolveRestoreTransaction(bool apply = true);
    bool resolveProfileDeleteTransaction(bool apply = true);
    bool prepareBackupSnapshot();
    bool persistSettingsAtomically();
    bool writeSettingsToNamespace(const char* ns, uint32_t generation, bool allowReuse);
    bool persistLastV1AddressFallbackNow(const String& addr);
    void serviceLastV1AddressFallbackPersist(uint32_t nowMs);
    String getActiveNamespace(uint32_t* activeGeneration = nullptr, bool* namespacePresent = nullptr,
                              bool* allSettingsAbsent = nullptr);
    String getStagingNamespace(const String& activeNamespace);
    bool checkNeedsRestore(bool& unavailable, bool& localApBaselineKnown); // Returns true if NVS appears to be default/empty
    void cleanupNamespacesIfNeeded(bool hasSdBackup);
};

#endif // SETTINGS_H
