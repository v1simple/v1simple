#include "connection_cycle_coordinator_module.h"

#include "../../settings_sanitize.h"

namespace {

// If no V1 connects within this window, advance past SCAN_V1 so downstream
// connection work cannot leave the coordinator stuck during a quiet boot.
constexpr uint32_t kScanV1FallbackMs = 30000;
// Auto-push begins only after the V1 connection burst settles (up to 2.5 s),
// so its terminal deadline must remain distinct from the shorter configurable
// quiet fallback used when auto-push is not blocking the phase.
constexpr uint32_t kV1SettleHardDeadlineMs = 10000;

bool hasElapsed(const uint32_t nowMs, const uint32_t startMs, const uint32_t durationMs) {
    return static_cast<int32_t>(nowMs - startMs) >= static_cast<int32_t>(durationMs);
}

bool isObdConnectingState(const ObdConnectionState state) {
    switch (state) {
    case ObdConnectionState::CONNECTING:
    case ObdConnectionState::DISCOVERING:
    case ObdConnectionState::AT_INIT:
        return true;
    default:
        return false;
    }
}

bool isObdConnectFailureState(const ObdConnectionState state) {
    switch (state) {
    case ObdConnectionState::IDLE:
    case ObdConnectionState::WAIT_BOOT:
    case ObdConnectionState::DISCONNECTED:
    case ObdConnectionState::ECU_IDLE:
        return true;
    default:
        return false;
    }
}

bool shouldOpenPassiveProxyWindow(const CycleContext& ctx) {
    if (!ctx.proxyEnabled) {
        return false;
    }

    // An established OBD session outranks proxy discovery: avoid simultaneous
    // V1 + OBD + phone load. Retry proxy in a non-OBD cycle or by debug control.
    if (ctx.obdConnected) {
        return false;
    }

    if (!ctx.obdEnabled || !ctx.obdSavedAddressValid) {
        return true;
    }

    return ctx.proxyClientConnected || ctx.proxyClientConnectedOnceThisBoot;
}

bool isExplicitProxyAppMode(const CycleContext& ctx) {
    return ctx.proxyEnabled && !ctx.obdEnabled;
}

CycleState nextPostObdState(const CycleContext& ctx) {
    if (shouldOpenPassiveProxyWindow(ctx)) {
        return CycleState::PROXY_OPEN;
    }

    return CycleState::STEADY;
}

} // namespace

void ConnectionCycleCoordinatorModule::begin(ConnectionCycleLifecycle& lifecycle) {
    lifecycle_ = &lifecycle;
    reset();
}

void ConnectionCycleCoordinatorModule::reset() {
    state_ = CycleState::SCAN_V1;
    stateEnteredMs_ = 0;
    stateEnteredMsValid_ = false;
    totalTransitionCount_ = 0;
    lastObdAttemptMs_ = 0;
    obdAttemptRecorded_ = false;
    previousObdPolling_ = false;
    savedObdReturnWindow_ = false;
    pollingRetryInProgress_ = false;
    teardownStepStartedMs_ = 0;
    teardownStep_ = TeardownStep::Idle;
    wasV1Connected_ = false;
    lastProxyClientConnected_ = false;
    recoveredSettingsAdmissionPending_ = false;
    v1VerifyPushMatched_ = false;
    v1VerifyPushMatchedAtMs_ = 0;
    obdScanWindowMs_ = kConnectionCycleObdScanWindowMsDefault;
    obdRetryIntervalMs_ = kConnectionCycleObdRetryIntervalMsDefault;
    proxyOpenWindowMs_ = kConnectionCycleProxyOpenWindowMsDefault;
    v1SettleQuietMs_ = kConnectionCycleV1SettleQuietMsDefault;
    v1SettleFallbackMs_ = kConnectionCycleV1SettleFallbackMsDefault;
    teardownAckTimeoutMs_ = kConnectionCycleTeardownAckTimeoutMsDefault;
}

void ConnectionCycleCoordinatorModule::update(const CycleContext& ctx) {
    if (!stateEnteredMsValid_) {
        stateEnteredMs_ = ctx.nowMs;
        stateEnteredMsValid_ = true;
    }

    updateTimingConfig(ctx);

    const bool recoveredSettingsAdmission = recoveredSettingsAdmissionPending_;
    recoveredSettingsAdmissionPending_ = false;

    // Only a previously established saved link earns a prompt return.
    // A real attempt consumes it. Manual pairing and phone ownership supersede it.
    const bool saved = ctx.obdEnabled && ctx.obdSavedAddressValid && !ctx.manualObdScanPending &&
                       !ctx.proxyClientConnected;
    if (!saved || ctx.obdState == ObdConnectionState::IDLE || ctx.obdState == ObdConnectionState::ECU_IDLE ||
        ctx.obdState == ObdConnectionState::WAIT_BOOT || isObdConnectingState(ctx.obdState)) {
        previousObdPolling_ = false;
    } else if (ctx.obdPollingLinkEstablished) {
        previousObdPolling_ = true;
    }
    if (!saved || ctx.obdState != ObdConnectionState::DISCONNECTED) savedObdReturnWindow_ = false;

    // Retire the interrupted-retry opportunity on failure, success or a change of owner.
    if (!saved || ctx.obdState != ObdConnectionState::CONNECTING) pollingRetryInProgress_ = false;

    const bool v1Connected = !wasV1Connected_ && ctx.v1GattConnected;
    const bool v1Dropped = wasV1Connected_ && !ctx.v1GattConnected;
    if (v1Dropped && state_ != CycleState::TEARDOWN && state_ != CycleState::SCAN_V1) {
        // If V1 teardown cancels an ordinary reconnect, the adapter has
        // not yet failed. Give it one attempt after V1 settles again.
        if (pollingRetryInProgress_) {
            previousObdPolling_ = true;
            pollingRetryInProgress_ = false;
        }
        enterTeardown(ctx.nowMs, ctx.obdPollingLinkEstablished && !ctx.proxyClientConnected);
        wasV1Connected_ = ctx.v1GattConnected;
        lastProxyClientConnected_ = ctx.proxyClientConnected;
        return;
    }

    // Provisional OBD-disabled settings may already have completed this V1
    // cycle. A recovered saved adapter still needs its initial admission.
    // Reuse settling under the recovered policy without resetting the BLE
    // session, replaying its capture/AutoPush callback, or bypassing teardown.
    if (recoveredSettingsAdmission && ctx.v1GattConnected && ctx.obdEnabled &&
        ctx.obdSavedAddressValid && ctx.obdState == ObdConnectionState::WAIT_BOOT &&
        (state_ == CycleState::PROXY_OPEN || state_ == CycleState::STEADY)) {
        transitionTo(CycleState::V1_SETTLING, ctx.nowMs);
    }

    if (ctx.v1VerifyPushMatchEdge) {
        v1VerifyPushMatched_ = true;
        v1VerifyPushMatchedAtMs_ = ctx.nowMs;
    }

    // Explicit Proxy / App mode must open its phone-advertising window in
    // drive mode even if auto-push is globally enabled; there may be no profile
    // write/readback edge to wait for, and OBD is intentionally disabled.
    const bool autoPushBlocksV1Settle = ctx.autoPushEnabled && !isExplicitProxyAppMode(ctx);
    const bool v1SettledByVerifyPush =
        ctx.v1GattConnected && v1VerifyPushMatched_ &&
        hasElapsed(ctx.nowMs, v1VerifyPushMatchedAtMs_, v1SettleQuietMs_) &&
        hasElapsed(ctx.nowMs, ctx.v1LastEventMs, v1SettleQuietMs_);
    const bool v1SettledByFallback =
        ctx.v1GattConnected && !autoPushBlocksV1Settle && hasElapsed(ctx.nowMs, ctx.v1LastEventMs, v1SettleFallbackMs_);
    // Auto-push can complete the phase early through VerifyPush, but a missing
    // verification edge or continuing V1 traffic must never make V1_SETTLING
    // absorbing.
    const bool v1SettledByDeadline =
        ctx.v1GattConnected && hasElapsed(ctx.nowMs, stateEnteredMs_, kV1SettleHardDeadlineMs);
    const bool v1Settled = v1SettledByVerifyPush || v1SettledByFallback || v1SettledByDeadline;
    const bool obdSettled =
        ctx.obdConnected && ctx.obdState == ObdConnectionState::POLLING && ctx.obdHasValidSpeedSample;

    switch (state_) {
    case CycleState::SCAN_V1:
        if (ctx.v1GattConnected) {
            transitionTo(CycleState::V1_SETTLING, ctx.nowMs);
        } else if (ctx.bootReady && hasElapsed(ctx.nowMs, stateEnteredMs_, kScanV1FallbackMs)) {
            transitionTo(CycleState::STEADY, ctx.nowMs);
        }
        break;

    case CycleState::V1_SETTLING:
        if (v1Settled) {
            // Snapshot precedes callback drain. A polling link can already be
            // down on this tick but only show DISCONNECTED on the next tick.
            savedObdReturnWindow_ = saved && (ctx.obdState == ObdConnectionState::DISCONNECTED ||
                (ctx.obdState == ObdConnectionState::POLLING && previousObdPolling_ && !ctx.obdPollingLinkEstablished));
            transitionTo(ctx.obdEnabled ? CycleState::OBD_SCAN : nextPostObdState(ctx), ctx.nowMs);
        }
        break;

    case CycleState::OBD_SCAN:
        if (obdSettled) {
            transitionTo(CycleState::OBD_SETTLED, ctx.nowMs);
        } else if (isObdConnectingState(ctx.obdState)) {
            transitionTo(CycleState::OBD_CONNECT, ctx.nowMs);
        } else if (hasElapsed(ctx.nowMs, stateEnteredMs_, obdScanWindowMs_)) {
            // The automatic window cannot cancel an owner-initiated pairing attempt.
            if (!ctx.manualObdScanPending) {
                lifecycle_->stopObdScan();
            }
            transitionTo(nextPostObdState(ctx), ctx.nowMs);
        }
        break;

    case CycleState::OBD_CONNECT:
        if (obdSettled) {
            transitionTo(CycleState::OBD_SETTLED, ctx.nowMs);
        } else if (ctx.obdState == ObdConnectionState::ERROR_BACKOFF) {
            // Polling has already begun. An ECU without speed data yet is an
            // established session recovering under the runtime's backoff policy,
            // not a pending connection to cancel.
            transitionTo(nextPostObdState(ctx), ctx.nowMs);
        } else if (isObdConnectFailureState(ctx.obdState)) {
            lifecycle_->cancelObdConnect();
            transitionTo(nextPostObdState(ctx), ctx.nowMs);
        }
        break;

    case CycleState::OBD_SETTLED:
        transitionTo(nextPostObdState(ctx), ctx.nowMs);
        break;

    case CycleState::PROXY_OPEN:
        if (!isExplicitProxyAppMode(ctx) && !ctx.proxyClientConnected &&
            hasElapsed(ctx.nowMs, stateEnteredMs_, proxyOpenWindowMs_)) {
            lifecycle_->stopProxyAdvertising();
            transitionTo(CycleState::STEADY, ctx.nowMs);
        }
        break;

    case CycleState::STEADY:
        if (v1Connected) {
            transitionTo(CycleState::V1_SETTLING, ctx.nowMs);
        }
        break;

    case CycleState::TEARDOWN:
        updateTeardown(ctx.nowMs);
        break;
    }

    wasV1Connected_ = ctx.v1GattConnected;
    lastProxyClientConnected_ = ctx.proxyClientConnected;
}

bool ConnectionCycleCoordinatorModule::obdScanAllowed() const {
    return state_ == CycleState::OBD_SCAN;
}

bool ConnectionCycleCoordinatorModule::obdConnectAllowed() const {
    return state_ == CycleState::OBD_SCAN || state_ == CycleState::OBD_CONNECT;
}

bool ConnectionCycleCoordinatorModule::obdRetryAllowed(const uint32_t nowMs) const {
    // Auto-retry only makes sense after this cycle has actually attempted OBD.
    // A mid-session OBD re-enable restores WAIT_BOOT/IDLE in the OBD runtime,
    // but does not seed retry cadence until the next coordinator-owned attempt.
    if (!wasV1Connected_ || lastProxyClientConnected_) return false;
    const bool due = obdAttemptRecorded_ && hasElapsed(nowMs, lastObdAttemptMs_, obdRetryIntervalMs_);
    if (state_ == CycleState::OBD_SCAN && savedObdReturnWindow_) return previousObdPolling_ || due;
    return (state_ == CycleState::PROXY_OPEN || state_ == CycleState::STEADY) && due;
}

bool ConnectionCycleCoordinatorModule::proxyAdvertisingAllowed() const {
    return state_ == CycleState::PROXY_OPEN;
}

bool ConnectionCycleCoordinatorModule::proxyKeepConnectionAllowed() const {
    // Kept separate from proxyAdvertisingAllowed() so policy can let an
    // attached phone outlive passive advertising. Explicit Proxy / App mode
    // keeps PROXY_OPEN for the drive; passive proxy still times out.
    return state_ == CycleState::PROXY_OPEN;
}

ObdBleArbitrationRequest ConnectionCycleCoordinatorModule::arbitrationRequest(bool manualObdScanPending) const {
    if (manualObdScanPending) {
        return ObdBleArbitrationRequest::PREEMPT_PROXY_FOR_MANUAL_SCAN;
    }
    switch (state_) {
    case CycleState::V1_SETTLING:
    case CycleState::OBD_SCAN:
    case CycleState::OBD_CONNECT:
        return ObdBleArbitrationRequest::HOLD_PROXY_FOR_AUTO_OBD;
    default:
        return ObdBleArbitrationRequest::NONE;
    }
}

void ConnectionCycleCoordinatorModule::recordObdRetryAttempt(const uint32_t nowMs) {
    // A return-window attempt must not grant itself another early retry.
    pollingRetryInProgress_ = previousObdPolling_ && state_ == CycleState::STEADY;
    previousObdPolling_ = false;
    savedObdReturnWindow_ = false;
    lastObdAttemptMs_ = nowMs;
    obdAttemptRecorded_ = true;
}

void ConnectionCycleCoordinatorModule::updateTimingConfig(const CycleContext& ctx) {
    obdScanWindowMs_ = clampConnectionCycleObdScanWindowMsValue(
        ctx.obdScanWindowMs == 0 ? kConnectionCycleObdScanWindowMsDefault : static_cast<int64_t>(ctx.obdScanWindowMs));
    obdRetryIntervalMs_ = clampConnectionCycleObdRetryIntervalMsValue(
        ctx.obdRetryIntervalMs == 0 ? kConnectionCycleObdRetryIntervalMsDefault
                                    : static_cast<int64_t>(ctx.obdRetryIntervalMs));
    proxyOpenWindowMs_ = clampConnectionCycleProxyOpenWindowMsValue(ctx.proxyOpenWindowMs == 0
                                                                        ? kConnectionCycleProxyOpenWindowMsDefault
                                                                        : static_cast<int64_t>(ctx.proxyOpenWindowMs));
    v1SettleQuietMs_ = clampConnectionCycleV1SettleQuietMsValue(
        ctx.v1SettleQuietMs == 0 ? kConnectionCycleV1SettleQuietMsDefault : static_cast<int64_t>(ctx.v1SettleQuietMs));
    v1SettleFallbackMs_ = clampConnectionCycleV1SettleFallbackMsValue(
        ctx.v1SettleFallbackMs == 0 ? kConnectionCycleV1SettleFallbackMsDefault
                                    : static_cast<int64_t>(ctx.v1SettleFallbackMs));
    teardownAckTimeoutMs_ = clampConnectionCycleTeardownAckTimeoutMsValue(
        ctx.cycleTeardownAckTimeoutMs == 0 ? kConnectionCycleTeardownAckTimeoutMsDefault
                                           : static_cast<int64_t>(ctx.cycleTeardownAckTimeoutMs));
}

void ConnectionCycleCoordinatorModule::transitionTo(const CycleState newState, const uint32_t nowMs) {
    if (state_ == newState) {
        return;
    }

    state_ = newState;
    stateEnteredMs_ = nowMs;
    stateEnteredMsValid_ = true;
    totalTransitionCount_++;

    switch (newState) {
    case CycleState::V1_SETTLING:
        v1VerifyPushMatched_ = false;
        v1VerifyPushMatchedAtMs_ = 0;
        break;

    case CycleState::OBD_SCAN:
        // Reopening the window is not another attempted connection.
        if (savedObdReturnWindow_ && obdAttemptRecorded_) break;
        [[fallthrough]];
    case CycleState::OBD_CONNECT:
        lastObdAttemptMs_ = nowMs;
        obdAttemptRecorded_ = true;
        break;

    case CycleState::TEARDOWN:
        teardownStep_ = TeardownStep::WaitObdStop;
        teardownStepStartedMs_ = nowMs;
        break;

    default:
        if (newState != CycleState::TEARDOWN) {
            teardownStep_ = TeardownStep::Idle;
            teardownStepStartedMs_ = 0;
        }
        break;
    }
}

void ConnectionCycleCoordinatorModule::enterTeardown(const uint32_t nowMs, bool keepObdPolling) {
    v1VerifyPushMatched_ = false;
    v1VerifyPushMatchedAtMs_ = 0;
    transitionTo(CycleState::TEARDOWN, nowMs);
    lifecycle_->stopObdScan();
    if (keepObdPolling) {
        // Polling uses an established link. Retire discovery and the proxy
        // without making V1's return wait for the adapter to disconnect.
        teardownStep_ = TeardownStep::WaitObdScanStop;
    } else {
        lifecycle_->cancelObdConnect();
    }
}

void ConnectionCycleCoordinatorModule::updateTeardown(const uint32_t nowMs) {
    switch (teardownStep_) {
    case TeardownStep::Idle:
        transitionTo(CycleState::SCAN_V1, nowMs);
        return;

    case TeardownStep::WaitObdStop:
    case TeardownStep::WaitObdScanStop: {
        const bool obdScanStopped = lifecycle_->isObdScanStopped();
        const bool obdReady = teardownStep_ == TeardownStep::WaitObdScanStop || lifecycle_->isObdConnectIdle();
        if ((obdScanStopped && obdReady) || hasElapsed(nowMs, teardownStepStartedMs_, teardownAckTimeoutMs_)) {
            lifecycle_->stopProxyAdvertising();
            lifecycle_->disconnectProxyPhones();
            teardownStep_ = TeardownStep::WaitProxyStop;
            teardownStepStartedMs_ = nowMs;
        }
        return;
    }

    case TeardownStep::WaitProxyStop: {
        const bool proxyStopped = lifecycle_->isProxyFullyStopped();
        if (proxyStopped || hasElapsed(nowMs, teardownStepStartedMs_, teardownAckTimeoutMs_)) {
            teardownStep_ = TeardownStep::Idle;
            transitionTo(CycleState::SCAN_V1, nowMs);
        }
        return;
    }
    }
}
