#include "connection_runtime_module.h"

#include "ble_client.h"
#include "modules/ble/ble_queue_module.h"

void ConnectionRuntimeModule::begin(V1BLEClient& ble, BleQueueModule& queue) {
    ble_ = &ble;
    queue_ = &queue;
    lastTickUs_ = 0;
    runStartLogged_ = false;
}

ConnectionRuntimeSnapshot ConnectionRuntimeModule::process(unsigned long nowMs, unsigned long nowUs,
                                                           unsigned long lastLoopUs, bool bootSplashHoldActive,
                                                           unsigned long bootSplashHoldUntilMs,
                                                           bool initialScanningScreenShown) {
    ConnectionRuntimeSnapshot snapshot;

    const bool connectedNow = ble_ && ble_->isConnected();

    snapshot.bootSplashHoldActive = bootSplashHoldActive;
    snapshot.initialScanningScreenShown = initialScanningScreenShown;

    if (snapshot.bootSplashHoldActive && static_cast<int32_t>(nowMs - bootSplashHoldUntilMs) >= 0) {
        snapshot.bootSplashHoldActive = false;
        if (!connectedNow) {
            snapshot.requestShowInitialScanning = true;
        } else {
            snapshot.initialScanningScreenShown = true;
        }
    }

    snapshot.connected = connectedNow;

    const unsigned long sinceTickUs = nowUs - lastTickUs_;
    lastTickUs_ = nowUs;

    snapshot.backpressured = queue_ && queue_->isBackpressured();
    snapshot.overloaded = lastLoopUs >= kOverloadLoopUs || sinceTickUs > kTickGapMaxUs || snapshot.backpressured;

    snapshot.receiving = queue_ && queue_->receivedRecently(nowMs, kReceivingHeartbeatMs);

    if (!runStartLogged_) {
        const bool bleReady = snapshot.connected;
        const bool timeReady = (nowMs >= kRunStartTimeoutMs);
        if (bleReady || timeReady) {
            runStartLogged_ = true;
            const char* trigger = bleReady ? "ble_connected" : "timeout_30s";
            Serial.printf("RUN_START trigger=%s millis=%lu\n", trigger, nowMs);
        }
    }

    return snapshot;
}
