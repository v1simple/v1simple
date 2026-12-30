#pragma once

#include <cstdint>
#include "speed_mute_limits.h"

struct SpeedMuteSettings {
    bool enabled = false;
    uint8_t thresholdMph = SpeedMute::thresholdMph.initial;
    uint8_t hysteresisMph = SpeedMute::hysteresisMph.initial;
    uint8_t v1Volume = SpeedMute::volume.initial;
    bool voice = true;
};

struct SpeedMuteDecision {
    bool shouldMute = false;
};

struct SpeedMuteState {
    // A knob override survives lost speed until the next real release.
    uint32_t volumeEpisode = 0;
    bool volumeEpisodeOpen = false;
    bool muteActive = false;
    bool debouncing = true; // Apply the delay at startup too.
    uint32_t lastTransitionMs = 0;
};

class SpeedMuteModule {
  public:
    void begin(bool enabled, uint8_t thresholdMph, uint8_t hysteresisMph, uint8_t v1Volume = SpeedMute::volume.initial, bool voice = true);

    void syncSettings(bool enabled, uint8_t thresholdMph, uint8_t hysteresisMph, uint8_t v1Volume = SpeedMute::volume.initial,
                      bool voice = true);

    SpeedMuteDecision update(float speedMph, bool speedValid, uint32_t nowMs);

    const SpeedMuteSettings& getSettings() const { return settings_; }
    const SpeedMuteState& getState() const { return state_; }

  private:
    SpeedMuteSettings settings_;
    SpeedMuteState state_;
};
