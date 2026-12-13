// Touch UI module - handles BOOT button brightness/volume adjustment UI,
// maintenance reboot entry, and OBD manual-pair gesture.

#pragma once

#include "runtime_presentation_source.h"

#include <Arduino.h>
#include <optional>
#include "display.h"
#include "modules/obd/obd_runtime_module.h"
#include "settings.h"
#include "touch_handler.h"

class TouchUiModule {
  public:
    TouchUiModule() = default;

    struct Callbacks {
        void (*requestMaintenanceBoot)(void* ctx) = nullptr; // persist flag + reboot
        void* requestMaintenanceBootCtx = nullptr;
        void (*restoreDisplay)(void* ctx) = nullptr; // refresh display with current state
        void* restoreDisplayCtx = nullptr;
        ObdRuntimeStatus (*readObdStatus)(uint32_t nowMs, void* ctx) = nullptr;
        void* readObdStatusCtx = nullptr;
        bool (*requestObdManualPairScan)(uint32_t nowMs, void* ctx) = nullptr;
        void* requestObdManualPairScanCtx = nullptr;
        bool (*isObdPairGestureSafe)(uint32_t nowMs, void* ctx) = nullptr;
        void* isObdPairGestureSafeCtx = nullptr;
    };

    void begin(V1Display* disp, TouchHandler* touch, SettingsManager* settings, const Callbacks& cbs, RuntimePresentationSource& presentation);

    // Returns true if UI consumed the loop (brightness/volume adjustment active)
    bool process(unsigned long nowMs, bool bootPressed);

    // A higher-priority presentation owner pauses input without discarding an
    // active slider session. Gesture edges are reset so a press/release that
    // spans the warning cannot fire after ownership returns.
    void suspendForPresentationOwner();

    // Redraw the slider owner after a higher-priority presentation ends.
    // Returns false when normal runtime presentation is authoritative.
    bool restorePresentationIfOwned();

    // Refresh fields that the open menu has not edited when saved settings
    // become authoritative. An active power presentation retains PWM.
    bool syncRecoveredSliderSettings(bool applyBrightness);

    // Valentine's Law (docs/VALENTINE_PHILOSOPHY.md, screen/speaker contract):
    // an alert owns the screen; the settings sliders may not hold it. Called by
    // the loop when a live V1 or ALP alert arrives while adjust mode is active.
    // Retains the in-progress adjustments, requests deferred persistence, and
    // yields the screen so storage cannot delay the alert render. The menu is
    // not auto-restored when the alert clears; the driver can reopen it.
    // Returns true when adjust mode was active and has been exited.
    bool preemptForLiveAlert();

  private:
    void enterAdjustMode();
    void exitAdjustModeAndSave(bool deferPersistence = false);
    bool handleSliderTouch(unsigned long nowMs);
    const char* obdPairBlockReason(unsigned long nowMs) const;
    void updateObdIndicatorAttention(bool attention);

    // State
    V1Display* display_ = nullptr;
    RuntimePresentationSource* presentation_ = nullptr;
    TouchHandler* touchHandler_ = nullptr;
    SettingsManager* settings_ = nullptr;
    Callbacks callbacks_{};

    bool brightnessAdjustMode_ = false;
    uint8_t brightnessAdjustValue_ = 200;
    uint8_t volumeAdjustValue_ = 75;
    bool brightnessEdited_ = false;
    bool volumeEdited_ = false;
    int activeSlider_ = 0;
    std::optional<uint32_t> lastVolumeChangeMs_;
    unsigned long lastSliderRedrawMs_ = 0;
    bool sliderRedrawPending_ = false;

    uint32_t bootPressStart_ = 0;
    bool bootWasPressed_ = false;
    bool bootReleaseRequired_ = false;
    bool obdPairGestureArmed_ = false;
    std::optional<uint32_t> obdPairFeedbackAt_;
    std::optional<uint32_t> lastShortPressReleaseMs_;

    // Timing constants (mirrors previous inline logic)
    static constexpr unsigned long BOOT_DEBOUNCE_MS = 300;
    static constexpr unsigned long MAINTENANCE_BOOT_LONG_PRESS_MS = 4000;
    static constexpr unsigned long OBD_PAIR_LONG_PRESS_MS = 10000;
    static constexpr uint32_t OBD_PAIR_FEEDBACK_MS = 3000;
    static constexpr unsigned long DOUBLE_PRESS_WINDOW_MS = 600;
    static constexpr unsigned long VOLUME_TEST_DEBOUNCE_MS = 1000;
    static constexpr unsigned long SLIDER_REDRAW_MIN_MS = 50; // Cap slider redraw rate (~20 Hz)
};
