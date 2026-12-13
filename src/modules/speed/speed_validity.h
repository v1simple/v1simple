#pragma once

namespace SpeedValidity {
inline constexpr float MAX_VALID_SPEED_MPH = 250.0f;

constexpr bool isValidMph(float mph) {
    // Both comparisons must pass, so NaN and infinities are rejected too.
    return mph >= 0.0f && mph <= MAX_VALID_SPEED_MPH;
}
} // namespace SpeedValidity
