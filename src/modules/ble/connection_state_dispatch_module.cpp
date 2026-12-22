#include "connection_state_dispatch_module.h"

#include "modules/ble/connection_state_module.h"

void ConnectionStateDispatchModule::begin(ConnectionStateModule& connectionState) {
    connectionState_ = &connectionState;
    lastProcessRunMs_ = 0;
    hasRunProcess_ = false;
}

void ConnectionStateDispatchModule::resetCadence() {
    lastDisplayUpdateMs_ = 0;
    scanScreenEnteredMs_ = 0;
    scanScreenDwellActive_ = false;
    lastBleConnectedForScanDwell_ = false;
}

void ConnectionStateDispatchModule::onScanningScreenShown(unsigned long nowMs) {
    scanScreenEnteredMs_ = nowMs;
    scanScreenDwellActive_ = true;
}

bool ConnectionStateDispatchModule::cadenceAllowsProcess(const ConnectionStateDispatchContext& ctx) {
    if (lastBleConnectedForScanDwell_ && !ctx.bleConnectedNow && !ctx.bootSplashHoldActive) {
        onScanningScreenShown(ctx.nowMs);
    }
    lastBleConnectedForScanDwell_ = ctx.bleConnectedNow;

    if ((ctx.nowMs - lastDisplayUpdateMs_) < ctx.displayUpdateIntervalMs) {
        return false;
    }
    lastDisplayUpdateMs_ = ctx.nowMs;

    if (ctx.displayPreviewRunning || ctx.bootSplashHoldActive) {
        return false;
    }

    if (ctx.bleConnectedNow) {
        if (scanScreenDwellActive_ && ctx.nowMs - scanScreenEnteredMs_ < ctx.scanScreenDwellMs) {
            return false;
        }
        scanScreenDwellActive_ = false;
    }
    return true;
}

void ConnectionStateDispatchModule::process(const ConnectionStateDispatchContext& ctx) {
    bool shouldRunConnectionStateProcess = cadenceAllowsProcess(ctx);
    const bool watchdogEligible = !ctx.bootSplashHoldActive && !ctx.displayPreviewRunning;
    if (!shouldRunConnectionStateProcess && watchdogEligible && hasRunProcess_ && ctx.maxProcessGapMs > 0) {
        const uint32_t elapsedSinceProcessMs = static_cast<uint32_t>(ctx.nowMs - lastProcessRunMs_);
        if (elapsedSinceProcessMs >= ctx.maxProcessGapMs) {
            shouldRunConnectionStateProcess = true;
        }
    }

    if (shouldRunConnectionStateProcess && connectionState_) {
        connectionState_->process(ctx.nowMs);
        lastProcessRunMs_ = ctx.nowMs;
        hasRunProcess_ = true;
    }
}
