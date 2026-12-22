#pragma once

#include <stdint.h>

class ConnectionStateModule;

struct ConnectionStateDispatchContext {
    uint32_t nowMs = 0;
    uint32_t displayUpdateIntervalMs = 50;
    uint32_t scanScreenDwellMs = 0;
    bool bleConnectedNow = false;
    bool bootSplashHoldActive = false;
    bool displayPreviewRunning = false;
    uint32_t maxProcessGapMs = 0;
};

// Executes the connection-state cadence gate and applies starvation watchdog safety.
class ConnectionStateDispatchModule {
  public:
    void begin(ConnectionStateModule& connectionState);
    void resetCadence();
    void onScanningScreenShown(unsigned long nowMs);
    void process(const ConnectionStateDispatchContext& ctx);

  private:
    bool cadenceAllowsProcess(const ConnectionStateDispatchContext& ctx);

    unsigned long lastDisplayUpdateMs_ = 0;
    unsigned long scanScreenEnteredMs_ = 0;
    bool scanScreenDwellActive_ = false;
    bool lastBleConnectedForScanDwell_ = false;

    ConnectionStateModule* connectionState_ = nullptr;
    uint32_t lastProcessRunMs_ = 0;
    bool hasRunProcess_ = false;
};
