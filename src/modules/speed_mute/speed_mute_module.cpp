#include "speed_mute_module.h"
#include "../speed/speed_validity.h"

static constexpr uint32_t TRANSITION_DEBOUNCE_MS = 1500;

void SpeedMuteModule::begin(bool enabled, uint8_t thresholdMph, uint8_t hysteresisMph, uint8_t v1Volume, bool voice) {
    syncSettings(enabled, thresholdMph, hysteresisMph, v1Volume, voice);
    state_ = {};
}

void SpeedMuteModule::syncSettings(bool enabled, uint8_t thresholdMph, uint8_t hysteresisMph, uint8_t v1Volume,
                                   bool voice) {
    settings_ = {enabled, thresholdMph, hysteresisMph, v1Volume, voice};
}

SpeedMuteDecision SpeedMuteModule::update(float speedMph, bool speedValid, uint32_t nowMs) {
    // Retire the debounce once so a full millis() cycle cannot re-arm it.
    if (state_.debouncing && nowMs - state_.lastTransitionMs >= TRANSITION_DEBOUNCE_MS) {
        state_.debouncing = false;
    }

    // Invalid speed releases the mute immediately, even during debounce.
    const bool valid = settings_.enabled && speedValid && SpeedValidity::isValidMph(speedMph);
    const float releaseMph = settings_.thresholdMph + settings_.hysteresisMph;
    const bool wantMute = valid && speedMph < (state_.muteActive ? releaseMph : settings_.thresholdMph);
    if (wantMute != state_.muteActive && (!valid || !state_.debouncing)) {
        state_.muteActive = wantMute;
        state_.lastTransitionMs = nowMs;
        state_.debouncing = true;
    }

    // Track crossings between detector frames. A speed outage alone must
    // never re-arm automation over the driver's volume choice.
    if (state_.muteActive && !state_.volumeEpisodeOpen) {
        ++state_.volumeEpisode;
        state_.volumeEpisodeOpen = true;
    } else if (!settings_.enabled || (valid && !state_.muteActive && speedMph >= releaseMph)) {
        state_.volumeEpisodeOpen = false;
    }
    return {state_.muteActive};
}
