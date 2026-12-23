#pragma once

#include "runtime_presentation_source.h"

#include <Arduino.h>
#include "display_ble_context.h"

class V1Display;
class V1BLEClient;
class DisplayPreviewModule;
class DisplayPipelineModule;
class PacketParser;
class VolumeFadeModule;
class SpeedMuteModule;
class QuietCoordinatorModule;

struct DisplayOrchestrationEarlyContext {
    bool bootSplashHoldActive = false;
    bool overloadThisLoop = false;
    DisplayBleContext bleContext{};
    bool bleReceiving = false;
};

struct DisplayOrchestrationParsedContext {
    uint32_t nowMs = 0;
    bool parsedReady = false;
    bool bootSplashHoldActive = false;
};

struct DisplayOrchestrationRefreshContext {
    uint32_t nowMs = 0;
    bool bootSplashHoldActive = false;
    bool overloadLateThisLoop = false;
    bool pipelineRanThisLoop = false;
    bool v1PresentationRefreshDue = false;
};

class DisplayOrchestrationModule {
  public:
    void begin(V1Display* displayPtr, V1BLEClient* bleClient, DisplayPreviewModule* previewModule,
               DisplayPipelineModule* pipelineModule, PacketParser* parserPtr,
               VolumeFadeModule* volumeFadeModule, SpeedMuteModule* speedMuteModule,
               QuietCoordinatorModule* quietCoordinator, RuntimePresentationSource& presentation);

    void processEarly(const DisplayOrchestrationEarlyContext& ctx);
    bool processParsedFrame(const DisplayOrchestrationParsedContext& ctx);
    // True when blinks, hold expiry or disconnected status need an owner refresh.
    bool processLightweightRefresh(const DisplayOrchestrationRefreshContext& ctx);

  private:
    void executeVolumeFade(uint32_t nowMs, bool parsedReady);
    bool processSpeedVolume(uint32_t nowMs);

    V1Display* display_ = nullptr;
    RuntimePresentationSource* presentation_ = nullptr;
    V1BLEClient* ble_ = nullptr;
    DisplayPreviewModule* preview_ = nullptr;
    DisplayPipelineModule* pipeline_ = nullptr;
    PacketParser* parser_ = nullptr;
    VolumeFadeModule* volumeFade_ = nullptr;
    SpeedMuteModule* speedMute_ = nullptr;
    QuietCoordinatorModule* quiet_ = nullptr;

    bool profileRefreshDue_ = false;
    uint32_t lastDisconnectedRefreshMs_ = 0;
    static constexpr uint32_t kDisconnectedRefreshIntervalMs = 250;

    // Blink refresh cadence is derived from the renderer's phase timestamp.
};
