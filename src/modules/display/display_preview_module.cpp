// Focused native tests include this translation unit directly against their
// mock display. Compile it only when that test explicitly requests it.
#if !defined(UNIT_TEST) || defined(V1_INCLUDE_DISPLAY_PREVIEW_MODULE_IMPL)

#include "display_preview_module.h"

#include "display_layout.h"
#include "modules/alp/alp_runtime_module.h" // AlpState enum

#include <algorithm>
#include <cstdio>

// Two-second steps cover band/direction, multi-alert cards, ALP, and status
// indicators. Entries carry primary, secondary, and third alerts followed by
// status and preview-override state.

#define NO_SEC BAND_NONE, DIR_NONE, 0, 0, 0
#define NO_THIRD BAND_NONE, DIR_NONE, 0, 0, 0
#define NO_CHG -1  // Don't change carry-forward state

const DisplayPreviewModule::PreviewStep DisplayPreviewModule::STEPS[] = {

    // Band/direction sweep; counter symbols cover the decoder's glyph domain.

    // X band (10.525 GHz) — front, side, rear
    {BAND_X, DIR_FRONT, 10525, 2, 0, FLAG_NONE, NO_SEC, NO_THIRD, '0', 'A',
     0, // bogey=0 | mode=All Bogeys | profile=Default
     NO_CHG, NO_CHG, NO_CHG, NO_CHG, 5, 0, nullptr},

    {BAND_X, DIR_SIDE, 10525, 4, 0, FLAG_NONE, NO_SEC, NO_THIRD, '6', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, nullptr},

    {BAND_X, DIR_REAR, 10525, 0, 5, FLAG_NONE, NO_SEC, NO_THIRD, '7', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, nullptr},

    // K band (24.150 GHz) — front, side, rear
    {BAND_K, DIR_FRONT, 24150, 3, 0, FLAG_NONE, NO_SEC, NO_THIRD, '8', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, nullptr},

    {BAND_K, DIR_SIDE, 24150, 5, 0, FLAG_NONE, NO_SEC, NO_THIRD, '9', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, nullptr},

    {BAND_K, DIR_REAR, 24150, 0, 6, FLAG_NONE, NO_SEC, NO_THIRD, '&', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, nullptr},

    // Ka band (33.800 GHz) — front, side, rear
    {BAND_KA, DIR_FRONT, 33800, 2, 0, FLAG_NONE, NO_SEC, NO_THIRD, 'u', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, nullptr},

    {BAND_KA, DIR_SIDE, 33800, 4, 0, FLAG_NONE, NO_SEC, NO_THIRD, 'C', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, nullptr},

    {BAND_KA, DIR_REAR, 33800, 0, 6, FLAG_NONE, NO_SEC, NO_THIRD, 'U', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, nullptr},

    // Ka band (34.700 GHz) — front, side, rear
    {BAND_KA, DIR_FRONT, 34700, 3, 0, FLAG_NONE, NO_SEC, NO_THIRD, '#', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, nullptr},

    {BAND_KA, DIR_SIDE, 34700, 5, 0, FLAG_NONE, NO_SEC, NO_THIRD, 'c', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, nullptr},

    {BAND_KA, DIR_REAR, 34700, 0, 5, FLAG_NONE, NO_SEC, NO_THIRD, 'd', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, nullptr},

    // Ka band (35.500 GHz) — front, side, rear
    {BAND_KA, DIR_FRONT, 35500, 4, 0, FLAG_NONE, NO_SEC, NO_THIRD, 'F', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, nullptr},

    {BAND_KA, DIR_SIDE, 35500, 6, 0, FLAG_NONE, NO_SEC, NO_THIRD, 'A', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, nullptr},

    {BAND_KA, DIR_REAR, 35500, 0, 6, FLAG_FLASH_ARROW, NO_SEC, NO_THIRD, 'E', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, NO_CHG, nullptr},

    // Laser — front, side, rear (no frequency, full bars)
    {BAND_LASER, DIR_FRONT, 0, 6, 0, FLAG_NONE, NO_SEC, NO_THIRD, 'b', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, nullptr},

    {BAND_LASER, DIR_SIDE, 0, 6, 0, FLAG_NONE, NO_SEC, NO_THIRD, '1', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, nullptr},

    {BAND_LASER, DIR_REAR, 0, 0, 6, FLAG_NONE, NO_SEC, NO_THIRD, '1', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, nullptr},

    // Multi-alert cards.

    // Ka 34.700 front (priority) + K 24.150 side (full six-cell card from VR 8)
    {BAND_KA,  DIR_FRONT, 34700,  5,      0,      FLAG_NONE, BAND_K, DIR_SIDE, 24150,  8,      0,
     NO_THIRD, '2',       NO_CHG, NO_CHG, NO_CHG, NO_CHG,    NO_CHG, NO_CHG,   NO_CHG, NO_CHG, nullptr},

    // Ka 35.500 rear (priority) + K 24.150 front (card)
    {BAND_KA,  DIR_REAR, 35500,  0,      6,      FLAG_NONE, BAND_K, DIR_FRONT, 24150,  4,      0,
     NO_THIRD, '2',      NO_CHG, NO_CHG, NO_CHG, NO_CHG,    NO_CHG, NO_CHG,    NO_CHG, NO_CHG, nullptr},

    // Ka 34.700 front (priority) + Ka 35.500 rear (card) + X 10.525 side (card)
    {BAND_KA, DIR_FRONT, 34700, 6,   0,      FLAG_NONE, BAND_KA, DIR_REAR, 35500,  0,      4,      BAND_X, DIR_SIDE,
     10525,   2,         0,     '3', NO_CHG, NO_CHG,    NO_CHG,  NO_CHG,   NO_CHG, NO_CHG, NO_CHG, NO_CHG, nullptr},

    // Ka 33.800 front (priority, MUTED) + K 24.150 rear (card)
    {BAND_KA,  DIR_FRONT, 33800,  4,      0,      FLAG_MUTED, BAND_K, DIR_REAR, 24150,  0,      3,
     NO_THIRD, '2',       NO_CHG, NO_CHG, NO_CHG, NO_CHG,     NO_CHG, NO_CHG,   NO_CHG, NO_CHG, nullptr},

    // Photo radar is a K-band row with a nonzero Photo type, per the VR ESP libraries.
    {BAND_K,   DIR_FRONT, 24125,  5,      0,      FLAG_PHOTO, BAND_K, DIR_SIDE, 24150,  3,      0,
     NO_THIRD, 'P',       NO_CHG, NO_CHG, NO_CHG, NO_CHG,     NO_CHG, NO_CHG,   NO_CHG, NO_CHG, nullptr},

    // Junk K: K 24.199 front (priority) — bogey=J
    {BAND_K, DIR_FRONT, 24199, 2, 0, FLAG_NONE, NO_SEC, NO_THIRD, 'J', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, nullptr},

    // Multiple X bogeys — distinct frequencies keep the two
    // secondary sources separate under the card renderer's identity window.
    {BAND_X, DIR_FRONT, 10525, 3,   0,      FLAG_NONE, BAND_X, DIR_SIDE, 10515,  2,      0,      BAND_X, DIR_REAR,
     10535,  0,         1,     '5', NO_CHG, NO_CHG,    NO_CHG, NO_CHG,   NO_CHG, NO_CHG, NO_CHG, NO_CHG, nullptr},

    // ALP states with a Ka backdrop.

    // ALP OFF
    {BAND_KA, DIR_FRONT, 35500, 4, 0, FLAG_NONE, NO_SEC, NO_THIRD, '1', NO_CHG, NO_CHG,
     static_cast<int8_t>(AlpState::OFF), 0x00, NO_CHG, NO_CHG, NO_CHG, NO_CHG, nullptr},

    // ALP IDLE
    {BAND_KA, DIR_FRONT, 35500, 4, 0, FLAG_NONE, NO_SEC, NO_THIRD, '1', NO_CHG, NO_CHG,
     static_cast<int8_t>(AlpState::IDLE), 0x00, NO_CHG, NO_CHG, NO_CHG, NO_CHG, nullptr},

    // ALP LISTENING warm-up
    {BAND_KA, DIR_FRONT, 35500, 4, 0, FLAG_NONE, NO_SEC, NO_THIRD, '1', NO_CHG, NO_CHG,
     static_cast<int8_t>(AlpState::LISTENING), 0x02, NO_CHG, NO_CHG, NO_CHG, NO_CHG, nullptr},

    // ALP LISTENING DLI active
    {BAND_KA, DIR_FRONT, 35500, 4, 0, FLAG_NONE, NO_SEC, NO_THIRD, '1', NO_CHG, NO_CHG,
     static_cast<int8_t>(AlpState::LISTENING), 0x03, NO_CHG, NO_CHG, NO_CHG, NO_CHG, nullptr},

    // ALP LISTENING LID active
    {BAND_KA, DIR_FRONT, 35500, 5, 0, FLAG_NONE, NO_SEC, NO_THIRD, '1', NO_CHG, NO_CHG,
     static_cast<int8_t>(AlpState::LISTENING), 0x04, NO_CHG, NO_CHG, NO_CHG, NO_CHG, nullptr},

    // ALP ALERT_ACTIVE + Laser front + gun "truSPd" override
    {BAND_LASER, DIR_FRONT, 0, 6, 0, FLAG_NONE, NO_SEC, NO_THIRD, '1', NO_CHG, NO_CHG,
     static_cast<int8_t>(AlpState::ALERT_ACTIVE), 0x01, NO_CHG, NO_CHG, NO_CHG, NO_CHG, "truSPd"},

    // ALP NOISE_WINDOW + Laser front + gun "drgEYE" override
    {BAND_LASER, DIR_FRONT, 0, 6, 0, FLAG_NONE, NO_SEC, NO_THIRD, '1', NO_CHG, NO_CHG,
     static_cast<int8_t>(AlpState::NOISE_WINDOW), 0x01, NO_CHG, NO_CHG, NO_CHG, NO_CHG, "drgEYE"},

    // ALP TEARDOWN — re-alert after alert
    {BAND_KA, DIR_FRONT, 35500, 3, 0, FLAG_NONE, NO_SEC, NO_THIRD, '1', NO_CHG, NO_CHG,
     static_cast<int8_t>(AlpState::TEARDOWN), 0x00, NO_CHG, NO_CHG, NO_CHG, NO_CHG, nullptr},

    // ALP back to LID active — clear gun override
    {BAND_KA, DIR_FRONT, 35500, 4, 0, FLAG_NONE, NO_SEC, NO_THIRD, '1', NO_CHG, NO_CHG,
     static_cast<int8_t>(AlpState::LISTENING), 0x04, NO_CHG, NO_CHG, NO_CHG, NO_CHG, nullptr},

    // Status indicators.

    // OBD connected + BLE proxy advertising
    {BAND_KA, DIR_FRONT, 34700, 4, 0, FLAG_NONE, NO_SEC, NO_THIRD, '1', 'A', 0, static_cast<int8_t>(AlpState::OFF),
     0x00,
     1, // OBD connected
     1, // BLE advertising
     7, 2, nullptr},

    // OBD scanning + BLE proxy client connected
    {BAND_KA, DIR_FRONT, 34700, 5, 0, FLAG_NONE, NO_SEC, NO_THIRD, '1', NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     2, // OBD scanning
     2, // BLE client connected
     NO_CHG, NO_CHG, nullptr},

    // OBD off + BLE off — mode=Logic ('l')
    {BAND_KA, DIR_SIDE, 34700, 4, 0, FLAG_NONE, NO_SEC, NO_THIRD, '1', 'l', NO_CHG, NO_CHG, NO_CHG,
     0, // OBD off
     0, // BLE off
     NO_CHG, NO_CHG, nullptr},

    // Mode=Advanced Logic ('L') + profile=Highway
    {BAND_KA, DIR_FRONT, 35500, 6, 0, FLAG_NONE, NO_SEC, NO_THIRD, '1', 'L', 1, // Advanced Logic | Highway profile
     NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, nullptr},

    // Profile=Comfort + volume 9/5
    {BAND_K, DIR_FRONT, 24150, 3, 0, FLAG_NONE, NO_SEC, NO_THIRD, '1', 'A', 2, // All Bogeys | Comfort profile
     NO_CHG, NO_CHG, NO_CHG, NO_CHG, 9, 5, nullptr},

    // Muted alert + volume 0/0
    {BAND_KA, DIR_FRONT, 34700, 5, 0, FLAG_MUTED, NO_SEC, NO_THIRD, '1', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     0, 0, nullptr},

    // Bogey counter cycle: '2' with direction breakdown
    {BAND_KA, DIR_FRONT, 35500,  5,        0,   FLAG_NONE, BAND_K, DIR_REAR,
     24150,   0,         3,      NO_THIRD, '2', 'A',       0, // Back to default profile
     NO_CHG,  NO_CHG,    NO_CHG, NO_CHG,   5,   0,         nullptr},

    // Bogey counter: '4' — two distinct secondary cards
    {BAND_X, DIR_FRONT, 10525, 2,   0,      FLAG_NONE, BAND_X, DIR_SIDE, 10515,  1,      0,      BAND_X, DIR_REAR,
     10535,  0,         1,     '4', NO_CHG, NO_CHG,    NO_CHG, NO_CHG,   NO_CHG, NO_CHG, NO_CHG, NO_CHG, nullptr},

    // Bogey counter: 'L' (Advanced Logic)
    {BAND_KA, DIR_FRONT, 34700, 6, 0, FLAG_FLASH_ARROW | FLAG_FLASH_BAND, NO_SEC, NO_THIRD, 'L', 'L', NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, nullptr},

    // One segment is the weakest alert.
    {BAND_KA, DIR_FRONT, 34700, 1, 0, FLAG_NONE, NO_SEC, NO_THIRD, '1', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, nullptr},

    // 6 fills all six segments in V1Simple's preview meter.
    {BAND_KA, DIR_FRONT, 34700, 6, 0, FLAG_NONE, NO_SEC, NO_THIRD, '1', NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG, NO_CHG,
     NO_CHG, NO_CHG, nullptr},

    // Final frame: clean single Ka alert, all indicators normal
    {BAND_KA, DIR_FRONT, 35500, 6, 0, FLAG_NONE, NO_SEC, NO_THIRD, '1', 'A', 0, static_cast<int8_t>(AlpState::OFF),
     0x00, 0, 0, // OBD off | BLE off
     5, 0, nullptr},
};

const int DisplayPreviewModule::STEP_COUNT =
    sizeof(DisplayPreviewModule::STEPS) / sizeof(DisplayPreviewModule::STEPS[0]);

void DisplayPreviewModule::begin(V1Display* disp, RuntimePresentationSource& presentation) {
    presentation_ = &presentation;
    display_ = disp;
}

void DisplayPreviewModule::requestHold(uint32_t durationMs) {
    previewActive_ = true;
    previewStartMs_ = millis();
    const uint32_t autoDurationMs = (static_cast<uint32_t>(STEP_COUNT) * STEP_DURATION_MS) + PREVIEW_TAIL_MS;
    // Zero duration runs the full sequence; caller-owned holds must release
    // display ownership at their requested deadline.
    previewDurationMs_ = (durationMs == 0) ? autoDurationMs : durationMs;
    loopSequence_ = (durationMs != 0) && (durationMs > autoDurationMs);
    currentStep_ = -1;
    previewEnded_ = false;
    carry_ = {};
}

void DisplayPreviewModule::cancel() {
    if (previewActive_) {
        previewActive_ = false;
        previewEnded_ = true;
    }
}

bool DisplayPreviewModule::consumeEnded() {
    if (previewEnded_) {
        previewEnded_ = false;
        return true;
    }
    return false;
}

void DisplayPreviewModule::applyCarryState(const PreviewStep& step) {
    if (step.modeChar != NO_CHG)
        carry_.modeChar = step.modeChar;
    if (step.profileSlot != NO_CHG)
        carry_.profileSlot = step.profileSlot;
    if (step.alpState != NO_CHG) {
        carry_.alpState = step.alpState;
        carry_.alpHbByte1 = step.alpHbByte1;
    }
    if (step.obdState != NO_CHG)
        carry_.obdState = step.obdState;
    if (step.bleState != NO_CHG)
        carry_.bleState = step.bleState;
    if (step.mainVolume != NO_CHG)
        carry_.mainVolume = step.mainVolume;
    if (step.muteVolume != NO_CHG)
        carry_.muteVolume = step.muteVolume;
}

void DisplayPreviewModule::update() {
    if (!previewActive_ || !display_)
        return;

    unsigned long now = millis();
    unsigned long elapsed = now - previewStartMs_;

    if (elapsed >= previewDurationMs_) {
        previewActive_ = false;
        previewEnded_ = true;
        return;
    }

    // Short/manual previews run once; longer holds cycle through the table.
    int targetStep = static_cast<int>(elapsed / STEP_DURATION_MS);
    if (!loopSequence_ && targetStep >= STEP_COUNT)
        targetStep = STEP_COUNT - 1;

    // Carry skipped status changes forward, but draw only the current step.
    if (targetStep > currentStep_) {
        for (int i = currentStep_ + 1; i <= targetStep; ++i)
            applyCarryState(STEPS[i % STEP_COUNT]);
        currentStep_ = targetStep;
    } else if (!blinkRefreshDue(now)) {
        return;
    }
    renderStep(STEPS[currentStep_ % STEP_COUNT]);
}

bool DisplayPreviewModule::blinkRefreshDue(unsigned long nowMs) const {
    const PreviewStep& step = STEPS[currentStep_ % STEP_COUNT];
    if (!(step.flags & (FLAG_FLASH_ARROW | FLAG_FLASH_BAND)))
        return false;

    // The renderer owns the blink phase. A zero timestamp means it has not started.
    const unsigned long lastToggle = display_->getLastBlinkToggleMs();
    return lastToggle != 0 && nowMs - lastToggle >= V1Display::getBlinkIntervalMs();
}

void DisplayPreviewModule::renderStep(const PreviewStep& step) {
    RenderFrame frame;
    frame.primaryKind = RenderFramePrimaryKind::V1_LIVE;
    AlertData& primary = frame.v1Priority;
    primary = AlertData::create(step.band, step.dir, step.frontBars, step.rearBars, step.freqMHz,
                                step.band != BAND_NONE, true);
    if ((step.flags & FLAG_PHOTO) && primary.band == BAND_K)
        primary.photoType = 1;

    DisplayState& state = frame.primaryState;
    state.activeBands = static_cast<uint8_t>(step.band);
    auto addCard = [&](Band band, Direction dir, uint32_t freq, uint8_t front, uint8_t rear) {
        if (band == BAND_NONE)
            return;
        frame.cards[frame.cardCount++].v1Alert = AlertData::create(band, dir, front, rear, freq);
        state.activeBands |= static_cast<uint8_t>(band);
    };
    addCard(step.secBand, step.secDir, step.secFreqMHz, step.secFrontBars, step.secRearBars);
    addCard(step.thirdBand, step.thirdDir, step.thirdFreqMHz, step.thirdFrontBars, step.thirdRearBars);

    state.arrows = step.dir;
    state.priorityArrow = step.dir;
    state.signalBars = std::min<uint8_t>(DisplayLayout::MAIN_SIGNAL_BAR_COUNT, std::max(step.frontBars, step.rearBars));
    state.muted = (step.flags & FLAG_MUTED) != 0;
    state.displayOn = true;
    state.hasDisplayOn = true;
    state.hasVolumeData = true;
    state.mainVolume = carry_.mainVolume;
    state.muteVolume = carry_.muteVolume;
    if (carry_.modeChar > 0) {
        state.modeChar = static_cast<char>(carry_.modeChar);
        state.hasMode = true;
    }
    // V1 packs the three direction bits into the high bits of the flash byte.
    if (step.flags & FLAG_FLASH_ARROW)
        state.flashBits = static_cast<uint8_t>(step.dir << 5);
    if (step.flags & FLAG_FLASH_BAND)
        state.bandFlashBits = static_cast<uint8_t>(step.band);
    state.bogeyCounterChar = step.bogeyChar;
    state.hasPhotoAlert = primary.photoType != 0;

    frame.context = state;
    const AlpState alpState = static_cast<AlpState>(carry_.alpState);
    frame.alpPrimary.active = alpState == AlpState::ALERT_ACTIVE || alpState == AlpState::NOISE_WINDOW ||
                              alpState == AlpState::TEARDOWN;

    // Selection is an event, including same-slot blink paints; the renderer
    // changes its reveal timestamp only when the selected slot changes.
    display_->setProfileIndicatorSlot(carry_.profileSlot, static_cast<uint32_t>(millis()));
    auto inputs = presentation_->captureForPaint();
    inputs.status.alpEnabled = alpState != AlpState::OFF;
    inputs.status.alpState = static_cast<uint8_t>(alpState);
    inputs.status.alpHeartbeat = carry_.alpHbByte1;
    inputs.status.obdEnabled = carry_.obdState == 1 || carry_.obdState == 2;
    inputs.status.obdConnected = carry_.obdState == 1;
    inputs.status.obdScanInProgress = carry_.obdState == 2;
    inputs.status.obdManualScanPending = false;
    inputs.status.bleProxyEnabled = carry_.bleState == 1 || carry_.bleState == 2;
    inputs.status.bleProxyClientConnected = carry_.bleState == 2;
    inputs.status.bleReceiving = true;
    // This synthetic badge observation is fresh; preserve the original real
    // transport sample/RSSI timestamp and its zero-is-invalid rule separately.
    inputs.status.bleBadgeSampledAtMs = inputs.nowMs != 0 ? inputs.nowMs : UINT32_MAX;
    inputs.status.hasGunLabel = step.alpGunAbbrev != nullptr;
    inputs.status.gunLabelLidActive = true;
    snprintf(inputs.status.gunLabel, sizeof(inputs.status.gunLabel), "%s",
             step.alpGunAbbrev ? step.alpGunAbbrev : "");
    display_->renderFrame(frame, inputs.context(CardPersistencePolicy::PreviewImmediate));
}

#endif // !UNIT_TEST || V1_INCLUDE_DISPLAY_PREVIEW_MODULE_IMPL
