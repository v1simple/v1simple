#pragma once

#include "test/test_obd_runtime/obd_runtime_fixture.h"
#include "src/settings_types.h"
#include "src/v1_settings_operation.h"
#include "src/modules/system/connection_cycle_coordinator_module.h"
#include "include/display_presentation.h"

class ObdBleClient {};
enum class BLEState { DISCONNECTED, CONNECTED };

struct RecoverySettings {
    V1Settings value;
    uint32_t revision = 0;
    uint32_t recoveryRevision() const { return revision; }
    const V1Settings& get() const { return value; }
};
inline DisplayStyleView makeDisplayStyleView(const RecoverySettings& settings) {
    return {settings.get(), 0, 0, false};
}
struct RecoveryGps {
    void setEnabled(bool) {}
    void begin(bool, uint32_t) {}
};
struct RecoverySync { void begin(RecoverySettings*, ObdRuntimeModule*) {} };
struct RecoverySpeed { void syncEnabledInputs(bool, bool) {} };
struct RecoveryAlp { void begin(bool) {} };
struct RecoveryDisplay {
    void setProfileIndicatorSlot(int, uint32_t) {}
    void updateColorTheme(const DisplayStyleView&) {}
    void forceNextRedraw() {}
    void setBrightness(uint8_t) {}
};
struct RecoveryPower { bool ownsDisplayPresentation() const { return false; } };

// These methods model proxy policy only. There is deliberately no V1 reconnect,
// stable-connection callback, settings capture or AutoPush admission surface:
// the recovery and dispatch owners must not invoke those operations.
struct RecoveryBle {
    bool connected = true;
    bool proxyEnabled = true;
    bool proxyAdvertising = false;
    bool phoneConnected = false;
    bool phoneConnectedBefore = false;
    bool verifyMatch = false;
    unsigned phoneDisconnects = 0;
    bool delayDisconnect = false;
    ObdBleArbitrationRequest arbitration = ObdBleArbitrationRequest::NONE;
    bool setProxyRuntimeEnabled(bool enabled, const char*) {
        proxyEnabled = enabled;
        if (!enabled) {
            proxyAdvertising = false;
            disconnectPhone();
        }
        return true;
    }
    void disconnectPhone() {
        if (phoneConnected) ++phoneDisconnects;
        if (!delayDisconnect) phoneConnected = false;
    }
    BLEState getBLEState() const { return connected ? BLEState::CONNECTED : BLEState::DISCONNECTED; }
    bool consumeVerifyPushMatchEdge() {
        const bool result = verifyMatch;
        verifyMatch = false;
        return result;
    }
    uint32_t lastV1ConnectionEventMs() const { return 10; }
    bool isProxyEnabled() const { return proxyEnabled; }
    bool isProxyAdvertising() const { return proxyAdvertising; }
    bool isProxyClientConnected() const { return phoneConnected; }
    bool hasProxyClientConnectedThisBoot() const { return phoneConnectedBefore; }
    void setConnectionCycleProxyPolicy(bool advertising, bool keepConnection) {
        proxyAdvertising = proxyEnabled && advertising;
        if (!keepConnection) disconnectPhone();
    }
    void setObdBleArbitrationRequest(ObdBleArbitrationRequest request) {
        arbitration = request;
        if (request == ObdBleArbitrationRequest::PREEMPT_PROXY_FOR_MANUAL_SCAN) proxyAdvertising = false;
    }
    bool isScanning() const { return false; }
    bool isConnectBurstSettling() const { return false; }
    bool isConnectInProgress() const { return false; }
};

class DriveRuntime : public ConnectionCycleLifecycle {
  public:
    RecoverySettings settings_;
    V1SettingsOperationStore settingsOperations_;
    ObdRuntimeModule obd_;
    ObdBleClient obdBle_;
    RecoveryGps gps_;
    RecoverySync obdSettingsSync_;
    RecoverySpeed speed_;
    RecoveryAlp alp_;
    RecoveryDisplay display_;
    RecoveryPower power_;
    RecoveryBle ble_;
    ConnectionCycleCoordinatorModule connectionCycle_;
    struct { bool bootReady = true; } state_;
    uint32_t observedSettingsRecoveryRevision_ = 0;
    bool proxyStopAcknowledged = true;

    DriveRuntime() {
        settings_.value.autoPushEnabled = true;
        obd_.begin(&obdBle_, false, "", 0, -80);
        connectionCycle_.begin(*this);
    }
    bool parkedDetectorBoot_ = false;
    bool proxyEnabledForBoot(const V1Settings& settings) const;
    void syncRecoveredSettings();
    struct {
        bool syncRecoveredSliderSettings(bool) { return false; }
    } touchUi_;
    void processConnectionCycle(uint32_t nowMs, bool connected);
    void processObd(uint32_t nowMs, bool connected);
    void stopObdScan() override { obd_.stopActiveScan(); }
    void cancelObdConnect() override { obd_.cancelPendingConnect(); }
    void stopProxyAdvertising() override { ble_.proxyAdvertising = false; }
    void disconnectProxyPhones() override { ble_.disconnectPhone(); }
    bool isObdScanStopped() const override { return obd_.isScanStopped(); }
    bool isObdConnectIdle() const override { return obd_.isConnectIdle(); }
    bool isProxyFullyStopped() const override { return proxyStopAcknowledged; }
};
