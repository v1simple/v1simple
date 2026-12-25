#include "client_scan_grant.h"
#include "obd_runtime_module.h"
#include "scan_host_port.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>

#ifndef UNIT_TEST
extern "C" {
#include "nimble/nimble/host/include/host/ble_att.h"
#include "nimble/nimble/host/include/host/ble_hs.h"
#include "nimble/nimble/include/nimble/ble.h"
}
#endif

#include "../../psram_freertos_alloc.h"
#include "obd_elm327_parser.h"
#include "obd_scan_policy.h"
#include "obd_string_utils.h"

#ifndef UNIT_TEST
#include "ble_client.h"
#include "obd_ble_client.h"

// Forward declaration — defined in obd_runtime_transport.cpp (separate TU in production)
class ObdRuntimeModule;
class ObdBleClient;
bool ensureObdTransportRuntime(ObdBleClient* bleClient, ObdRuntimeModule* runtime);
#endif

using ObdStringUtils::commandDisplayLen;
using ObdStringUtils::copyString;
using ObdStringUtils::stringContainsCI;

void ObdRuntimeModule::resetForBegin() {
    savedBootConnect_ = false;
    state_ = ObdConnectionState::IDLE;
    stateEnteredMs_ = 0;
    stateEntryPending_ = false;
    lastProxyAdvertising_ = false;
    lastProxyClientConnected_ = false;
    lastObdRetryAllowed_ = true;
    rssi_ = 0;
    pendingRssi_ = 0;
    pendingAddrType_ = 0;
    savedAddrType_ = 0;
    connectAddrType_ = 0;
    manualCandidateAddrType_ = 0;
    manualCandidateAdapter_ = obd::Adapter::Unknown;
    pendingDeviceFound_ = false;
    scanRequested_ = false;
    manualScanPending_ = false;
    manualCandidateValid_ = false;
    connectTargetFromManualCandidate_ = false;
    preferWarmReconnect_ = false;
    warmInitPreferred_ = false;
    coldInitFallbackUsed_ = false;
    preferWriteWithResponse_ = false;
    writeModes_ = obd::WriteModes::Both;

    savedAddress_[0] = '\0';
    connectAddress_[0] = '\0';
    manualCandidateAddress_[0] = '\0';
    pendingAddress_[0] = '\0';

    connectQualificationFailures_ = 0;
    connectSuccesses_ = 0;
    connectFailures_ = 0;
    pollCount_ = 0;
    pollErrors_ = 0;
    staleSpeedCount_ = 0;
    consecutiveErrors_ = 0;
    backoffCycles_ = 0;
    v1WasConnectedAtEcuIdle_ = false;
    lastRssiMs_ = 0;
    bufferOverflowCount_ = 0;
    securityRepairs_ = 0;
    lastFailure_ = ObdFailureReason::NONE;
    bleDisconnectReason_ = 0;
    repairedBondAddress_[0] = '\0';

    clearBleEventQueue();
    clearBleResponseState();
    bleDisconnected_ = false;
    resetCommandState();
    nextTransportRequestId_ = 0;
    clearTransportRequest();
    readyTransportResult_ = {};
    transportDisconnectPending_ = false;
    transportDisconnectQueued_ = false;
    pendingDisconnectDeleteBond_ = false;
    pendingDisconnectFollowupDeleteBond_ = false;
    lastDisconnectSucceeded_ = false;
    pendingDisconnectRequestId_ = 0;
    pendingDisconnectAddress_[0] = '\0';
    pendingDisconnectAddrType_ = 0;
    clearSpeedState();
    resetPollingSchedule(0);
    initIndex_ = 0;

#ifdef UNIT_TEST
    testBleConnected_ = false;
    testStartScanCalls_ = 0;
    testConnectCalls_ = 0;
    testDiscoverCalls_ = 0;
    testDisconnectCalls_ = 0;
    testLastCommand_[0] = '\0';
    testLastWriteWithResponse_ = true;
    testDeferNextTransportResult_ = false;
#endif
}

void ObdRuntimeModule::begin(ObdBleClient* bleClient, bool enabled, const char* savedAddress, uint8_t savedAddrType,
                             int8_t minRssi) {
    bleClient_ = bleClient;
    enabled_ = enabled;
    resetForBegin();
    setMinRssi(minRssi);

    setSavedAddressFromBuffer(savedAddress);
    savedAddrType_ = savedAddrType;

    if (!enabled_) {
        return;
    }

    // An unpaired unit needs neither a NimBLE client slot nor the 8 KiB
    // transport task. Enable/manual-scan paths provision them when needed.
    if (savedAddress_[0] != '\0') {
        ensureRuntimeResources();
        savedBootConnect_ = true;
        state_ = ObdConnectionState::WAIT_BOOT;
    }
}

// Idempotently provision one NimBLE client slot and the transport task/queues
// (8 KiB internal stack, 20 ms wake interval).
void ObdRuntimeModule::ensureRuntimeResources() {
#ifndef UNIT_TEST
    if (bleClient_) {
        bleClient_->init(this);
    }
    (void)ensureObdTransportRuntime(bleClient_, this);
#endif
}

void ObdRuntimeModule::clearBleEventQueue() {
    taskENTER_CRITICAL(&bleEventQueueMux_);
    bleEventQueueHead_ = 0;
    bleEventQueueCount_ = 0;
    bleEventQueueLostData_ = false;
    taskEXIT_CRITICAL(&bleEventQueueMux_);
}

void ObdRuntimeModule::resetInitState(bool preferWarmInit) {
    initIndex_ = 0;
    warmInitPreferred_ = preferWarmInit;
    coldInitFallbackUsed_ = false;
    resetCommandState();
    clearBleResponseState();
}

void ObdRuntimeModule::setEnabled(bool enabled) {
    if (enabled_ == enabled)
        return;
    enabled_ = enabled;

    if (!enabled_) {
        stopBleScan();
        disconnectBle();
        clearBleEventQueue();
        scanRequested_ = false;
        clearManualScanState();
        pendingDeviceFound_ = false;
        pendingAddress_[0] = '\0';
        clearBleResponseState();
        resetCommandState();
        clearTransportRequest();
        readyTransportResult_ = {};
        bleDisconnected_ = false;
        clearSpeedState();
        savedBootConnect_ = false;
        state_ = ObdConnectionState::IDLE;
        stateEnteredMs_ = 0;
        stateEntryPending_ = false;
        return;
    }

    // begin() no longer provisions when OBD boots disabled, so the enable path
    // must do it here or connect() would fail forever on a null pClient_.
    ensureRuntimeResources();

    clearSpeedState();
    connectQualificationFailures_ = 0;
    resetPollingSchedule(0);
    clearBleEventQueue();
    clearBleResponseState();
    resetCommandState();
    bleDisconnected_ = false;
    clearManualScanState();
    // Re-enabling restores the runtime to its boot admission state only.
    // Coordinator-owned auto OBD admission still waits for the next V1 cycle
    // or an explicit manual scan rather than forcing a mid-cycle reopen here.
    state_ = (savedAddress_[0] != '\0') ? ObdConnectionState::WAIT_BOOT : ObdConnectionState::IDLE;
    stateEnteredMs_ = 0;
    stateEntryPending_ = false;
}

void ObdRuntimeModule::setMinRssi(int8_t minRssi) {
    if (minRssi < -100)
        minRssi = -100;
    if (minRssi > -40)
        minRssi = -40;
    minRssi_ = minRssi;
}

void ObdRuntimeModule::handlePollingResponse(uint32_t nowMs) {
    if (!activeCommand_.active) {
        return;
    }

    const ObdCommandKind kind = activeCommand_.kind;
    const bool responseOverflowed = bleOverflowed_;
    bool handled = false;

    if (responseOverflowed) {
        bufferOverflowCount_++;
        handled = false;
    } else {
        switch (kind) {
        case ObdCommandKind::SPEED:
            handled = handleSpeedResponse(nowMs);
            break;
        default:
            handled = false;
            break;
        }
    }

    clearBleResponseState();
    const bool completedWriteWithResponse = activeCommand_.writeWithResponse;
    completeActiveCommand();

    if (handled) {
        preferWriteWithResponse_ = completedWriteWithResponse;
        return;
    }

    // The response reset clears bleOverflowed_. Its lifetime counter is only
    // diagnostic: old overflows must not change this command's recovery policy.
    handlePollingError(nowMs, false,
                       responseOverflowed ? ObdFailureReason::BUFFER_OVERFLOW : ObdFailureReason::COMMAND_RESPONSE);
}

bool ObdRuntimeModule::reconcileProxyOwnership(uint32_t nowMs, bool proxyClientConnected) {
    if (!proxyClientConnected) {
        return false;
    }

    if (state_ == ObdConnectionState::IDLE && manualScanPending_ && scanRequested_) {
        // This gesture requested the phone's departure. Keep its intent until
        // the link has actually gone, while retiring any late unowned OBD link.
        if (isBleConnected()) disconnectBle();
        return true;
    }
    stopBleScan();
    scanRequested_ = false;
    pendingDeviceFound_ = false;
    pendingAddress_[0] = '\0';
    if (manualScanPending_) {
        clearManualScanState();
    }
    if (isBleConnected() || state_ != ObdConnectionState::IDLE) {
        disconnectBle();
        clearBleEventQueue();
        clearBleResponseState();
        resetCommandState();
        clearTransportRequest();
        readyTransportResult_ = {};
        bleDisconnected_ = false;
        clearSpeedState();
        transitionTo(ObdConnectionState::IDLE, nowMs);
    }
    return true;
}

void ObdRuntimeModule::updateConnecting(uint32_t nowMs, bool justEntered) {
    // The previous link's disconnect fence has drained. Until dispatch
    // there is no new CONNECT whose failure this callback could describe.
    if (justEntered) bleDisconnected_ = false;
    if (bleDisconnected_) {
        handleConnectFailure(nowMs, ObdFailureReason::CONNECT_START, bleDisconnectReason_);
        return;
    }

    ObdTransportResult transportResult{};
    if (takeTransportResult(ObdTransportOp::CONNECT, transportResult) &&
        (!transportResult.success || transportResult.timedOut)) {
        handleConnectFailure(nowMs, transportResult.timedOut ? ObdFailureReason::CONNECT_TIMEOUT
                                                             : ObdFailureReason::CONNECT_START);
        return;
    }

    const uint32_t elapsed = nowMs - stateEnteredMs_;
    const uint32_t deadline = savedBootConnect_ ? obd::BOOT_CONNECT_TIMEOUT_MS : obd::CONNECT_TIMEOUT_MS;
    if (justEntered) {
        // Waiting for the radio must not consume the extra time reserved for a live BLE attempt.
        if (savedBootConnect_ && elapsed >= obd::CONNECT_TIMEOUT_MS) {
            handleConnectFailure(nowMs, ObdFailureReason::CONNECT_START);
            return;
        }
        bleDisconnectReason_ = 0;
#if !defined(UNIT_TEST) || defined(V1_LINKED_TEST_OBD_BLE_CLIENT)
        const auto ready=obdClientGrant().prepare(connectGrant_,RadioOwner::ObdDirect,connectAddress_[0]?connectAddress_:savedAddress_,connectAddress_[0]?connectAddrType_:savedAddrType_);
        obdClientGrant().pump();
        if (ready!=ClientScanGrant::Ready::Yes) {
            if (ready == ClientScanGrant::Ready::Waiting && elapsed < obd::CONNECT_TIMEOUT_MS)
                stateEntryPending_=true;
            else handleConnectFailure(nowMs,ObdFailureReason::CONNECT_START);
            return;
        }
#endif
        const bool preferCachedAttributes = preferWarmReconnect_ && savedAddress_[0] != '\0';
        const uint32_t timeoutMs = savedBootConnect_ ? deadline - elapsed : obd::CONNECT_TIMEOUT_MS;
        if (!beginTransportRequest(ObdTransportOp::CONNECT, nowMs, timeoutMs, nullptr, false,
                                   preferCachedAttributes)) {
            handleConnectFailure(nowMs, ObdFailureReason::CONNECT_START);
            return;
        }
    }

    if (isBleConnected()) {
        connectSuccesses_++;
        if (pendingTransportOp_ == ObdTransportOp::CONNECT || readyTransportResult_.op == ObdTransportOp::CONNECT) {
            clearTransportRequest();
            readyTransportResult_ = {};
        }
        transitionTo(ObdConnectionState::DISCOVERING, nowMs);
        return;
    }

    // A stalled transport worker still has the ordinary five-second bound.
    if (elapsed >= deadline || (transportRequestActive_ && elapsed >= obd::CONNECT_TIMEOUT_MS)) {
        clearTransportRequest();
        readyTransportResult_ = {};
        disconnectBle();
        handleConnectFailure(nowMs, ObdFailureReason::CONNECT_TIMEOUT);
    }
}

void ObdRuntimeModule::updateDiscovering(uint32_t nowMs) {
    auto handleDiscoveryDisconnect = [&](const char* context, const char* phase) {
#ifndef UNIT_TEST
        Serial.printf("[OBD] lost connection %s discovery (ble reason=%d %s)\n", phase, bleDisconnectReason_,
                      bleReasonName(bleDisconnectReason_));
#endif
        bleDisconnected_ = false;
        if (autoHealBondIfAllowed(nowMs, context)) {
            return;
        }
        if (manualScanPending_) {
            clearManualScanState();
            transitionTo(ObdConnectionState::IDLE, nowMs);
            return;
        }
        transitionTo(ObdConnectionState::DISCONNECTED, nowMs);
    };

    // A known profile mismatch cannot be repaired by deleting a bond, even
    // when the peer also disconnected before this update.
    if (bleDisconnected_ && !readyTransportResult_.profileMismatch) {
        handleDiscoveryDisconnect("discovering_disconnect", "during");
        return;
    }
    if ((nowMs - stateEnteredMs_) < obd::POST_CONNECT_SETTLE_MS) {
        return;
    }

    ObdTransportResult transportResult{};
    if (takeTransportResult(ObdTransportOp::DISCOVER, transportResult)) {
        if (!transportResult.success || transportResult.timedOut) {
            disconnectBle();
            handleConnectFailure(nowMs, transportResult.profileMismatch ? ObdFailureReason::PROFILE_MISMATCH
                                                                         : ObdFailureReason::DISCOVERY);
            return;
        }
        if (bleDisconnected_) {
            handleDiscoveryDisconnect("post_discover_disconnect", "after");
            return;
        }
        writeModes_ = transportResult.writeModes;
        if (writeModes_ != obd::WriteModes::Both) {
            preferWriteWithResponse_ = writeModes_ == obd::WriteModes::WithResponse;
        }
        if (!beginTransportRequest(ObdTransportOp::SUBSCRIBE, nowMs, obd::CONNECT_TIMEOUT_MS)) {
            disconnectBle();
            handleConnectFailure(nowMs, ObdFailureReason::SUBSCRIBE);
        }
        return;
    }
    if (takeTransportResult(ObdTransportOp::SUBSCRIBE, transportResult)) {
        if (!transportResult.success || transportResult.timedOut) {
            disconnectBle();
            handleConnectFailure(nowMs, ObdFailureReason::SUBSCRIBE);
            return;
        }
        // A live link can still repeatedly fail profile discovery or subscription.
        connectQualificationFailures_ = 0;
        resetInitState(preferWarmReconnect_);
        preferWarmReconnect_ = true;
        transitionTo(ObdConnectionState::AT_INIT, nowMs);
        return;
    }
    if (!transportRequestActive_ && !readyTransportResult_.ready &&
        !beginTransportRequest(ObdTransportOp::DISCOVER, nowMs, obd::CONNECT_TIMEOUT_MS)) {
        disconnectBle();
        handleConnectFailure(nowMs, ObdFailureReason::DISCOVERY);
    }
}

void ObdRuntimeModule::updateDisconnected(uint32_t nowMs, bool justEntered, bool bleScanIdle,
                                          bool v1ConnectInProgress, bool obdScanAllowed, bool obdRetryAllowed) {
    const bool unownedLinkConnected = isBleConnected();
    if (justEntered) {
        clearBleResponseState();
        resetCommandState();
        disconnectBle();
    } else if (unownedLinkConnected) {
        disconnectBle();
    }
    if (unownedLinkConnected) {
        return;
    }
    if (scanRequested_ && (manualScanPending_ || obdScanAllowed) && bleScanIdle && !v1ConnectInProgress) {
        if (startBleScan()) {
            scanRequested_ = false;
            transitionTo(ObdConnectionState::SCANNING, nowMs);
            return;
        }
#if !defined(UNIT_TEST) || defined(V1_LINKED_TEST_OBD_BLE_CLIENT)
        if (bleClient_ && bleClient_->scanPending()) return;
#endif
    }
    if (obdRetryAllowed || connectTargetFromManualCandidate_) {
        if (connectTargetFromManualCandidate_ && manualCandidateValid_) {
            // Recovery still belongs to this pairing attempt. A saved adapter
            // cannot qualify the replacement candidate on its behalf.
            setConnectTarget(manualCandidateAddress_, manualCandidateAddrType_, true);
            transitionTo(ObdConnectionState::CONNECTING, nowMs);
        } else if (savedAddress_[0] != '\0') {
            setConnectTargetFromSaved();
            transitionTo(ObdConnectionState::CONNECTING, nowMs);
        } else if (connectAddress_[0] != '\0') {
            transitionTo(ObdConnectionState::CONNECTING, nowMs);
        } else {
            transitionTo(ObdConnectionState::IDLE, nowMs);
        }
    }
}

void ObdRuntimeModule::update(uint32_t nowMs, const ObdBleContext& bootReadyContext) {
    obdClientGrant().pump();
    discoveryHost().pumpFromLoop();
#if !defined(UNIT_TEST) || defined(V1_LINKED_TEST_OBD_BLE_CLIENT)
    if (bleClient_ && bleClient_->scanOutcome()==ScanCommands::Result::Started) {
        const bool admitted=enabled_ && scanRequested_ && (manualScanPending_ || bootReadyContext.obdScanAllowed) &&
            !bootReadyContext.v1ConnectInProgress && !bootReadyContext.proxyClientConnected &&
            !(manualScanPending_ && bootReadyContext.proxyAdvertising) && !transportDisconnectPending_ &&
            (state_==ObdConnectionState::IDLE || state_==ObdConnectionState::DISCONNECTED);
        if (admitted) {
            setScanAttempt(bleClient_->scanCommands_.attempt());
            scanRequested_=false;
            transitionTo(ObdConnectionState::SCANNING,nowMs);
        } else {
            setScanAttempt(0);
            bleClient_->stopScan();
        }
    }
#endif
    // Disconnect acknowledgements must drain even while OBD is disabled;
    // otherwise re-enabling could inherit a permanently closed transport gate.
    pumpTransportResults();
    if (!enabled_) {
        // Qualification/proxy teardown can disable the runtime immediately
        // after cancellation. Reject a connection that surfaces afterward;
        // disabled IDLE/DISCONNECTED states cannot own a physical link.
        if (!transportDisconnectPending_ &&
            (state_ == ObdConnectionState::IDLE || state_ == ObdConnectionState::DISCONNECTED) && isBleConnected()) {
            disconnectBle();
        }
        return;
    }

    drainBleEventQueue();

    if (pendingTransportTimedOut(nowMs)) {
        pendingTransportTimedOut_ = true;
    }
    const bool bootReady = bootReadyContext.bootReady;
    const bool v1Connected = bootReadyContext.v1Connected;
    const bool bleScanIdle = bootReadyContext.bleScanIdle;
    const bool proxyAdvertising = bootReadyContext.proxyAdvertising;
    const bool proxyClientConnected = bootReadyContext.proxyClientConnected;
    const bool v1ConnectInProgress = bootReadyContext.v1ConnectInProgress;
    const bool obdScanAllowed = bootReadyContext.obdScanAllowed;
    const bool obdConnectAllowed = bootReadyContext.obdConnectAllowed;
    const bool obdRetryAllowed = bootReadyContext.obdRetryAllowed;
    lastProxyAdvertising_ = proxyAdvertising;
    lastProxyClientConnected_ = proxyClientConnected;
    lastObdRetryAllowed_ = obdRetryAllowed;

    // The priority disconnect is a transport fence. Do not start a scan,
    // reconnect, or another GATT operation until its acknowledgement drains.
    if (transportDisconnectPending_) {
        return;
    }

    const bool justEntered = stateEntryPending_;
    stateEntryPending_ = false;

    if (reconcileProxyOwnership(nowMs, proxyClientConnected)) {
        // Proxy/app mode is the authority: the phone app owns low-speed
        // muting policy, and the BLE radio must not carry V1 + proxy +
        // OBD simultaneously. Drop any OBD scan/connect/poll work immediately
        // and stay idle until proxy disconnects.
        return;
    }

    switch (state_) {
    case ObdConnectionState::IDLE:
        // Cancellation can win the state-machine race while an in-flight
        // transport connect still becomes established. IDLE has no session
        // that can own such a link, so reconcile it before admitting scans.
        if (isBleConnected()) {
            disconnectBle();
            break;
        }
        if (manualScanPending_ && proxyAdvertising) {
            break;
        }
        if (scanRequested_ && (manualScanPending_ || obdScanAllowed) && bleScanIdle && !v1ConnectInProgress) {
            if (startBleScan()) {
                scanRequested_ = false;
                transitionTo(ObdConnectionState::SCANNING, nowMs);
            }
        }
        break;

    case ObdConnectionState::WAIT_BOOT: {
        if (!bootReady) {
            break;
        }
        if (!obdConnectAllowed) {
            break;
        }

        setConnectTargetFromSaved();
        transitionTo(ObdConnectionState::CONNECTING, nowMs);
        break;
    }

    case ObdConnectionState::SCANNING: {
        if (pendingDeviceFound_) {
            pendingDeviceFound_ = false;
            rssi_ = pendingRssi_;
            connectQualificationFailures_ = 0;
            preferWarmReconnect_ = false;
            if (manualScanPending_) {
                preferWriteWithResponse_ = false;
                copyString(manualCandidateAddress_, sizeof(manualCandidateAddress_), pendingAddress_);
                manualCandidateAddrType_ = pendingAddrType_;
                manualCandidateValid_ = true;
                setConnectTarget(manualCandidateAddress_, manualCandidateAddrType_, true);
            } else {
                setSavedAddressFromBuffer(pendingAddress_);
                savedAddrType_ = pendingAddrType_;
                setConnectTargetFromSaved();
            }
            connectGrant_=foundGrant_; foundGrant_={};
            transitionTo(ObdConnectionState::CONNECTING, nowMs);
            break;
        }
        if ((nowMs - stateEnteredMs_) >= obd::SCAN_DURATION_MS) {
            if (manualScanPending_) {
                clearManualScanState();
            }
            transitionTo(ObdConnectionState::IDLE, nowMs);
        }
        break;
    }

    case ObdConnectionState::CONNECTING:
        updateConnecting(nowMs, justEntered);
        break;

    case ObdConnectionState::SECURING:
        // Reserved state value; connections proceed directly to DISCOVERING.
        break;

    case ObdConnectionState::DISCOVERING:
        updateDiscovering(nowMs);
        break;

    case ObdConnectionState::AT_INIT:
        updateAtInit(nowMs);
        break;

    case ObdConnectionState::POLLING:
    case ObdConnectionState::ERROR_BACKOFF:
        // Even during backoff, retire the last speed and
        // hand retries back to the coordinator as soon as the callback drains.
        if (state_ == ObdConnectionState::POLLING || bleDisconnected_) {
            updatePolling(nowMs);
            break;
        }
        if ((nowMs - stateEnteredMs_) >= obd::ERROR_PAUSE_MS) {
            if (shouldDisconnectAfterPollingError(lastFailure_) &&
                consecutiveErrors_ >= obd::ERRORS_BEFORE_DISCONNECT) {
                disconnectBle();
                transitionTo(ObdConnectionState::DISCONNECTED, nowMs);
            } else {
                backoffCycles_++;
                if (!shouldDisconnectAfterPollingError(lastFailure_)) {
                    consecutiveErrors_ = 0;
                }
                if (backoffCycles_ >= obd::ECU_IDLE_BACKOFF_THRESHOLD) {
                    v1WasConnectedAtEcuIdle_ = v1Connected;
                    disconnectBle();
                    clearSpeedState();
                    transitionTo(ObdConnectionState::ECU_IDLE, nowMs);
                } else {
                    transitionTo(ObdConnectionState::POLLING, nowMs);
                }
            }
        }
        break;

    case ObdConnectionState::DISCONNECTED: {
        const bool retry = obdRetryAllowed && bootReady && v1Connected && bleScanIdle &&
                           !v1ConnectInProgress && !manualScanPending_ && !scanRequested_;
        updateDisconnected(nowMs, justEntered, bleScanIdle, v1ConnectInProgress, obdScanAllowed, retry);
        break;
    }

    case ObdConnectionState::ECU_IDLE:
        if (justEntered) {
            clearBleResponseState();
            resetCommandState();
        }

        // Resume path 1: V1 reconnected (was disconnected when we entered ECU_IDLE)
        if (!v1WasConnectedAtEcuIdle_ && v1Connected) {
            backoffCycles_ = 0;
            transitionTo(ObdConnectionState::WAIT_BOOT, nowMs);
            break;
        }

        // Retry cadence is now coordinator-owned. Re-enter connect only when allowed.
        if (obdRetryAllowed) {
            if (savedAddress_[0] != '\0') {
                setConnectTargetFromSaved();
                preferWarmReconnect_ = true;
                transitionTo(ObdConnectionState::CONNECTING, nowMs);
            }
        }
        break;
    }
}

ObdRuntimeStatus ObdRuntimeModule::snapshot(uint32_t nowMs) const {
#ifndef UNIT_TEST
    // Guard against calls before begin() — bleClient_ is still nullptr and
    // the helper methods (isBleConnected, etc.) would dereference it.
    if (!bleClient_)
        return ObdRuntimeStatus{};
#endif

    ObdRuntimeStatus status;
    status.enabled = enabled_;
    status.state = state_;
    const bool linkConnected = isBleConnected();
    status.connected = linkConnected || state_ == ObdConnectionState::DISCOVERING ||
                       state_ == ObdConnectionState::AT_INIT || state_ == ObdConnectionState::POLLING ||
                       state_ == ObdConnectionState::ERROR_BACKOFF;
    status.encrypted = isBleEncrypted();
    status.bonded = isBleBonded();
    status.speedValid = isSpeedFresh(nowMs);
    status.speedMph = speedMph_;
    status.speedSampleTsMs = speedSampleTsMs_;
    status.speedAgeMs = status.speedValid ? (nowMs - speedSampleTsMs_) : UINT32_MAX;
    status.rssi = rssi_;
    status.connectSuccesses = connectSuccesses_;
    status.connectFailures = connectFailures_;
    status.securityRepairs = securityRepairs_;
    status.scanInProgress = (state_ == ObdConnectionState::SCANNING);
    status.manualScanPending = manualScanPending_;
    status.savedAddressValid = savedAddress_[0] != '\0';
    status.pollingLinkEstablished = state_ == ObdConnectionState::POLLING && linkConnected &&
                                   enabled_ && status.savedAddressValid && !manualScanPending_ &&
                                   !bleDisconnected_ && !transportDisconnectPending_;
    status.pollCount = pollCount_;
    status.pollErrors = pollErrors_;
    status.staleSpeedCount = staleSpeedCount_;
    status.bufferOverflows = bufferOverflowCount_;
    status.lastFailure = lastFailure_;
    status.commandInFlight = activeCommand_.active ? activeCommand_.kind : ObdCommandKind::NONE;
    return status;
}

bool ObdRuntimeModule::getFreshSpeed(uint32_t nowMs, float& speedMphOut, uint32_t& tsMsOut) const {
    if (!isSpeedFresh(nowMs))
        return false;
    speedMphOut = speedMph_;
    tsMsOut = speedSampleTsMs_;
    return true;
}

void ObdRuntimeModule::stopActiveScan() {
    stopBleScan();
    scanRequested_ = false;
    pendingDeviceFound_ = false;
    pendingAddress_[0] = '\0';
    if (manualScanPending_) {
        clearManualScanState();
    }

    if (state_ == ObdConnectionState::SCANNING) {
        clearTransportRequest();
        readyTransportResult_ = {};
        bleDisconnected_ = false;
        transitionTo(ObdConnectionState::IDLE, static_cast<uint32_t>(millis()));
    }
}

bool ObdRuntimeModule::requestManualPairScan(uint32_t nowMs) {
    if (!enabled_ || isBleConnected() || manualScanPending_ || scanRequested_ ||
        state_ == ObdConnectionState::SCANNING) {
        return false;
    }

    // Manual scanning must also provision units that booted unpaired.
    ensureRuntimeResources();

    stopBleScan();
    disconnectBle();
    clearBleEventQueue();
    clearBleResponseState();
    resetCommandState();
    clearTransportRequest();
    readyTransportResult_ = {};
    bleDisconnected_ = false;
    pendingDeviceFound_ = false;
    pendingAddress_[0] = '\0';
    connectQualificationFailures_ = 0;
    clearManualScanState();
    manualScanPending_ = true;
    scanRequested_ = true;
    savedBootConnect_ = false;
    state_ = ObdConnectionState::IDLE;
    stateEnteredMs_ = nowMs;
    stateEntryPending_ = false;
    return true;
}

void ObdRuntimeModule::cancelPendingConnect() {
    const bool connectStateActive = state_ == ObdConnectionState::CONNECTING ||
                                    state_ == ObdConnectionState::DISCOVERING || state_ == ObdConnectionState::AT_INIT;
    const bool connectTransportActive =
        transportRequestActive_ &&
        (pendingTransportOp_ == ObdTransportOp::CONNECT || pendingTransportOp_ == ObdTransportOp::DISCOVER ||
         pendingTransportOp_ == ObdTransportOp::SUBSCRIBE);
    if (!connectStateActive && !connectTransportActive && !isBleConnected()) {
        return;
    }

    disconnectBle();
    clearBleEventQueue();
    clearBleResponseState();
    resetCommandState();
    clearTransportRequest();
    readyTransportResult_ = {};
    bleDisconnected_ = false;
    if (manualScanPending_) {
        clearManualScanState();
    }
    // Cancellation relinquishes the link, not the saved adapter. Keep automatic
    // recovery possible once the coordinator admits another attempt. Unqualified
    // pairing candidates must not be retried after cancellation.
    clearSpeedState();
    transitionTo(enabled_ && savedAddress_[0] != '\0' ? ObdConnectionState::DISCONNECTED
                                                   : ObdConnectionState::IDLE,
                 static_cast<uint32_t>(millis()));
}

bool ObdRuntimeModule::isScanStopped() const {
    return state_ != ObdConnectionState::SCANNING && !scanRequested_ && !pendingDeviceFound_;
}

bool ObdRuntimeModule::isConnectIdle() const {
    const bool connectStateActive = state_ == ObdConnectionState::CONNECTING ||
                                    state_ == ObdConnectionState::DISCOVERING || state_ == ObdConnectionState::AT_INIT;
    const bool connectTransportActive =
        transportRequestActive_ &&
        (pendingTransportOp_ == ObdTransportOp::CONNECT || pendingTransportOp_ == ObdTransportOp::DISCOVER ||
         pendingTransportOp_ == ObdTransportOp::SUBSCRIBE);
    return !connectStateActive && !connectTransportActive && !transportDisconnectPending_ && !isBleConnected();
}

void ObdRuntimeModule::forgetDevice() {
    stopBleScan();
    disconnectBle(true);
    clearBleEventQueue();
    setSavedAddressFromBuffer("");
    pendingAddress_[0] = '\0';
    pendingDeviceFound_ = false;
    scanRequested_ = false;
    clearManualScanState();
    connectQualificationFailures_ = 0;
    clearSpeedState();
    clearBleResponseState();
    resetCommandState();
    bleDisconnected_ = false;
    repairedBondAddress_[0] = '\0';
    savedBootConnect_ = false;
    state_ = ObdConnectionState::IDLE;
    stateEnteredMs_ = 0;
    stateEntryPending_ = false;
}
