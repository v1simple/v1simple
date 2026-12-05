#pragma once

#include "detector_operation_contract.h"

#include <Arduino.h>

#include <array>
#include <cstdint>

namespace V1SettingsOperationPolicy {

inline constexpr uint32_t kReturnToMaintenanceRetryMs = 2000u;

class ReturnToMaintenanceRetry {
  public:
    bool due(uint32_t nowMs) const {
        return !armed_ || static_cast<int32_t>(nowMs - retryAtMs_) >= 0;
    }

    void defer(uint32_t nowMs) {
        retryAtMs_ = nowMs + kReturnToMaintenanceRetryMs;
        armed_ = true;
    }

    void clear() {
        armed_ = false;
        retryAtMs_ = 0;
    }

  private:
    bool armed_ = false;
    uint32_t retryAtMs_ = 0;
};

} // namespace V1SettingsOperationPolicy

// RAM-only one-shot guard for a destructive detector command. Admission is
// distinct from acknowledged completion: a lost ACK must not authorize a
// second reset on a replacement session, even if persistence also fails.
class V1DestructiveSendLatch {
  public:
    void reset() { sent_ = false; admitted_ = false; admittedSession_ = 0; }
    bool shouldSend() const { return !sent_ && !admitted_; }
    bool sent() const { return sent_; }
    bool admitted() const { return admitted_; }
    uint32_t admittedSession() const { return admittedSession_; }
    void noteAdmitted(uint32_t session) { admitted_ = true; admittedSession_ = session; }
    void noteSent() { sent_ = true; }

  private:
    bool sent_ = false;
    bool admitted_ = false;
    uint32_t admittedSession_ = 0;
};

// A completed request/reply follow-up does not imply that every independent
// live observation needed by an Apply has already reached the parser. Keep the
// admission window bounded without allowing repeated callbacks to extend it.
class V1FreshObservationGate {
  public:
    void reset() {
        sessionObserved_ = false;
        sessionGeneration_ = 0;
        complete_ = false;
        completedAtMs_ = 0;
    }
    bool observeSession(uint32_t sessionGeneration) {
        if (sessionObserved_ && sessionGeneration_ == sessionGeneration) return false;
        beginCapture(sessionGeneration);
        return true;
    }
    void beginCapture(uint32_t sessionGeneration) {
        sessionObserved_ = true;
        sessionGeneration_ = sessionGeneration;
        complete_ = false;
        completedAtMs_ = 0;
    }
    void noteFollowupComplete(uint32_t nowMs, uint32_t sessionGeneration) {
        (void)observeSession(sessionGeneration);
        if (complete_) return;
        complete_ = true;
        completedAtMs_ = nowMs;
    }
    bool completeFor(uint32_t sessionGeneration) const {
        return sessionObserved_ && sessionGeneration_ == sessionGeneration && complete_;
    }
    bool shouldWait(bool snapshotComplete, uint32_t nowMs, uint32_t waitMs,
                    uint32_t sessionGeneration) const {
        return completeFor(sessionGeneration) && !snapshotComplete &&
               static_cast<uint32_t>(nowMs - completedAtMs_) < waitMs;
    }

  private:
    bool sessionObserved_ = false;
    uint32_t sessionGeneration_ = 0;
    bool complete_ = false;
    uint32_t completedAtMs_ = 0;
};

// Durable hand-off for a detector operation across the maintenance/drive
// boot boundary. Every operation is bound to one canonical detector address.
class V1SettingsOperationStore {
  public:
    enum class Kind : uint8_t { None = 0, ApplySlot = 1, ApplyProfile = 2, FactoryReset = 3, CaptureProfile = 4 };
    enum class Source : uint8_t { MaintenanceUi = 1, TripleTap = 2 };
    enum class State : uint8_t {
        None = 0,
        PendingNormalBoot,
        WaitingForDetector,
        Preparing,
        Running,
        Recapturing,
        Succeeded,
        Partial,
        Failed,
    };
    enum class Reason : uint8_t {
        None = 0,
        DetectorTimeout,
        WrongDetector,
        QueueRejected,
        DetectorDisconnected,
        ExecutorBusy,
        NoProfileConfigured,
        ProfileBusy,
        ProfileLoadFailed,
        InvalidConfiguration,
        UnsupportedConfiguration,
        ActiveSlotPersistFailed,
        StagingUnavailable,
        ApplyPartial,
        ApplyFailed,
        FactoryResetSendFailed,
        FactoryResetScopeUnverified,
        FactoryResetDefaultsMismatch,
        RecaptureStartFailed,
        RecaptureTimedOut,
        SnapshotStoreUnavailable,
        SnapshotPersistFailed,
        Interrupted,
        StorageUnavailable,
        InvalidRecord,
        InTheBoxPersistFailed,
        CompanionOwnsDetector,
    };
    enum class LoadStatus : uint8_t { Ready = 0, Unavailable, Corrupt };
    enum class StartStatus : uint8_t { Started = 0, Active, Invalid, IdentityExhausted, StorageUnavailable };
    enum class Component : uint8_t {
        UserSettings = 0,
        Display,
        Mode,
        Volume,
        CustomFrequencies,
        FactoryReset,
        Count,
    };
    using ComponentOutcome = DetectorComponentOutcome;
    enum class ComponentReason : uint8_t {
        None = 0,
        Disconnected,
        SessionChanged,
        MissingLiveSnapshot,
        VersionUnknown,
        UnsupportedFirmware,
        ProfileBusy,
        ProfileLoadFailed,
        InvalidProfileSchema,
        InvalidUserSettingValue,
        InvalidPolicy,
        InvalidVolumePair,
        UnsupportedSavedVolume,
        UnsupportedCustomFrequencies,
        UnsupportedBluetoothLed,
        CustomFrequencyPreservationRequired,
        EuroAdvancedModeInvalid,
        VolumeOwnerBusy,
        UserBytesBeforeRequired,
        UserBytesWriteFailed,
        UserBytesReadFailed,
        UserBytesMismatch,
        UserBytesTimeout,
        DisplayWriteFailed,
        DisplayMismatch,
        DisplayTimeout,
        ModeWriteFailed,
        ModeMismatch,
        ModeTimeout,
        VolumeWriteFailed,
        VolumeReadFailed,
        VolumeMismatch,
        VolumeTimeout,
        CustomConfigurationInvalid,
        CustomWriteFailed,
        CustomCommitRejected,
        CustomCommitTimeout,
        CustomReadFailed,
        CustomReadbackInvalid,
        CustomReadbackTimeout,
        FactoryDefaultUnverified,
        FactoryUserDefaultsMismatch,
        FactoryResetWriteFailed,
        ProxyOwnsDetector,
        OperationTimeout,
    };
    static constexpr size_t kComponentCount = static_cast<size_t>(Component::Count);

    struct ComponentSummary {
        bool requested = false;
        bool sent = false;
        bool verified = false;
        ComponentOutcome outcome = ComponentOutcome::NotRequested;
        ComponentReason reason = ComponentReason::None;
    };

    struct Snapshot {
        bool available = false;
        bool valid = true;
        uint32_t operationId = 0;
        uint32_t executorOperationId = 0;
        uint32_t captureBootId = 0;
        // The next ID that mutation-only firmware could allocate at capture start.
        // Zero identifies captures written before this information was recorded.
        uint32_t captureNextMutationId = 0;
        Kind kind = Kind::None;
        Source source = Source::MaintenanceUi;
        State state = State::None;
        Reason reason = Reason::None;
        int8_t slot = -1;
        bool returnToMaintenance = false;
        char targetAddress[18] = {0};
        char profileName[65] = {0};
        std::array<ComponentSummary, kComponentCount> components{};
    };

    struct StartResult {
        StartStatus status = StartStatus::StorageUnavailable;
        uint32_t operationId = 0;
    };

    LoadStatus begin();
    const Snapshot& snapshot() const { return snapshot_; }

    StartResult startApply(int slot, const char* canonicalAddress, Source source,
                           bool pendingNormalBoot, bool returnToMaintenance);
    StartResult startProfileApply(const char* profileName, const char* canonicalAddress,
                                  bool pendingNormalBoot, bool returnToMaintenance);
    StartResult startFactoryReset(const char* canonicalAddress, bool pendingNormalBoot,
                                  bool returnToMaintenance);

    StartResult startProfileCapture(const char* canonicalAddress);
    bool finishProfileCapture(uint32_t captureBootId, bool complete);

    // Normal boot recovery is fail-closed. A write may have occurred before an
    // interrupted Running/Recapturing state, so it resumes at recapture and can
    // never be promoted to success merely because the device restarted.
    bool beginNormalBoot();
    bool markPreparing();
    bool markRunning(uint32_t executorOperationId = 0);
    bool updateComponents(const std::array<ComponentSummary, kComponentCount>& components,
                          uint32_t executorOperationId);
    bool markRecapturing(Reason reason = Reason::None);
    bool finish(State terminalState, Reason reason);
    bool acknowledgeReturnToMaintenance();

    bool isActive() const;
    bool isTerminal() const;
    // A terminal maintenance-owned operation keeps admission until its durable
    // return intent is acknowledged, so ordinary Auto-Push cannot race/replay it.
    bool requiresExclusiveDetectorAdmission() const;
    bool requiresParkedBoot() const {
        return !snapshot_.valid || legacyCaptureBootGuard_ || snapshot_.returnToMaintenance;
    }
    bool requiresReadOnlyDetectorBoot() const {
        // An unreadable job may be a pending capture, even when its kind is unknown.
        return !snapshot_.valid || legacyCaptureBootGuard_ ||
               (snapshot_.kind == Kind::CaptureProfile && requiresExclusiveDetectorAdmission());
    }
    bool targetMatches(const char* canonicalAddress) const;

    static bool isCanonicalAddress(const char* address);
    static bool hasDurableFactoryResetSend(const Snapshot& snapshot);
    static bool factoryUserDefaultsMatch(const std::array<uint8_t, 6>& userBytes,
                                         bool hasUserBytes);
    static uint32_t requiredPreApplyIngressBoundary(State state, uint32_t recaptureBoundary);
    static bool nextOperationId(uint32_t current, uint32_t& next);
    static const char* kindName(Kind kind);
    static const char* sourceName(Source source);
    static const char* stateName(State state);
    static const char* reasonName(Reason reason);
    static const char* componentName(Component component);
    static const char* componentOutcomeName(ComponentOutcome outcome);
    static const char* componentReasonName(ComponentReason reason);

#ifdef UNIT_TEST
    static constexpr const char* namespaceForTest() { return "v1setjob"; }
    static constexpr const char* recordKeyForTest() { return "record"; }
#endif

  private:
    struct Record;

    StartResult start(Kind kind, int slot, const char* profileName,
                      const char* canonicalAddress, Source source,
                      bool pendingNormalBoot, bool returnToMaintenance);
    bool transition(State state, Reason reason, uint32_t executorOperationId);
    bool writeRecord(const Snapshot& snapshot);
    static uint32_t calculateCrc(const uint8_t* data, size_t length);
    static bool decodeRecord(const Record& record, Snapshot& snapshot);
    static Record encodeRecord(const Snapshot& snapshot);
    static bool persistRecord(const Record& record);

    Snapshot snapshot_{};
    uint32_t mutationId_ = 0;
    uint32_t highestId_ = 0;
    bool legacyCaptureBootGuard_ = false;
    LoadStatus loadStatus_ = LoadStatus::Ready;
};
