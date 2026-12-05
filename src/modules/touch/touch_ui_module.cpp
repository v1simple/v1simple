#include "touch_ui_module.h"

#include "audio_beep.h"

namespace {
constexpr int kObdBadgeFlushX = 360;
constexpr int kObdBadgeFlushY = 0;
constexpr int kObdBadgeFlushW = 72;
constexpr int kObdBadgeFlushH = 36;
} // namespace

void TouchUiModule::begin(V1Display* disp, TouchHandler* touch, SettingsManager* settings, const Callbacks& cbs, RuntimePresentationSource& presentation) {
    presentation_ = &presentation;
    display_ = disp;
    touchHandler_ = touch;
    settings_ = settings;
    callbacks_ = cbs;
}

bool TouchUiModule::process(unsigned long nowMs, bool bootPressed) {
    if (!display_ || !touchHandler_ || !settings_)
        return false;

    const bool bootInputAllowed = !bootReleaseRequired_;
    if (!bootPressed) {
        bootReleaseRequired_ = false;
    }

    if (obdPairFeedbackAt_ && static_cast<uint32_t>(nowMs - *obdPairFeedbackAt_) >= OBD_PAIR_FEEDBACK_MS) {
        obdPairFeedbackAt_.reset();
        display_->setObdPairFeedback(nullptr);
        if (!restorePresentationIfOwned() && callbacks_.restoreDisplay) {
            callbacks_.restoreDisplay(callbacks_.restoreDisplayCtx);
        }
    }

    // BOOT button handling:
    // - Short press: enter/exit adjust mode
    // - 4s hold/release: request reboot into maintenance mode
    // - 10s hold/release: request OBD pairing and show the result
    //
    // Maintenance entry fires on release, not at the threshold, so a user can
    // continue holding to the 10s OBD gesture without being rebooted at 4s.
    if (bootInputAllowed && bootPressed && !bootWasPressed_) {
        bootPressStart_ = nowMs;
    }

    if (bootInputAllowed && bootPressed) {
        const uint32_t held = static_cast<uint32_t>(nowMs) - bootPressStart_;

        const bool shouldArmObdPair =
            !brightnessAdjustMode_ && held >= OBD_PAIR_LONG_PRESS_MS && !obdPairBlockReason(nowMs);
        if (shouldArmObdPair != obdPairGestureArmed_) {
            obdPairGestureArmed_ = shouldArmObdPair;
            updateObdIndicatorAttention(obdPairGestureArmed_);
        }
    }

    // On release: determine action based on hold duration
    if (bootInputAllowed && !bootPressed && bootWasPressed_) {
        const uint32_t pressDuration = static_cast<uint32_t>(nowMs) - bootPressStart_;
        if (pressDuration >= OBD_PAIR_LONG_PRESS_MS) {
            const char* result = obdPairBlockReason(nowMs);
            if (!result) {
                result = callbacks_.requestObdManualPairScan(nowMs, callbacks_.requestObdManualPairScanCtx)
                             ? "QUEUED" : "BUSY";
            }
            display_->setObdPairFeedback(result);
            obdPairFeedbackAt_ = static_cast<uint32_t>(nowMs);
            obdPairGestureArmed_ = false;
            updateObdIndicatorAttention(false);
        } else if (pressDuration >= MAINTENANCE_BOOT_LONG_PRESS_MS) {
            if (callbacks_.requestMaintenanceBoot) {
                if (brightnessAdjustMode_) {
                    exitAdjustModeAndSave();
                }
                callbacks_.requestMaintenanceBoot(callbacks_.requestMaintenanceBootCtx);
            }
        } else if (pressDuration >= BOOT_DEBOUNCE_MS) {
            // Detect double-press within DOUBLE_PRESS_WINDOW_MS
            const bool isDoublePress =
                lastShortPressReleaseMs_ &&
                static_cast<uint32_t>(nowMs - *lastShortPressReleaseMs_) < DOUBLE_PRESS_WINDOW_MS;
            lastShortPressReleaseMs_ = nowMs;
            if (isDoublePress) {
                lastShortPressReleaseMs_.reset(); // Reset: next press can't triple-trigger
                if (brightnessAdjustMode_)
                    exitAdjustModeAndSave();
                if (settings_) {
                    settings_->setStealthEnabled(!settings_->get().stealthEnabled,
                                                 SettingsPersistMode::ImmediateNvsDeferredBackup);
                }
                if (callbacks_.restoreDisplay)
                    callbacks_.restoreDisplay(callbacks_.restoreDisplayCtx);
            } else {
                if (brightnessAdjustMode_) {
                    exitAdjustModeAndSave();
                } else {
                    enterAdjustMode();
                }
            }
        }
    }

    bootWasPressed_ = bootInputAllowed && bootPressed;

    // If in settings adjustment mode, handle touch sliders and debounce test voice.
    if (brightnessAdjustMode_) {
        const bool touched = handleSliderTouch(nowMs);
        if (sliderRedrawPending_ && (nowMs - lastSliderRedrawMs_) >= SLIDER_REDRAW_MIN_MS) {
            const auto inputs = presentation_->captureForPaint();
            display_->updateSettingsSliders(inputs.context(), brightnessAdjustValue_, volumeAdjustValue_, activeSlider_);
            lastSliderRedrawMs_ = nowMs;
            sliderRedrawPending_ = false;
        }
        if (!touched && lastVolumeChangeMs_ > 0 && (nowMs - lastVolumeChangeMs_) >= VOLUME_TEST_DEBOUNCE_MS) {
            play_test_voice();
            lastVolumeChangeMs_ = 0;
        }
        return true; // consume loop while adjusting
    }

    return false;
}

void TouchUiModule::suspendForPresentationOwner() {
    bootPressStart_ = 0;
    bootWasPressed_ = false;
    bootReleaseRequired_ = true;
    obdPairGestureArmed_ = false;
    lastShortPressReleaseMs_.reset();
    lastVolumeChangeMs_ = 0;
    if (touchHandler_) {
        touchHandler_->requireRelease();
    }
    if (display_) {
        // State-only setter; the warning owner remains the sole flusher. The
        // authoritative redraw after release will paint the cleared attention.
        obdPairFeedbackAt_.reset();
        display_->setObdPairFeedback(nullptr);
        presentation_->setObdAttention(false);
    }
}

bool TouchUiModule::preemptForLiveAlert() {
    if (!brightnessAdjustMode_) {
        return false;
    }
    Serial.printf("[Settings] Live alert preempts adjust mode\n");
    exitAdjustModeAndSave(/*deferPersistence=*/true);
    return true;
}

bool TouchUiModule::restorePresentationIfOwned() {
    if (!brightnessAdjustMode_ || !display_) {
        return false;
    }
    display_->setBrightness(brightnessAdjustValue_);
    {
        const auto inputs = presentation_->captureForPaint();
        display_->showSettingsSliders(inputs.context(), brightnessAdjustValue_, volumeAdjustValue_);
    }
    sliderRedrawPending_ = false;
    return true;
}

bool TouchUiModule::syncRecoveredSliderSettings(bool applyBrightness) {
    if (!brightnessAdjustMode_) return false;
    if (!brightnessEdited_) brightnessAdjustValue_ = settings_->localSliderBrightness();
    if (!volumeEdited_) volumeAdjustValue_ = settings_->localSliderVoiceVolume();
    if (applyBrightness) display_->setBrightness(brightnessAdjustValue_);
    audio_set_volume(volumeAdjustValue_);
    sliderRedrawPending_ = true;
    return true;
}

const char* TouchUiModule::obdPairBlockReason(unsigned long nowMs) const {
    if (!callbacks_.readObdStatus || !callbacks_.requestObdManualPairScan || !callbacks_.isObdPairGestureSafe) {
        return "UNAVAIL";
    }
    const ObdRuntimeStatus status = callbacks_.readObdStatus(nowMs, callbacks_.readObdStatusCtx);
    if (!status.enabled) return "OFF";
    if (status.connected) return "LINKED";
    if (status.scanInProgress) return "SCANNING";
    if (status.manualScanPending) return "QUEUED";
    if (!callbacks_.isObdPairGestureSafe(nowMs, callbacks_.isObdPairGestureSafeCtx)) return "USE IDLE";
    return nullptr;
}

void TouchUiModule::updateObdIndicatorAttention(bool attention) {
    presentation_->setObdAttention(attention);
    {
        const auto inputs = presentation_->captureForPaint();
        display_->refreshObdIndicator(inputs.context());
    }
    display_->flushRegion(kObdBadgeFlushX, kObdBadgeFlushY, kObdBadgeFlushW, kObdBadgeFlushH);
}

void TouchUiModule::enterAdjustMode() {
    touchHandler_->requireRelease();
    brightnessAdjustMode_ = true;
    brightnessAdjustValue_ = settings_->localSliderBrightness();
    volumeAdjustValue_ = settings_->localSliderVoiceVolume();
    brightnessEdited_ = false;
    volumeEdited_ = false;
    activeSlider_ = 0;
    lastVolumeChangeMs_ = 0;
    sliderRedrawPending_ = false;
    {
        const auto inputs = presentation_->captureForPaint();
        display_->showSettingsSliders(inputs.context(), brightnessAdjustValue_, volumeAdjustValue_);
    }
    Serial.printf("[Settings] Entering adjustment mode (brightness: %d, volume: %d)\n", brightnessAdjustValue_,
               volumeAdjustValue_);
}

void TouchUiModule::exitAdjustModeAndSave(bool deferPersistence) {
    touchHandler_->requireRelease();
    brightnessAdjustMode_ = false;
    if (brightnessEdited_ && sliderRedrawPending_) {
        // A live alert can take ownership before the throttled slider paint.
        // Apply the latest PWM without drawing another slider frame.
        display_->setBrightness(brightnessAdjustValue_);
    }
    sliderRedrawPending_ = false;
    if (brightnessEdited_ || volumeEdited_) {
        const bool persisted = settings_->saveLocalSliderAdjustments(
            brightnessEdited_ ? std::optional<uint8_t>{brightnessAdjustValue_} : std::nullopt,
            volumeEdited_ ? std::optional<uint8_t>{volumeAdjustValue_} : std::nullopt,
            deferPersistence);
        Serial.printf("[Settings] Slider changes %s\n", persisted ? "saved" : "pending save");
    }
    {
        const auto inputs = presentation_->captureForPaint();
        display_->hideBrightnessSlider(inputs.context());
    }
    if (callbacks_.restoreDisplay)
        callbacks_.restoreDisplay(callbacks_.restoreDisplayCtx);
}

bool TouchUiModule::handleSliderTouch(unsigned long nowMs) {
    int16_t touchX, touchY;
    const bool touchStarted = touchHandler_->getTouchPoint(touchX, touchY);
    // Sliders follow valid held samples; ordinary taps retain edge semantics.
    if (!touchHandler_->isTouchActive()) {
        return false;
    }

    // Map touch to slider region
    const int sliderX = 40;
    const int sliderWidth = SCREEN_WIDTH - 80; // 560 pixels

    int touchedSlider = display_->getActiveSliderFromTouch(touchY);
    if (touchedSlider < 0 || touchX < sliderX || touchX > sliderX + sliderWidth) {
        return touchStarted; // Preserve the test-voice debounce's tap boundary.
    }

    activeSlider_ = touchedSlider;
    if (activeSlider_ == 0) {
        int newLevel = 255 - (((touchX - sliderX) * 175) / sliderWidth);
        if (newLevel < 80)
            newLevel = 80;
        if (newLevel > 255)
            newLevel = 255;
        if (newLevel != brightnessAdjustValue_) {
            brightnessEdited_ = true;
            brightnessAdjustValue_ = newLevel;
            sliderRedrawPending_ = true;
        }
    } else if (activeSlider_ == 1) {
        int newVolume = 100 - (((touchX - sliderX) * 100) / sliderWidth);
        if (newVolume < 0)
            newVolume = 0;
        if (newVolume > 100)
            newVolume = 100;
        if (newVolume != volumeAdjustValue_) {
            volumeEdited_ = true;
            volumeAdjustValue_ = static_cast<uint8_t>(newVolume);
            audio_set_volume(volumeAdjustValue_);
            sliderRedrawPending_ = true;
            lastVolumeChangeMs_ = nowMs;
        }
    }

    return touchStarted;
}
