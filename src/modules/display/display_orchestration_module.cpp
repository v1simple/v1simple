#include "display_orchestration_module.h"

#include <utility>

#include "modules/quiet/quiet_coordinator_module.h"

#ifndef UNIT_TEST
#include "ble_client.h"
#include "display.h"
#include "modules/display/display_preview_module.h"
#include "modules/display/display_pipeline_module.h"
#include "modules/speed_mute/speed_mute_module.h"
#include "modules/volume_fade/volume_fade_module.h"
#include "packet_parser.h"
#endif

#include "modules/quiet/quiet_coordinator_templates.h"

void DisplayOrchestrationModule::begin(V1Display* displayPtr, V1BLEClient* bleClient,
                                       DisplayPreviewModule* previewModule, DisplayPipelineModule* pipelineModule,
                                       PacketParser* parserPtr, VolumeFadeModule* volumeFadeModule,
                                       SpeedMuteModule* speedMuteModule, QuietCoordinatorModule* quietCoordinator, RuntimePresentationSource& presentation) {
    presentation_ = &presentation;
    display_ = displayPtr;
    ble_ = bleClient;
    preview_ = previewModule;
    pipeline_ = pipelineModule;
    parser_ = parserPtr;
    volumeFade_ = volumeFadeModule;
    speedMute_ = speedMuteModule;
    quiet_ = quietCoordinator;
    profileRefreshDue_ = false;
    lastDisconnectedRefreshMs_ = 0;
}

bool DisplayOrchestrationModule::processSpeedVolume(const uint32_t nowMs) {
    if (!quiet_ || !speedMute_) {
        return false;
    }
    return quiet_->processSpeedVolume(nowMs, *speedMute_, volumeFade_);
}

void DisplayOrchestrationModule::executeVolumeFade(const uint32_t nowMs, bool parsedReady) {
    if (quiet_ && volumeFade_ && (parsedReady || quiet_->fadeNeedsServiceWithoutPacket(nowMs, *volumeFade_))) {
        (void)quiet_->executeVolumeFade(nowMs, volumeFade_);
    }
}

void DisplayOrchestrationModule::processEarly(const DisplayOrchestrationEarlyContext& ctx) {
    if (!display_ || !preview_ || !pipeline_) {
        return;
    }

    const bool previewRunning = preview_->isRunning();
    profileRefreshDue_ = false;

    if (ctx.overloadThisLoop || ctx.bootSplashHoldActive) return;

    presentation_->noteBleSample(ctx.bleContext, ctx.bleReceiving, static_cast<uint32_t>(millis()));
    if (previewRunning) {
        preview_->update();
        return;
    }

    {
        const auto inputs = presentation_->captureForPaint();
        profileRefreshDue_ = display_->refreshBleIndicator(inputs.context());
    }
    if (preview_->consumeEnded() && pipeline_->restoreCurrentOwner(millis())) {
        Serial.println("[Display] Color preview ended - restored display_");
    }
}

bool DisplayOrchestrationModule::processParsedFrame(const DisplayOrchestrationParsedContext& ctx) {
    if (!display_ || !ble_ || !preview_ || !parser_) {
        return false;
    }

    // Audio policy also advances without packets so stale alert data cannot
    // hold an automatic mute indefinitely.
    if (quiet_ && !ctx.bootSplashHoldActive) quiet_->processInTheBox(ctx.nowMs);

    if (ctx.bootSplashHoldActive) {
        return false;
    }

    if (!ctx.parsedReady) {
        // Speed can expire independently of detector traffic. Service only
        // an existing restore, never start a drop from stale volume data.
        if (quiet_ && speedMute_ && quiet_->speedRestoreDueWithoutPacket(ctx.nowMs, speedMute_->getState().muteActive)) {
            processSpeedVolume(ctx.nowMs);
        } else if (!preview_->isRunning()) {
            executeVolumeFade(ctx.nowMs, false);
        }
        return false;
    }

    // Speed volume: lower/restore V1 volume based on speed mute state.
    // Gates volume fade.
    const bool speedVolBusy = processSpeedVolume(ctx.nowMs);

    if (preview_->isRunning()) {
        return false;
    }

    if (!speedVolBusy) {
        executeVolumeFade(ctx.nowMs, true);
    }
    return true;
}

bool DisplayOrchestrationModule::processLightweightRefresh(const DisplayOrchestrationRefreshContext& ctx) {
    if (!display_ || !ble_ || !preview_ || !parser_) {
        return false;
    }

    const bool profileRefreshDue = std::exchange(profileRefreshDue_, false);
    // A lightweight owner refresh advances blinks and clears expired primary
    // or secondary holds even when no new detector packet arrives.
    if (!ctx.pipelineRanThisLoop && !ctx.bootSplashHoldActive && !ctx.overloadLateThisLoop && !preview_->isRunning()) {
        if (profileRefreshDue) return true;
        if (!ble_->isConnected()) {
            // Some status changes (battery and ALP listening mode) publish no
            // parsed edge. Revisit the current owner at a bounded cadence;
            // cached painters transfer only changed pixels, leaving idle SCAN
            // silent and preserving any live/held/persisted ALP presentation.
            if (static_cast<uint32_t>(ctx.nowMs - lastDisconnectedRefreshMs_) < kDisconnectedRefreshIntervalMs)
                return false;
            lastDisconnectedRefreshMs_ = ctx.nowMs;
            return true;
        }
        if (ctx.v1PresentationRefreshDue || display_->secondaryCardRefreshDue(ctx.nowMs) ||
            display_->volumeZeroWarningRefreshDue(ctx.nowMs)) return true;
        const DisplayState liveState = parser_->getDisplayState();
        const bool counterBlink = !display_->isStealthScreen() &&
                                  (liveState.bogeyCounterByte != liveState.bogeyCounterByte2 ||
                                   liveState.bogeyCounterDot != liveState.bogeyCounterDot2);
        const bool flashActive = counterBlink ||
                                 (parser_->hasLiveAlertPresentation() &&
                                  ((liveState.flashBits != 0) || (liveState.bandFlashBits != 0) ||
                                   (parser_->getAlertCount() > 1 && liveState.priorityArrow != DIR_NONE)));
        if (flashActive) {
            const uint32_t lastToggle = static_cast<uint32_t>(display_->getLastBlinkToggleMs());
            const uint32_t sinceToggle = ctx.nowMs - lastToggle;
            if (sinceToggle >= V1Display::getBlinkIntervalMs()) {
                return true;
            }
        }
    }

    return false;
}
