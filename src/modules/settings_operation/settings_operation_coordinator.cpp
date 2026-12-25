#include "settings_operation_coordinator.h"

#include "ble_client.h"
#include "modules/auto_push/auto_push_module.h"
#include "v1_firmware_compat.h"

namespace {
constexpr uint32_t kFreshObservationWaitMs = 5000;

bool settingsSnapshotComplete(const V1DetectorSnapshot& snapshot) {
    const V1FirmwareCompat::Capabilities capabilities =
        V1FirmwareCompat::capabilities(snapshot.firmwareVersion);
    return snapshot.hasUserBytes &&
        (!capabilities.allVolume || snapshot.hasCurrentVolume) &&
        (!capabilities.modeObservation || snapshot.hasMode) &&
        (!capabilities.displayActive || snapshot.hasDisplayOn) &&
        (!capabilities.customSweeps || (snapshot.hasSweepSections && snapshot.hasMaxSweepIndex &&
                                         snapshot.hasSweepDefinitions));
}

} // namespace

void SettingsOperationCoordinator::beginNormalBoot() {
    const bool operationRecovered = settingsOperations_.beginNormalBoot();
    const auto bootOperation = settingsOperations_.snapshot();
    settingsOperationBootRecoveryPending_ =
        !operationRecovered && bootOperation.available && bootOperation.valid;
    settingsOperationBootRecoveryAttemptMs_ = millis();
}

void SettingsOperationCoordinator::process(uint32_t nowMs) {
    serviceOperation(nowMs);
    // Process cancellations before the next wire command.
    autoPush_.process();
}

bool SettingsOperationCoordinator::acknowledgePendingMaintenanceReturn() {
    if (!settingsOperations_.isTerminal() || !settingsOperations_.snapshot().returnToMaintenance) return true;
    return settingsOperations_.acknowledgeReturnToMaintenance();
}

bool SettingsOperationCoordinator::phoneConnected() const {
    return ble_.isProxyClientConnected() || ble_.hasActiveProxyPhoneSession();
}

bool SettingsOperationCoordinator::beginSlotApply(int newSlot) {
    if (phoneConnected()) return false;
    if (autoPush_.isActive() || settingsOperations_.requiresExclusiveDetectorAdmission()) return false;
    String address;
    if (!effects_.readConnectedAddress(address, effects_.context)) return false;
    const auto started = settingsOperations_.startApply(
        newSlot, address.c_str(), V1SettingsOperationStore::Source::TripleTap,
        false, false);
    if (started.status != V1SettingsOperationStore::StartStatus::Started) return false;
    if (!settingsOperations_.markPreparing()) {
        (void)settingsOperations_.finish(V1SettingsOperationStore::State::Failed,
                                         V1SettingsOperationStore::Reason::StorageUnavailable);
        return false;
    }
    observedSettingsOperationId_ = 0;
    return true;
}

bool SettingsOperationCoordinator::snapshotMatchesSession(const V1DetectorSnapshot& snapshot, uint32_t session) const {
    return snapshot.sessionGeneration == session && ble_.isConnected() && ble_.sessionGeneration() == session;
}

bool SettingsOperationCoordinator::persistFinalSnapshot(const String& address, const V1DetectorSnapshot& snapshot) {
    const auto result = effects_.persistSnapshot(address, snapshot, true, effects_.context);
    if (result == SnapshotPersistResult::Ok) return true;
    using Reason = V1SettingsOperationStore::Reason;
    (void)settingsOperations_.finish(V1SettingsOperationStore::State::Failed,
        result == SnapshotPersistResult::StoreUnavailable ? Reason::SnapshotStoreUnavailable : Reason::SnapshotPersistFailed);
    return false;
}

void SettingsOperationCoordinator::finishSettingsRecapture(
    const V1SettingsOperationStore::Snapshot& operation, const String& address, uint32_t session, uint32_t nowMs) {
    V1DetectorSnapshot snapshot = effects_.captureSnapshot(settingsRecaptureIngressBoundary_, effects_.context);
    if (!snapshotMatchesSession(snapshot, session)) return;
    const bool complete = settingsSnapshotComplete(snapshot);
    if (settingsFreshObservationGate_.shouldWait(complete, nowMs, kFreshObservationWaitMs, session)) return;
    snapshot.captureTimedOut = snapshot.captureTimedOut || !complete;
    if (!persistFinalSnapshot(address, snapshot)) return;

    V1SettingsOperationStore::State terminal = V1SettingsOperationStore::State::Succeeded;
    V1SettingsOperationStore::Reason reason = V1SettingsOperationStore::Reason::None;
    bool preserveInterruptedFactoryTruth = false;
    if (operation.kind == V1SettingsOperationStore::Kind::FactoryReset) {
        if (!V1SettingsOperationStore::hasDurableFactoryResetSend(operation)) {
            // Factory defaults cannot prove that an interrupted reset was sent.
            terminal = V1SettingsOperationStore::State::Partial;
            reason = V1SettingsOperationStore::Reason::Interrupted;
            preserveInterruptedFactoryTruth = true;
        } else {
            auto components = operation.components;
            auto& user = components[static_cast<size_t>(V1SettingsOperationStore::Component::UserSettings)];
            const bool userDefaultsMatch = V1SettingsOperationStore::factoryUserDefaultsMatch(
                snapshot.userBytes, snapshot.hasUserBytes);
            if (userDefaultsMatch) {
                user.verified = true;
                user.outcome = V1SettingsOperationStore::ComponentOutcome::Verified;
                user.reason = V1SettingsOperationStore::ComponentReason::None;
            } else if (snapshot.hasUserBytes) {
                user.verified = false;
                user.outcome = V1SettingsOperationStore::ComponentOutcome::Mismatch;
                user.reason = V1SettingsOperationStore::ComponentReason::FactoryUserDefaultsMismatch;
            }
            if (!settingsOperations_.updateComponents(components, 0)) return;
            terminal = V1SettingsOperationStore::State::Partial;
            reason = snapshot.hasUserBytes && !userDefaultsMatch
                ? V1SettingsOperationStore::Reason::FactoryResetDefaultsMismatch
                : V1SettingsOperationStore::Reason::FactoryResetScopeUnverified;
        }
    } else if (operation.reason == V1SettingsOperationStore::Reason::ApplyFailed) {
        terminal = V1SettingsOperationStore::State::Failed;
        reason = operation.reason;
    } else if (operation.reason == V1SettingsOperationStore::Reason::ApplyPartial ||
               operation.reason == V1SettingsOperationStore::Reason::InTheBoxPersistFailed ||
               operation.reason == V1SettingsOperationStore::Reason::Interrupted) {
        terminal = V1SettingsOperationStore::State::Partial;
        reason = operation.reason;
    }
    if (!complete && terminal != V1SettingsOperationStore::State::Failed &&
        reason != V1SettingsOperationStore::Reason::InTheBoxPersistFailed &&
        !preserveInterruptedFactoryTruth) {
        terminal = V1SettingsOperationStore::State::Partial;
        reason = V1SettingsOperationStore::Reason::RecaptureTimedOut;
    }
    (void)settingsOperations_.finish(terminal, reason);
}

void SettingsOperationCoordinator::serviceOperation(uint32_t nowMs) {
    // A recovered Running record can represent a reset already sent.
    if (settingsOperationBootRecoveryPending_) {
        if (static_cast<uint32_t>(nowMs - settingsOperationBootRecoveryAttemptMs_) < 1000u) return;
        settingsOperationBootRecoveryAttemptMs_ = nowMs;
        if (!settingsOperations_.beginNormalBoot()) return;
        settingsOperationBootRecoveryPending_ = false;
    }
    if (settingsWrongDetectorDisconnectPending_) {
        settingsWrongDetectorDisconnectPending_ = false;
        ble_.disconnect();
        return;
    }
    const V1SettingsOperationStore::Snapshot initial = settingsOperations_.snapshot();
    if (!initial.available || !initial.valid) return;
    if (initial.operationId != observedSettingsOperationId_) {
        ble_.cancelCommand(V1CommandOwner::FactoryReset);
        observedSettingsOperationId_ = initial.operationId;
        observedSettingsOperationState_ = initial.state;
        settingsOperationStartedMs_ = nowMs;
        settingsOperationNextActionMs_ = 0;
        settingsRecaptureIngressBoundary_ = 0;
        settingsRecaptureStarted_ = false;
        settingsFreshObservationGate_.reset();
        factoryResetSendLatch_.reset();
        settingsWrongDetectorDisconnectPending_ = false;
        settingsReturnRetry_.clear();
    } else if (initial.state != observedSettingsOperationState_) {
        observedSettingsOperationState_ = initial.state;
        settingsOperationNextActionMs_ = 0;
        if (initial.state == V1SettingsOperationStore::State::Recapturing) {
            settingsRecaptureIngressBoundary_ = 0;
            settingsRecaptureStarted_ = false;
            settingsFreshObservationGate_.reset();
        }
    }

    if (settingsOperations_.isTerminal()) {
        ble_.cancelCommand(V1CommandOwner::FactoryReset);
        if (initial.returnToMaintenance && settingsReturnRetry_.due(nowMs) &&
            (initial.kind != V1SettingsOperationStore::Kind::CaptureProfile || !ble_.isProxyClientConnected())) {
            settingsReturnRetry_.defer(nowMs);
            effects_.requestMaintenanceRestart(effects_.context);
        }
        return;
    }

    if (initial.kind == V1SettingsOperationStore::Kind::CaptureProfile) {
        if (initial.state == V1SettingsOperationStore::State::WaitingForDetector) serviceProfileCapture(nowMs);
        return;
    }

    // Keep this boot's transport receipt across disconnects and storage retries.
    if (initial.kind == V1SettingsOperationStore::Kind::FactoryReset &&
        initial.state == V1SettingsOperationStore::State::Running && factoryResetSendLatch_.sent()) {
        if (settingsOperationNextActionMs_ == 0 ||
            static_cast<int32_t>(nowMs - settingsOperationNextActionMs_) >= 0) {
            settingsOperationNextActionMs_ = nowMs + 50u;
            persistFactoryResetSend(initial);
        }
        return;
    }

    // The phone app owns profile changes. A phone that connects after the
    // triple-tap ends it before the slot changes.
    if (initial.source == V1SettingsOperationStore::Source::TripleTap &&
        (initial.state == V1SettingsOperationStore::State::WaitingForDetector ||
         initial.state == V1SettingsOperationStore::State::Preparing) && phoneConnected()) {
        (void)settingsOperations_.finish(V1SettingsOperationStore::State::Failed,
            V1SettingsOperationStore::Reason::CompanionOwnsDetector);
        return;
    }

    constexpr uint32_t kDetectorWaitTimeoutMs = 60000u;
    constexpr uint32_t kOperationTimeoutMs = 90000u;
    if ((initial.state == V1SettingsOperationStore::State::WaitingForDetector ||
         initial.state == V1SettingsOperationStore::State::Preparing) &&
        static_cast<uint32_t>(nowMs - settingsOperationStartedMs_) >= kDetectorWaitTimeoutMs) {
        ble_.cancelCommand(V1CommandOwner::FactoryReset);
        (void)settingsOperations_.finish(V1SettingsOperationStore::State::Failed,
            V1SettingsOperationStore::Reason::DetectorTimeout);
        return;
    }
    if (static_cast<uint32_t>(nowMs - settingsOperationStartedMs_) >= kOperationTimeoutMs) {
        ble_.cancelCommand(V1CommandOwner::FactoryReset);
        if (initial.kind == V1SettingsOperationStore::Kind::FactoryReset &&
            initial.state == V1SettingsOperationStore::State::Running && factoryResetSendLatch_.admitted()) {
            (void)settingsOperations_.finish(V1SettingsOperationStore::State::Failed,
                                             V1SettingsOperationStore::Reason::FactoryResetScopeUnverified);
            return;
        }
        bool detectorWritesSent = false;
        if (initial.state == V1SettingsOperationStore::State::Running &&
            initial.kind != V1SettingsOperationStore::Kind::FactoryReset) {
            auto summary = autoPush_.executionSummary();
            if (summary.operationId != 0 &&
                (initial.executorOperationId == 0 || summary.operationId == initial.executorOperationId)) {
                // Cancel first so storage retries cannot leave the executor sending.
                autoPush_.cancelForTimeout();
                summary = autoPush_.executionSummary();
                if (!settingsOperations_.updateComponents(summary.components, summary.operationId)) return;
                for (const auto& component : summary.components) {
                    detectorWritesSent = detectorWritesSent || component.sent;
                }
            }
        }
        const auto terminal = initial.state == V1SettingsOperationStore::State::Recapturing || detectorWritesSent
            ? V1SettingsOperationStore::State::Partial
            : V1SettingsOperationStore::State::Failed;
        (void)settingsOperations_.finish(terminal,
            initial.state == V1SettingsOperationStore::State::Recapturing
                ? V1SettingsOperationStore::Reason::RecaptureTimedOut
                : V1SettingsOperationStore::Reason::DetectorTimeout);
        return;
    }

    const uint32_t settingsSessionGeneration = ble_.sessionGeneration();
    String address;
    const bool matchingDetector = effects_.readConnectedAddress(address, effects_.context) &&
        settingsOperations_.targetMatches(address.c_str());
    if (matchingDetector &&
        settingsFreshObservationGate_.observeSession(settingsSessionGeneration) &&
        (initial.state == V1SettingsOperationStore::State::Preparing ||
         initial.state == V1SettingsOperationStore::State::Recapturing)) {
        // A new link needs fresh replies.
        settingsRecaptureIngressBoundary_ = 0;
        settingsRecaptureStarted_ = false;
    }
    if ((initial.state == V1SettingsOperationStore::State::WaitingForDetector ||
         initial.state == V1SettingsOperationStore::State::Preparing) &&
        matchingDetector && settingsFreshObservationGate_.completeFor(settingsSessionGeneration)) {
        const uint32_t requiredBoundary = V1SettingsOperationStore::requiredPreApplyIngressBoundary(
            initial.state, settingsRecaptureIngressBoundary_);
        const V1DetectorSnapshot snapshot = effects_.captureSnapshot(requiredBoundary, effects_.context);
        if (!snapshotMatchesSession(snapshot, settingsSessionGeneration)) return;
        const bool complete = settingsSnapshotComplete(snapshot);
        if (settingsFreshObservationGate_.shouldWait(
                complete, nowMs, kFreshObservationWaitMs, settingsSessionGeneration)) return;
        if (effects_.persistSnapshot(address, snapshot, false, effects_.context) != SnapshotPersistResult::Ok) {
            (void)settingsOperations_.finish(V1SettingsOperationStore::State::Failed,
                V1SettingsOperationStore::Reason::SnapshotStoreUnavailable);
            return;
        }
        if (initial.kind == V1SettingsOperationStore::Kind::FactoryReset) {
            auto components = initial.components;
            for (auto& component : components) {
                component.requested = true;
                component.outcome = V1SettingsOperationStore::ComponentOutcome::Pending;
                component.reason = V1SettingsOperationStore::ComponentReason::None;
            }
            if (!settingsOperations_.updateComponents(components, 0)) return;
            if (!settingsOperations_.markRunning(0)) return;
            attemptFactoryReset(settingsOperations_.snapshot());
        } else {
            queueSettingsApply(initial, snapshot);
        }
        return;
    }

    if (initial.state == V1SettingsOperationStore::State::Preparing && matchingDetector &&
        !settingsRecaptureStarted_) {
        settingsRecaptureIngressBoundary_ = ble_.latestV1NotificationIngressSequence();
        if (ble_.beginSettingsRecapture()) {
            settingsFreshObservationGate_.beginCapture(settingsSessionGeneration);
            settingsRecaptureStarted_ = true;
        }
        return;
    }

    if (initial.state == V1SettingsOperationStore::State::Running) {
        if (initial.kind == V1SettingsOperationStore::Kind::FactoryReset) {
            if (matchingDetector &&
                (settingsOperationNextActionMs_ == 0 ||
                 static_cast<int32_t>(nowMs - settingsOperationNextActionMs_) >= 0)) {
                settingsOperationNextActionMs_ = nowMs + 50u;
                attemptFactoryReset(initial);
            }
            return;
        }
        const AutoPushModule::ExecutionSummary summary = autoPush_.executionSummary();
        if (summary.operationId == 0 ||
            (initial.executorOperationId != 0 && summary.operationId != initial.executorOperationId)) return;
        bool changed = initial.executorOperationId != summary.operationId;
        for (size_t index = 0; index < V1SettingsOperationStore::kComponentCount && !changed; ++index) {
            const auto& left = initial.components[index];
            const auto& right = summary.components[index];
            changed = left.requested != right.requested || left.sent != right.sent ||
                      left.verified != right.verified || left.outcome != right.outcome ||
                      left.reason != right.reason;
        }
        if (changed && !settingsOperations_.updateComponents(summary.components, summary.operationId)) return;
        if (summary.active || summary.result == AutoPushModule::PublicResult::Queued ||
            summary.result == AutoPushModule::PublicResult::InProgress) return;
        V1SettingsOperationStore::Reason reason = V1SettingsOperationStore::Reason::ApplyFailed;
        if (summary.result == AutoPushModule::PublicResult::Succeeded) {
            reason = V1SettingsOperationStore::Reason::None;
        } else if (summary.result == AutoPushModule::PublicResult::Partial) {
            reason = V1SettingsOperationStore::Reason::ApplyPartial;
        }
        if (summary.inTheBoxPersistFailed)
            reason = V1SettingsOperationStore::Reason::InTheBoxPersistFailed;
        (void)settingsOperations_.markRecapturing(reason);
        return;
    }

    if (initial.state == V1SettingsOperationStore::State::Recapturing) {
        if (!matchingDetector) return;
        if (!settingsRecaptureStarted_ &&
            !settingsFreshObservationGate_.completeFor(settingsSessionGeneration)) {
            settingsRecaptureIngressBoundary_ = ble_.latestV1NotificationIngressSequence();
            if (ble_.beginSettingsRecapture()) {
                settingsFreshObservationGate_.beginCapture(settingsSessionGeneration);
                settingsRecaptureStarted_ = true;
            }
            return;
        }
        if (settingsFreshObservationGate_.completeFor(settingsSessionGeneration)) {
            finishSettingsRecapture(initial, address, settingsSessionGeneration, nowMs);
        }
    }
}

void SettingsOperationCoordinator::serviceProfileCapture(uint32_t nowMs) {
    using State = V1SettingsOperationStore::State;
    using Reason = V1SettingsOperationStore::Reason;

    const uint32_t session = ble_.sessionGeneration();
    const uint32_t proxyEpoch = ble_.proxyConnectionEpoch();
    const bool companion = ble_.isProxyClientConnected();
    String address;
    const bool connected = ble_.isConnected() && effects_.readConnectedAddress(address, effects_.context);
    const bool matching = connected && settingsOperations_.targetMatches(address.c_str());

    if (settingsRecaptureStarted_ && (!matching || companion || proxyEpoch != captureProxyEpoch_ ||
        session != captureSessionGeneration_)) {
        settingsRecaptureStarted_ = false;
        settingsFreshObservationGate_.reset();
    }

    constexpr uint32_t kCaptureDeadlineMs = 60000u;
    if (nowMs - settingsOperationStartedMs_ >= kCaptureDeadlineMs) {
        const Reason reason = companion ? Reason::CompanionOwnsDetector :
            (connected && !matching ? Reason::WrongDetector :
             (matching ? Reason::RecaptureTimedOut : Reason::DetectorTimeout));
        (void)settingsOperations_.finish(State::Failed, reason);
        return;
    }
    // A connected link can still be completing discovery.
    if (companion || !matching || captureReadySession_ == 0 || captureReadySession_ != session) return;

    if (!settingsRecaptureStarted_) {
        const uint32_t boundary = ble_.latestV1NotificationIngressSequence();
        if (ble_.beginSettingsRecapture()) {
            captureSessionGeneration_ = session;
            captureProxyEpoch_ = proxyEpoch;
            settingsRecaptureIngressBoundary_ = boundary;
            settingsFreshObservationGate_.beginCapture(session);
            settingsRecaptureStarted_ = true;
        }
        return;
    }
    if (!settingsFreshObservationGate_.completeFor(session)) return;

    V1DetectorSnapshot snapshot = effects_.captureSnapshot(settingsRecaptureIngressBoundary_, effects_.context);
    const bool bluetoothExpected = V1FirmwareCompat::capabilities(snapshot.firmwareVersion).customSweeps;
    const bool complete = settingsSnapshotComplete(snapshot) && snapshot.hasFirmwareVersion &&
                          (!bluetoothExpected || snapshot.hasBluetoothIndicator) && !snapshot.captureTimedOut;
    if (settingsFreshObservationGate_.shouldWait(complete, nowMs, kFreshObservationWaitMs, session)) return;
    // The detector or companion can change while observations are copied.
    if (!snapshotMatchesSession(snapshot, session) || ble_.isProxyClientConnected() || ble_.proxyConnectionEpoch() != proxyEpoch) return;
    snapshot.captureTimedOut = !complete;
    if (snapshot.capturedBootId == 0) {
        (void)settingsOperations_.finish(State::Failed, Reason::StorageUnavailable);
        return;
    }
    if (!persistFinalSnapshot(address, snapshot)) return;
    (void)settingsOperations_.finishProfileCapture(snapshot.capturedBootId, complete);
}

void SettingsOperationCoordinator::queueSettingsApply(const V1SettingsOperationStore::Snapshot& operation,
                                      const V1DetectorSnapshot& preApply) {
    autoPush_.setPreApplySnapshot(preApply);
    if (!settingsOperations_.markRunning(0)) return;
    AutoPushModule::QueueResult queued = AutoPushModule::QueueResult::STAGING_UNAVAILABLE;
    if (operation.kind == V1SettingsOperationStore::Kind::ApplySlot) {
        const bool activate = operation.source == V1SettingsOperationStore::Source::TripleTap;
        queued = autoPush_.queueSlotPush(operation.slot, activate, false);
    } else {
        AutoPushModule::PushNowRequest request;
        request.slotIndex = effects_.readActiveSlot(effects_.context);
        request.hasProfileOverride = true;
        request.profileName = operation.profileName;
        queued = autoPush_.queuePushNow(request);
    }
    if (queued != AutoPushModule::QueueResult::QUEUED) {
        (void)settingsOperations_.finish(V1SettingsOperationStore::State::Failed,
                                         AutoPushModule::durableReasonForQueueResult(queued));
        return;
    }
    if (operation.source == V1SettingsOperationStore::Source::TripleTap) {
        effects_.presentQueuedProfile(operation.slot, effects_.context);
    }
    const AutoPushModule::ExecutionSummary summary = autoPush_.executionSummary();
    (void)settingsOperations_.updateComponents(summary.components, summary.operationId);
}

void SettingsOperationCoordinator::attemptFactoryReset(const V1SettingsOperationStore::Snapshot& operation) {
    if (operation.kind != V1SettingsOperationStore::Kind::FactoryReset || !ble_.isConnected()) return;
    auto components = operation.components;
    V1BLEClient::CommandScope commandScope(ble_, V1CommandOwner::FactoryReset);
    const uint32_t session = ble_.sessionGeneration();
    // A lost acknowledgement can hide a completed reset. Poll only the original job.
    const bool admittedJobLost = factoryResetSendLatch_.admitted() &&
        (factoryResetSendLatch_.admittedSession() != session ||
         !ble_.commandInFlight(V1CommandOwner::FactoryReset));
    const SendResult result = admittedJobLost ? SendResult::FAILED : ble_.factoryResetDetector();
    if (result == SendResult::IN_FLIGHT) {
        factoryResetSendLatch_.noteAdmitted(session);
        return;
    }
    if (result == SendResult::NOT_YET) return;
    if (result != SendResult::SENT) {
        const bool unacknowledged = factoryResetSendLatch_.admitted();
        for (size_t index = 0; index < V1SettingsOperationStore::kComponentCount; ++index) {
            components[index].outcome = index == static_cast<size_t>(V1SettingsOperationStore::Component::FactoryReset)
                ? V1SettingsOperationStore::ComponentOutcome::WriteFailed
                : V1SettingsOperationStore::ComponentOutcome::Blocked;
            components[index].reason = unacknowledged
                ? V1SettingsOperationStore::ComponentReason::FactoryDefaultUnverified
                : V1SettingsOperationStore::ComponentReason::FactoryResetWriteFailed;
        }
        (void)settingsOperations_.updateComponents(components, 0);
        (void)settingsOperations_.finish(V1SettingsOperationStore::State::Failed,
            unacknowledged ? V1SettingsOperationStore::Reason::FactoryResetScopeUnverified
                          : V1SettingsOperationStore::Reason::FactoryResetSendFailed);
        return;
    }
    factoryResetSendLatch_.noteSent();
    persistFactoryResetSend(operation);
}

void SettingsOperationCoordinator::persistFactoryResetSend(const V1SettingsOperationStore::Snapshot& operation) {
    if (!V1SettingsOperationStore::hasDurableFactoryResetSend(operation)) {
        auto components = operation.components;
        for (size_t index = 0; index < components.size(); ++index) {
            auto& component = components[index];
            component.sent = true;
            component.verified = false;
            component.outcome = V1SettingsOperationStore::ComponentOutcome::Sent;
            component.reason = index == static_cast<size_t>(V1SettingsOperationStore::Component::FactoryReset)
                ? V1SettingsOperationStore::ComponentReason::None
                : V1SettingsOperationStore::ComponentReason::FactoryDefaultUnverified;
        }
        if (!settingsOperations_.updateComponents(components, 0)) return;
    }
    (void)settingsOperations_.markRecapturing(V1SettingsOperationStore::Reason::FactoryResetScopeUnverified);
}

bool SettingsOperationCoordinator::allowsOrdinaryAutoPush() const {
    return settingsOperations_.snapshot().valid && !settingsOperations_.requiresExclusiveDetectorAdmission();
}

SettingsOperationCoordinator::StableAdmission SettingsOperationCoordinator::onStableConnection() {
    // An unreadable job cannot authorize an automatic Apply.
    if (allowsOrdinaryAutoPush()) return StableAdmission::AllowOrdinaryAutoPush;
    if (!settingsOperations_.snapshot().valid) return StableAdmission::OwnedOrBlocked;
    const V1SettingsOperationStore::Snapshot operation = settingsOperations_.snapshot();
    const uint32_t session = ble_.sessionGeneration();
    String address;
    if (!effects_.readConnectedAddress(address, effects_.context) || !settingsOperations_.targetMatches(address.c_str())) {
        // An ambiguous Capture has no known target to disconnect.
        if (settingsOperations_.requiresReadOnlyDetectorBoot()) return StableAdmission::OwnedOrBlocked;
        // The job owns its target until its return is acknowledged.
        settingsWrongDetectorDisconnectPending_ = ble_.isConnected();
        return StableAdmission::OwnedOrBlocked;
    }
    if (operation.kind == V1SettingsOperationStore::Kind::CaptureProfile) {
        captureReadySession_ = session;
        if (!settingsRecaptureStarted_ || captureSessionGeneration_ != session ||
            captureProxyEpoch_ != ble_.proxyConnectionEpoch() || ble_.isProxyClientConnected()) {
            return StableAdmission::OwnedOrBlocked;
        }
    }
    using State = V1SettingsOperationStore::State;
    if (operation.state == State::Recapturing || operation.state == State::WaitingForDetector ||
        operation.state == State::Preparing) {
        settingsFreshObservationGate_.noteFollowupComplete(static_cast<uint32_t>(millis()), session);
    }
    return StableAdmission::OwnedOrBlocked;
}
