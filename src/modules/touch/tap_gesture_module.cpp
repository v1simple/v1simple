#include "tap_gesture_module.h"

#include "../quiet/quiet_coordinator_module.h"
#ifndef UNIT_TEST
#include "modules/alert_persistence/alert_persistence_module.h"
#include "modules/auto_push/auto_push_module.h"
#endif

void TapGestureModule::begin(TouchHandler* touchHandler, SettingsManager* settings,
                             V1BLEClient* bleClient, PacketParser* parserPtr, AutoPushModule* autoPushModule,
                             AlertPersistenceModule* alertPersistenceModule, DisplayMode* displayModePtr,
                             QuietCoordinatorModule* quietCoordinator, Callbacks callbacks) {
    touch_ = touchHandler;
    settings_ = settings;
    ble_ = bleClient;
    parser_ = parserPtr;
    autoPush_ = autoPushModule;
    alertPersistence_ = alertPersistenceModule;
    displayMode_ = displayModePtr;
    quiet_ = quietCoordinator;
    callbacks_ = callbacks;
    observedProxyEpoch_ = ble_ ? ble_->proxyConnectionEpoch() : 0;
    observedMuteLifetime_ = parser_ ? parser_->manualMuteLifetime() : 0;
}

void TapGestureModule::process(unsigned long nowMs, bool profileCycleAllowed) {
    if (!touch_ || !settings_ || !callbacks_.presentProfile || !ble_ || !parser_ || !autoPush_ || !alertPersistence_ || !displayMode_) {
        return;
    }

    const uint32_t lifetime = parser_->manualMuteLifetime();
    const uint32_t proxyEpoch = ble_->proxyConnectionEpoch();
    if (lifetime != observedMuteLifetime_ || proxyEpoch != observedProxyEpoch_) {
        // Neither a pending mute nor a partial gesture may outlive the alert
        // or cross a phone takeover, even if it ended between touch polls.
        observedProxyEpoch_ = proxyEpoch;
        observedMuteLifetime_ = lifetime;
        tapCount_ = 0;
        if (ble_->commandInFlight(V1CommandOwner::TapGesture))
            ble_->cancelCommand(V1CommandOwner::TapGesture);
        pendingMuteCommand_ = false;
    }
    const uint32_t tapAge = static_cast<uint32_t>(nowMs - lastTapTime_);
    if (!profileCycleAllowed || tapAge > TAP_WINDOW_MS) {
        tapCount_ = 0;
    }

    if (touchPollScheduled_ && static_cast<int32_t>(nowMs - nextTouchPollMs_) < 0) {
        return;
    }
    nextTouchPollMs_ = nowMs + TOUCH_POLL_INTERVAL_MS;
    touchPollScheduled_ = true;

    if (pendingMuteCommand_) {
        // A tap-mute belongs only to the alert that caused it. Do not deliver
        // the old command after that alert clears, and stop retrying once the
        // parser already reflects the desired state.
        const bool desiredStateAlreadyCommitted = parser_->getDisplayState().softMuted == pendingMuteValue_;
        const bool inFlight = ble_->commandInFlight(V1CommandOwner::TapGesture);
        if (!parser_->hasManualMuteTarget() || !quiet_) {
            if (inFlight) ble_->cancelCommand(V1CommandOwner::TapGesture);
            pendingMuteCommand_ = false;
        } else if (desiredStateAlreadyCommitted && !inFlight) {
            pendingMuteCommand_ = false;
        } else if ((nowMs - pendingMuteLastAttemptMs_) >= MUTE_RETRY_INTERVAL_MS) {
            pendingMuteLastAttemptMs_ = nowMs;
            const SendResult result = quiet_->sendMuteResult(QuietOwner::TapGesture, pendingMuteValue_);
            if (result != SendResult::NOT_YET && result != SendResult::IN_FLIGHT) {
                pendingMuteCommand_ = false;
            }
        }
        // Continue reading taps while a mute retry remains pending.
    }

    int16_t touchX, touchY;

    auto performMuteToggle = [&](const char* reason) {
        DisplayState state = parser_->getDisplayState();
        bool currentMuted = state.softMuted;
        bool newMuted = !currentMuted;

        Serial.printf("Mute: %s -> Sending: %s (%s)\n", currentMuted ? "MUTED" : "UNMUTED",
                   newMuted ? "MUTE_ON" : "MUTE_OFF", reason);

        const SendResult result =
            quiet_ ? quiet_->sendMuteResult(QuietOwner::TapGesture, newMuted) : SendResult::FAILED;
        if (result == SendResult::NOT_YET || result == SendResult::IN_FLIGHT) {
            pendingMuteCommand_ = true;
            pendingMuteValue_ = newMuted;
            pendingMuteLastAttemptMs_ = nowMs;
        }
        Serial.printf("Mute command result: %d\n", static_cast<int>(result));
    };

    auto performProfileCycle = [&]() {
        const V1Settings& s = settings_->get();
        int newSlot = (s.activeSlot + 1) % 3;
        // Production installs this callback so durable queue admission owns
        // detector application before any local presentation changes. The
        // fallback preserves a local-only profile cycle for isolated use.
        if (callbacks_.beginProfileCycle) {
            (void)callbacks_.beginProfileCycle(newSlot, callbacks_.beginProfileCycleContext);
            return;
        }
        if (!settings_->setActiveSlot(newSlot,
                                      SettingsPersistMode::ImmediateNvsDeferredBackup).success) {
            return;
        }
        *displayMode_ = DisplayMode::IDLE;

        alertPersistence_->clearPersistence();

        const char* slotNames[] = {"Default", "Highway", "Comfort"};
        Serial.printf("PROFILE CHANGE: Switched to '%s' (slot %d)\n", slotNames[newSlot], newSlot);

        callbacks_.presentProfile(newSlot, callbacks_.presentProfileContext);

    };

    const bool newTapEdge = touch_->getTouchPoint(touchX, touchY);

    if (newTapEdge) {
        const bool hasActiveAlert = parser_->hasManualMuteTarget();
        if (!hasActiveAlert && !profileCycleAllowed) {
            return;
        }

        if (tapAge >= TAP_DEBOUNCE_MS) {
            // Report the contact even when the phone blocks profile gestures.
            if (!hasActiveAlert && (ble_->isProxyClientConnected() || ble_->hasActiveProxyPhoneSession())) {
                tapCount_ = 0;
            } else {
                tapCount_++;
                lastTapTime_ = nowMs;
            }

            Serial.printf("Tap detected: count=%d, x=%d, y=%d, hasAlert=%d\n", tapCount_, touchX, touchY, hasActiveAlert);

            if (hasActiveAlert && tapCount_ == 1) {
                performMuteToggle("immediate tap");
                tapCount_ = 0;
                return;
            }

            if (!hasActiveAlert && tapCount_ >= PROFILE_CHANGE_TAP_COUNT) {
                performProfileCycle();
                tapCount_ = 0;
            } else if (hasActiveAlert) {
                Serial.printf("Processing %d tap(s) as mute toggle\n", tapCount_);
                performMuteToggle("deferred tap");
                tapCount_ = 0;
            }
        }
    }
}

void TapGestureModule::suspendForPresentationOwner() {
    if (ble_ && ble_->commandInFlight(V1CommandOwner::TapGesture))
        ble_->cancelCommand(V1CommandOwner::TapGesture);
    lastTapTime_ = 0;
    tapCount_ = 0;
    // Resume immediately at any uptime; zero is also a real deadline at wrap.
    touchPollScheduled_ = false;
    pendingMuteCommand_ = false;
    pendingMuteValue_ = false;
    pendingMuteLastAttemptMs_ = 0;
}
