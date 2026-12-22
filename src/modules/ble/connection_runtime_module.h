#pragma once

#include <Arduino.h>

class BleQueueModule;
class V1BLEClient;

struct ConnectionRuntimeSnapshot {
    bool connected = false;
    bool receiving = false;
    bool backpressured = false;
    bool overloaded = false;
    bool bootSplashHoldActive = false;
    bool initialScanningScreenShown = false;
    bool requestShowInitialScanning = false;
};

class ConnectionRuntimeModule {
  public:
    static constexpr unsigned long kReceivingHeartbeatMs = 2000;

    void begin(V1BLEClient& ble, BleQueueModule& queue);

    ConnectionRuntimeSnapshot process(unsigned long nowMs, unsigned long nowUs, unsigned long lastLoopUs,
                                      bool bootSplashHoldActive, unsigned long bootSplashHoldUntilMs,
                                      bool initialScanningScreenShown);

  private:
    static constexpr unsigned long kTickGapMaxUs = 25000;
    static constexpr unsigned long kOverloadLoopUs = 25000;
    static constexpr unsigned long kRunStartTimeoutMs = 30000;

    V1BLEClient* ble_ = nullptr;
    BleQueueModule* queue_ = nullptr;
    unsigned long lastTickUs_ = 0;
    bool runStartLogged_ = false;
};
