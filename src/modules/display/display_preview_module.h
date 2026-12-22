#pragma once

#include "runtime_presentation_source.h"

#include <Arduino.h>
#include "packet_parser.h" // For AlertData, Band, Direction
#include "display.h"       // For V1Display, DisplayState

/**
 * Timed preview for band, direction, multi-alert, ALP, and status rendering.
 * It supplies synthetic frame/status values without mutating runtime sources.
 */
class DisplayPreviewModule {
  public:
    void begin(V1Display* display, RuntimePresentationSource& presentation);

    // Start/stop preview
    void requestHold(uint32_t durationMs);
    void cancel();

    // State queries
    bool isRunning() const { return previewActive_; }
    // Preview continues to own presentation until DisplayRestoreModule
    // consumes the ended edge and restores the authoritative runtime owner.
    bool ownsPresentation() const { return isRunning() || previewEnded_; }
    // Returns true once when a preview has ended (cancel or elapsed), then resets the flag
    bool consumeEnded();

    // Drive the preview; call from loop()
    void update();

  private:
    // Flags for per-step indicator overrides
    static constexpr uint8_t FLAG_NONE = 0;
    static constexpr uint8_t FLAG_MUTED = (1 << 0);
    static constexpr uint8_t FLAG_PHOTO = (1 << 1);
    static constexpr uint8_t FLAG_FLASH_ARROW = (1 << 2);
    static constexpr uint8_t FLAG_FLASH_BAND = (1 << 3);

    struct PreviewStep {
        // Primary alert
        Band band;
        Direction dir;
        uint32_t freqMHz;
        uint8_t frontBars;
        uint8_t rearBars;
        uint8_t flags; // FLAG_* bitfield

        // Secondary alert context — band BAND_NONE means no secondary
        Band secBand;
        Direction secDir;
        uint32_t secFreqMHz;
        uint8_t secFrontBars;
        uint8_t secRearBars;

        // Third alert context — band BAND_NONE means none
        Band thirdBand;
        Direction thirdDir;
        uint32_t thirdFreqMHz;
        uint8_t thirdFrontBars;
        uint8_t thirdRearBars;

        char bogeyChar;

        // Status overrides (-1 keeps the previous value)
        int8_t modeChar;    // 'A', 'l', 'L', 0=none, -1=don't change
        int8_t profileSlot; // 0-2 or -1=don't change

        // ALP simulation: alpState < 0 means don't change
        int8_t alpState;   // AlpState enum cast, -1=don't change
        int8_t alpHbByte1; // Heartbeat byte1 for LISTENING sub-state

        // OBD simulation: obdState < 0 means don't change
        // 0=off, 1=connected, 2=scanning, -1=don't change
        int8_t obdState;

        // BLE proxy: bleState < 0 means don't change
        // 0=off, 1=advertising, 2=connected, -1=don't change
        int8_t bleState;

        // Volume override: < 0 means don't change
        int8_t mainVolume;
        int8_t muteVolume;

        // ALP gun abbreviation (nullptr = no override / clear)
        const char* alpGunAbbrev;
    };

    struct PreviewCarryState {
        int8_t modeChar = 0;
        int8_t profileSlot = 0;
        int8_t alpState = 0;
        int8_t alpHbByte1 = 0;
        int8_t obdState = 0;
        int8_t bleState = 0;
        int8_t mainVolume = 5;
        int8_t muteVolume = 0;
    };

    static const PreviewStep STEPS[];
    static const int STEP_COUNT;

    static constexpr uint32_t STEP_DURATION_MS = 2000; // 2 seconds per step
    static constexpr uint32_t PREVIEW_TAIL_MS = 600;   // Extra time after last step

    V1Display* display_ = nullptr;
    RuntimePresentationSource* presentation_ = nullptr;

    bool previewActive_ = false;
    bool previewEnded_ = false;
    unsigned long previewStartMs_ = 0;
    unsigned long previewDurationMs_ = 0;
    bool loopSequence_ = false;
    int currentStep_ = -1;
    PreviewCarryState carry_{};

    void applyCarryState(const PreviewStep& step);
    void renderStep(const PreviewStep& step);
    bool blinkRefreshDue(unsigned long nowMs) const;
};
