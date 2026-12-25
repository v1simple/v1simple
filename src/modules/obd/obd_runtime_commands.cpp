// ELM327 command/retry lifecycle, response validation and speed polling.
// Drains bleBuf_ populated by transport events; publishes speed through the
// runtime snapshot/getFreshSpeed API.

#include "obd_runtime_module.h"

#include <cctype>
#include <cstring>

#ifndef UNIT_TEST
#include <Arduino.h>
#endif

#include "obd_elm327_parser.h"
#include "obd_scan_policy.h"
#include "obd_string_utils.h"

// FILE-SCOPE HELPERS — string utilities for command parsing

using ObdStringUtils::copyString;
using ObdStringUtils::stringContainsCI;

// SPEED STATE RESET — clear speed polling state on transition

void ObdRuntimeModule::clearSpeedState() {
    speedMph_ = 0.0f;
    speedSampleTsMs_ = 0;
    speedValid_ = false;
}

void ObdRuntimeModule::resetPollingSchedule(uint32_t nowMs) {
    nextSpeedDueMs_ = nowMs;
}

void ObdRuntimeModule::resetCommandState() {
    activeCommand_ = ActiveObdCommand{};
}

// RESPONSE VALIDATION — parse + interpret AT/speed responses

bool ObdRuntimeModule::validateAtResponse(const char* command, const char* response, size_t len) const {
    if (!command || !response || len == 0) {
        return false;
    }

    if (strncmp(command, "0100", 4) == 0) {
        return validateSimpleResponse(0x41, 0x00, response, len);
    }
    if (strncmp(command, "ATZ", 3) == 0 || strncmp(command, "ATI", 3) == 0) {
        return stringContainsCI(response, "OBDLINK") || stringContainsCI(response, "STN") ||
               stringContainsCI(response, "ELM327");
    }
    return stringContainsCI(response, "OK");
}

bool ObdRuntimeModule::validateSimpleResponse(uint8_t expectedService, uint8_t expectedPid, const char* response,
                                              size_t len) const {
    Elm327ParseResult result = parseElm327Response(response, len);
    return result.valid && result.service == expectedService && result.pid == expectedPid;
}

// COMMAND LIFECYCLE — start/retry/complete command sequence

bool ObdRuntimeModule::startCommand(ObdCommandKind kind, const char* tx, uint32_t timeoutMs, uint8_t retries,
                                    uint32_t nowMs) {
    if (!tx || tx[0] == '\0') {
        return false;
    }

    clearBleResponseState();
    activeCommand_ = ActiveObdCommand{};
    activeCommand_.active = true;
    activeCommand_.kind = kind;
    activeCommand_.timeoutMs = timeoutMs;
    activeCommand_.retriesRemaining = retries;
    activeCommand_.writeWithResponse = preferWriteWithResponse_;
    activeCommand_.alternateWriteModeTried = false;
    copyString(activeCommand_.tx, sizeof(activeCommand_.tx), tx);

    activeCommand_.writeResultPending = true;
    if (!beginTransportRequest(ObdTransportOp::WRITE, nowMs, 0, activeCommand_.tx, activeCommand_.writeWithResponse)) {
        resetCommandState();
        return false;
    }
    return true;
}

bool ObdRuntimeModule::retryActiveCommand(uint32_t nowMs) {
    if (!activeCommand_.active || activeCommand_.retriesRemaining == 0) {
        return false;
    }

    activeCommand_.retriesRemaining--;
    clearBleResponseState();
    activeCommand_.writeResultPending = true;
    if (!beginTransportRequest(ObdTransportOp::WRITE, nowMs, 0, activeCommand_.tx, activeCommand_.writeWithResponse)) {
        return false;
    }
    return true;
}

bool ObdRuntimeModule::retryActiveCommandWithAlternateWriteMode(uint32_t nowMs) {
    if (writeModes_ != obd::WriteModes::Both || !activeCommand_.active ||
        activeCommand_.retriesRemaining == 0 || activeCommand_.alternateWriteModeTried) {
        return false;
    }

    activeCommand_.retriesRemaining--;
    activeCommand_.alternateWriteModeTried = true;
    activeCommand_.writeWithResponse = !activeCommand_.writeWithResponse;
    clearBleResponseState();
    activeCommand_.writeResultPending = true;
    if (!beginTransportRequest(ObdTransportOp::WRITE, nowMs, 0, activeCommand_.tx, activeCommand_.writeWithResponse)) {
        return false;
    }
    return true;
}

void ObdRuntimeModule::completeActiveCommand() {
    resetCommandState();
}

// RESPONSE HANDLERS — handleAtInitResponse + handleSpeedResponse

void ObdRuntimeModule::handleAtInitResponse(uint32_t nowMs) {
    if (!activeCommand_.active) {
        return;
    }
    const bool valid = !bleOverflowed_ && validateAtResponse(activeCommand_.tx, bleBuf_, bleBufLen_);
    clearBleResponseState();

    if (valid) {
        preferWriteWithResponse_ = activeCommand_.writeWithResponse;
        completeActiveCommand();
        initIndex_++;
        return;
    }

    // 0100 (supported PIDs) fails when the vehicle isn't running. Main
    // explicitly treats this as non-fatal: "vehicle might just be off".
    // Skip and proceed to polling so AT commands still work for voltage, etc.
    if (activeCommand_.kind == ObdCommandKind::SANITY) {
#ifndef UNIT_TEST
        Serial.println("[OBD] sanity 0100 failed (vehicle may be off) - skipping");
#endif
        completeActiveCommand();
        initIndex_++;
        return;
    }

    if (retryActiveCommand(nowMs)) {
        return;
    }

    if (warmInitPreferred_ && !coldInitFallbackUsed_) {
        coldInitFallbackUsed_ = true;
        resetInitState(false);
        return;
    }

    disconnectBle();
    handleConnectFailure(nowMs, ObdFailureReason::INIT_RESPONSE);
}

bool ObdRuntimeModule::handleSpeedResponse(uint32_t nowMs) {
    const uint32_t sampleMs = bleSpeedPayloadTimed_ ? bleSpeedPayloadMs_ : bleResponseReceivedMs_;
    if (static_cast<uint32_t>(nowMs - sampleMs) > obd::SPEED_MAX_AGE_MS) {
        return false;
    }
    Elm327ParseResult result = parseElm327Response(bleBuf_, bleBufLen_);
    if (!result.valid || result.service != 0x41 || result.pid != 0x0D) {
        return false;
    }

    const float kmh = decodeSpeedKmh(result);
    if (kmh < 0.0f) {
        return false;
    }

    speedMph_ = kmhToMph(kmh);
    speedSampleTsMs_ = sampleMs;
    speedValid_ = true;
    consecutiveErrors_ = 0;
    backoffCycles_ = 0;
    pollCount_++;
    nextSpeedDueMs_ = nowMs + obd::POLL_INTERVAL_MS;
    return true;
}

// SPEED POLLING — scheduling and freshness checks

bool ObdRuntimeModule::isSpeedFresh(uint32_t nowMs) const {
    return speedValid_ && (nowMs - speedSampleTsMs_) <= obd::SPEED_MAX_AGE_MS;
}

bool ObdRuntimeModule::speedDue(uint32_t nowMs) const {
    // Polling entry schedules the first request. Zero is a real deadline at rollover.
    return static_cast<int32_t>(nowMs - nextSpeedDueMs_) >= 0;
}

bool ObdRuntimeModule::startSpeedCommand(uint32_t nowMs) {
    // RSSI shares the transport worker. Keep the poll due until that request
    // and its result are consumed; waiting for admission is not a write error.
    if (transportRequestActive_ || transportDisconnectPending_ || readyTransportResult_.ready) {
        return false;
    }
    if (!startCommand(ObdCommandKind::SPEED, obd::SPEED_POLL_CMD,
                      obd::POLL_TIMEOUT_MS, obd::POLL_COMMAND_RETRIES, nowMs)) {
        handlePollingError(nowMs, false, ObdFailureReason::WRITE);
        return false;
    }
    nextSpeedDueMs_ = nowMs + obd::POLL_INTERVAL_MS;
    return true;
}

bool ObdRuntimeModule::sendNextPollingCommand(uint32_t nowMs) {
    return speedDue(nowMs) ? startSpeedCommand(nowMs) : false;
}

// Failure Classification & Recovery

namespace {

#ifndef OBD_FAILURE_REASON_NAME_DEFINED
#define OBD_FAILURE_REASON_NAME_DEFINED
const char* obdFailureReasonName(ObdFailureReason reason) {
    switch (reason) {
    case ObdFailureReason::NONE:
        return "NONE";
    case ObdFailureReason::CONNECT_START:
        return "CONNECT_START";
    case ObdFailureReason::CONNECT_TIMEOUT:
        return "CONNECT_TIMEOUT";
    case ObdFailureReason::DISCOVERY:
        return "DISCOVERY";
    case ObdFailureReason::PROFILE_MISMATCH:
        return "PROFILE_MISMATCH";
    case ObdFailureReason::SUBSCRIBE:
        return "SUBSCRIBE";
    case ObdFailureReason::INIT_TIMEOUT:
        return "INIT_TIMEOUT";
    case ObdFailureReason::INIT_RESPONSE:
        return "INIT_RESPONSE";
    case ObdFailureReason::COMMAND_TIMEOUT:
        return "COMMAND_TIMEOUT";
    case ObdFailureReason::COMMAND_RESPONSE:
        return "COMMAND_RESPONSE";
    case ObdFailureReason::WRITE:
        return "WRITE";
    case ObdFailureReason::BUFFER_OVERFLOW:
        return "BUFFER_OVERFLOW";
    case ObdFailureReason::SECURITY_START:
        return "SECURITY_START";
    case ObdFailureReason::SECURITY_TIMEOUT:
        return "SECURITY_TIMEOUT";
    default:
        return "UNKNOWN";
    }
}
#endif // OBD_FAILURE_REASON_NAME_DEFINED

} // namespace

// ERROR RECOVERY — failure marking, backoff, connection failure handlers

void ObdRuntimeModule::handleConnectFailure(uint32_t nowMs, ObdFailureReason reason, int bleReason) {
    lastFailure_ = reason;
    connectFailures_++;
    clearBleResponseState();
    resetCommandState();
    bleDisconnected_ = false;
    const uint32_t obdStateMs = stateEnteredMs_ == 0 ? 0 : (nowMs - stateEnteredMs_);
    // A saved adapter can be powered off for any number of attempts. Keep
    // link failures on the retry cadence without spending the qualification budget.
    const bool savedLinkUnavailable = !manualScanPending_ && savedAddress_[0] != '\0' &&
        (reason == ObdFailureReason::CONNECT_START || reason == ObdFailureReason::CONNECT_TIMEOUT);
    if (!savedLinkUnavailable) {
        ++connectQualificationFailures_;
    }
    const bool stopAutomaticRetry = !manualScanPending_ &&
        connectQualificationFailures_ >= obd::MAX_DIRECT_CONNECT_FAILURES;
#ifndef UNIT_TEST
    Serial.printf("[OBD] connect failure reason=%s obdState=%s obdStateMs=%lu failures=%lu qualification=%u/%u "
                  "proxyAdv=%d proxyClient=%d retryAllowed=%d bleReason=%d (%s) next=%s\n",
                  obdFailureReasonName(reason), obdStateName(state_),
                  static_cast<unsigned long>(obdStateMs), static_cast<unsigned long>(connectFailures_),
                  static_cast<unsigned int>(connectQualificationFailures_),
                  static_cast<unsigned int>(obd::MAX_DIRECT_CONNECT_FAILURES), lastProxyAdvertising_ ? 1 : 0,
                  lastProxyClientConnected_ ? 1 : 0, lastObdRetryAllowed_ ? 1 : 0, bleReason, bleReasonName(bleReason),
                  (manualScanPending_ || stopAutomaticRetry) ? "IDLE" : "DISCONNECTED");
#endif
    if (manualScanPending_) {
        // Auto-heal only for post-connection failures where a stale bond
        // could be the cause. Connect failures are not bond-related.
        if ((reason == ObdFailureReason::DISCOVERY || reason == ObdFailureReason::SUBSCRIBE ||
             reason == ObdFailureReason::WRITE || reason == ObdFailureReason::INIT_TIMEOUT) &&
            autoHealBondIfAllowed(nowMs, "manual_pair_failure")) {
            return;
        }
        connectQualificationFailures_ = 0;
        clearManualScanState();
        transitionTo(ObdConnectionState::IDLE, nowMs);
        return;
    }
    if (stopAutomaticRetry) {
        connectQualificationFailures_ = 0;
    }
    transitionTo(stopAutomaticRetry ? ObdConnectionState::IDLE : ObdConnectionState::DISCONNECTED, nowMs);
}

void ObdRuntimeModule::handlePollingError(uint32_t nowMs, bool disconnectBleNow, ObdFailureReason reason) {
    lastFailure_ = reason;
    pollErrors_++;
    consecutiveErrors_++;
    clearBleResponseState();
    resetCommandState();
    if (disconnectBleNow) {
        disconnectBle();
    }
    if (consecutiveErrors_ >= obd::ERRORS_BEFORE_DISCONNECT && shouldDisconnectAfterPollingError(reason)) {
        transitionTo(ObdConnectionState::DISCONNECTED, nowMs);
        return;
    }
    if (consecutiveErrors_ >= obd::MAX_CONSECUTIVE_ERRORS) {
        transitionTo(ObdConnectionState::ERROR_BACKOFF, nowMs);
    }
}

bool ObdRuntimeModule::shouldDisconnectAfterPollingError(ObdFailureReason reason) {
    switch (reason) {
    case ObdFailureReason::WRITE:
    case ObdFailureReason::BUFFER_OVERFLOW:
        return true;
    case ObdFailureReason::NONE:
    case ObdFailureReason::CONNECT_START:
    case ObdFailureReason::CONNECT_TIMEOUT:
    case ObdFailureReason::DISCOVERY:
    case ObdFailureReason::PROFILE_MISMATCH:
    case ObdFailureReason::SUBSCRIBE:
    case ObdFailureReason::INIT_TIMEOUT:
    case ObdFailureReason::INIT_RESPONSE:
    case ObdFailureReason::COMMAND_TIMEOUT:
    case ObdFailureReason::COMMAND_RESPONSE:
    case ObdFailureReason::SECURITY_START:
    case ObdFailureReason::SECURITY_TIMEOUT:
    default:
        return false;
    }
}

// BOND AUTO-HEAL — failure recovery, auto-heal decision + retry

bool ObdRuntimeModule::canAutoHealBond() const {
    const char* const addr = connectAddress_[0] != '\0' ? connectAddress_ : savedAddress_;
    return addr[0] != '\0' && strcmp(repairedBondAddress_, addr) != 0;
}

bool ObdRuntimeModule::autoHealBondIfAllowed(uint32_t nowMs, const char* context) {
    if (!canAutoHealBond()) {
        return false;
    }

    if (!disconnectBle(true)) {
        return false;
    }

#ifndef UNIT_TEST
    Serial.printf("[OBD] auto-heal bond during %s lastBleError=%d (%s) lastSecurityError=%d (%s)\n",
                  context ? context : "unknown", getBleLastError(), bleReasonName(getBleLastError()),
                  getBleSecurityFailure(), bleReasonName(getBleSecurityFailure()));
#endif

    clearBleResponseState();
    resetCommandState();
    bleDisconnected_ = false;
    preferWarmReconnect_ = false;
    warmInitPreferred_ = false;
    const char* const healAddr = connectAddress_[0] != '\0' ? connectAddress_ : savedAddress_;
    copyString(repairedBondAddress_, sizeof(repairedBondAddress_), healAddr);
    securityRepairs_++;
#ifdef UNIT_TEST
    // Production refreshes after the transport-owned delete is acknowledged.
    refreshBleBondBackup();
#endif
    transitionTo(ObdConnectionState::DISCONNECTED, nowMs);
    return true;
}
