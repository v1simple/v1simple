// Speed-Aware Muting Module — implementation

#include "speed_mute_module.h"
#include "../speed/speed_validity.h"

#ifndef UNIT_TEST
#include <Arduino.h>
#endif

// Minimum debounce between mute↔unmute transitions (ms).
// Prevents rapid toggling when speed oscillates near threshold.
static constexpr uint32_t TRANSITION_DEBOUNCE_MS = 1500;

// --- Pure decision function ---

SpeedMuteDecision evaluateSpeedMute(const SpeedMuteSettings& settings, const SpeedMuteContext& ctx,
                                    SpeedMuteState& state) {

    SpeedMuteDecision decision;

    // Retire the debounce once so a full millis() cycle cannot re-arm it.
    if (state.debouncing && ctx.nowMs - state.lastTransitionMs >= TRANSITION_DEBOUNCE_MS) {
        state.debouncing = false;
    }

    // Lost or malformed speed always releases a mute immediately.
    if (!settings.enabled || !ctx.speedValid || !SpeedValidity::isValidMph(ctx.speedMph)) {
        if (!settings.enabled) state.volumeEpisodeOpen = false;
        if (state.muteActive) {
            state.muteActive = false;
            state.lastTransitionMs = ctx.nowMs;
            state.debouncing = true;
        }
        return decision;
    }

    // Hysteresis logic:
    //   mute   when speed drops BELOW threshold
    //   unmute when speed reaches (threshold + hysteresis)
    const float muteBelow = static_cast<float>(settings.thresholdMph);
    const float unmuteAbove = static_cast<float>(settings.thresholdMph + settings.hysteresisMph);

    bool wantMute = state.muteActive;
    if (!state.muteActive && ctx.speedMph < muteBelow) {
        wantMute = true;
    } else if (state.muteActive && ctx.speedMph >= unmuteAbove) {
        wantMute = false;
    }

    if (wantMute != state.muteActive && !state.debouncing) {
        state.muteActive = wantMute;
        state.lastTransitionMs = ctx.nowMs;
        state.debouncing = true;
    }

    // Only a real release ends the driver's low-speed interval. Track it
    // here so a crossing between detector frames still re-arms volume.
    if (state.muteActive && !state.volumeEpisodeOpen) {
        ++state.volumeEpisode;
        state.volumeEpisodeOpen = true;
    } else if (!state.muteActive && ctx.speedMph >= unmuteAbove) {
        state.volumeEpisodeOpen = false;
    }

    decision.shouldMute = state.muteActive;
    return decision;
}

// --- Module wrapper ---

void SpeedMuteModule::begin(bool enabled, uint8_t thresholdMph, uint8_t hysteresisMph, uint8_t v1Volume, bool voice) {
    settings_.enabled = enabled;
    settings_.thresholdMph = thresholdMph;
    settings_.hysteresisMph = hysteresisMph;
    settings_.v1Volume = v1Volume;
    settings_.voice = voice;
    state_ = {};
}

void SpeedMuteModule::syncSettings(bool enabled, uint8_t thresholdMph, uint8_t hysteresisMph, uint8_t v1Volume,
                                   bool voice) {
    settings_.enabled = enabled;
    settings_.thresholdMph = thresholdMph;
    settings_.hysteresisMph = hysteresisMph;
    settings_.v1Volume = v1Volume;
    settings_.voice = voice;
}

SpeedMuteDecision SpeedMuteModule::update(float speedMph, bool speedValid, uint32_t nowMs) {
    SpeedMuteContext ctx;
    ctx.speedMph = speedMph;
    ctx.speedValid = speedValid;
    ctx.nowMs = nowMs;
    return evaluateSpeedMute(settings_, ctx, state_);
}
