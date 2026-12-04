#include <drive_runtime.h>

#include "settings.h"

void DriveRuntime::processConnectionCycle(uint32_t nowMs, bool bleConnectedNow) {
    const ObdRuntimeStatus obdStatus = obd_.snapshot(nowMs);
    const V1Settings& currentSettings = settings_.get();
    const bool v1GattReady = bleConnectedNow && ble_.getBLEState() == BLEState::CONNECTED;
    const CycleContext cycleContext{
        nowMs,
        state_.bootReady,
        v1GattReady,
        currentSettings.autoPushEnabled,
        ble_.consumeVerifyPushMatchEdge(),
        ble_.lastV1ConnectionEventMs(),
        obdStatus.enabled,
        obdStatus.savedAddressValid,
        obdStatus.connected,
        obdStatus.state,
        obdStatus.speedValid,
        currentSettings.proxyBLE && ble_.isProxyEnabled(),
        ble_.isProxyAdvertising(),
        ble_.isProxyClientConnected(),
        ble_.hasProxyClientConnectedThisBoot(),
        currentSettings.obdScanWindowMs,
        currentSettings.obdRetryIntervalMs,
        currentSettings.proxyOpenWindowMs,
        currentSettings.v1SettleQuietMs,
        currentSettings.v1SettleFallbackMs,
        currentSettings.cycleTeardownAckTimeoutMs,
        obdStatus.manualScanPending,
        obdStatus.pollingLinkEstablished,
    };
    connectionCycle_.update(cycleContext);
    const auto arbitration = connectionCycle_.arbitrationRequest(cycleContext.manualObdScanPending);
    const bool proxyModeEnabled = currentSettings.proxyBLE && ble_.isProxyEnabled();
    const auto& operation = settingsOperations_.snapshot();
    const bool returningFromCapture = operation.kind == V1SettingsOperationStore::Kind::CaptureProfile &&
        operation.returnToMaintenance && settingsOperations_.isTerminal();
    ble_.setConnectionCycleProxyPolicy(proxyModeEnabled && !returningFromCapture &&
                                           connectionCycle_.proxyAdvertisingAllowed(),
                                       proxyModeEnabled && (returningFromCapture ||
                                           connectionCycle_.proxyKeepConnectionAllowed()));
    ble_.setObdBleArbitrationRequest(arbitration);
}

void DriveRuntime::processObd(uint32_t nowMs, bool bleConnectedNow) {
    const ObdConnectionState stateBefore = obd_.getState();
    const bool retryAllowed = connectionCycle_.obdRetryAllowed(nowMs);
    const ObdBleContext context{
        state_.bootReady,
        bleConnectedNow,
        !ble_.isScanning(),
        ble_.isConnectBurstSettling(),
        ble_.isProxyAdvertising(),
        ble_.isProxyClientConnected(),
        ble_.isConnectInProgress(),
        connectionCycle_.obdScanAllowed(),
        connectionCycle_.obdConnectAllowed(),
        retryAllowed,
    };
    obd_.update(nowMs, context);
    const ObdConnectionState stateAfter = obd_.getState();
    if (retryAllowed && (stateBefore == ObdConnectionState::DISCONNECTED || stateBefore == ObdConnectionState::ECU_IDLE) &&
        stateAfter == ObdConnectionState::CONNECTING) {
        connectionCycle_.recordObdRetryAttempt(nowMs);
    }
}
