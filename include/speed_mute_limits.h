#pragma once

#include <algorithm>
#include <cstdint>

namespace SpeedMute {
struct Range {
    int min, max, initial;

    constexpr uint8_t clamp(int value) const {
        return static_cast<uint8_t>(std::clamp(value, min, max));
    }
};

// The web build reads the same bounds for its sliders.
inline constexpr Range thresholdMph{5, 60, 25};
inline constexpr Range hysteresisMph{1, 10, 3};
inline constexpr Range volume{0, 9, 0};

// Invalid detector levels historically reset to zero instead of saturating.
constexpr uint8_t volumeOrDefault(int value) {
    return static_cast<uint8_t>(value >= volume.min && value <= volume.max ? value : volume.initial);
}
} // namespace SpeedMute
