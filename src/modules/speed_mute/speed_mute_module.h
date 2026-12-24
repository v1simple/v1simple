#pragma once

#include <cstdint>

struct SpeedMuteSettings {
    bool enabled = false;
    uint8_t thresholdMph = 25;
    uint8_t hysteresisMph = 3;
    uint8_t v1Volume = 0;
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
    void begin(bool enabled, uint8_t thresholdMph, uint8_t hysteresisMph, uint8_t v1Volume = 0, bool voice = true);

    void syncSettings(bool enabled, uint8_t thresholdMph, uint8_t hysteresisMph, uint8_t v1Volume = 0,
                      bool voice = true);

    SpeedMuteDecision update(float speedMph, bool speedValid, uint32_t nowMs);

    const SpeedMuteSettings& getSettings() const { return settings_; }
    const SpeedMuteState& getState() const { return state_; }

  private:
    SpeedMuteSettings settings_;
    SpeedMuteState state_;
};
