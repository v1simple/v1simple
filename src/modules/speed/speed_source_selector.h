#pragma once

#include <Arduino.h>
#include "speed_validity.h"

class ObdRuntimeModule;
class GpsRuntimeModule;

enum class SpeedSource : uint8_t { NONE = 0, GPS = 1, OBD = 3 };

struct SpeedSelection {
    SpeedSource source = SpeedSource::NONE;
    float speedMph = 0.0f;
    uint32_t timestampMs = 0;
    uint32_t ageMs = UINT32_MAX;
    bool valid = false;
};

struct SpeedSelectorStatus {
    SpeedSelection selected;
    bool gpsFresh = false; // A valid speed sample can still lack current fix quality.
};

class SpeedSourceSelector {
  public:
    // GPS "good signal" thresholds — secondary source quality gate.
    static constexpr uint8_t GPS_MIN_SATELLITES = 4;
    static constexpr float GPS_MAX_HDOP = 5.0f;

    void begin(ObdRuntimeModule* obd, bool obdEnabled, GpsRuntimeModule* gps = nullptr, bool gpsEnabled = false);
    void syncEnabledInputs(bool obdEnabled, bool gpsEnabled = false);
    void update(uint32_t nowMs);

    // update() commits the selection once per loop. snapshotAt() evaluates
    // freshness at the requested time without changing that selection.
    SpeedSelectorStatus snapshotAt(uint32_t nowMs) const;
    SpeedSelection selectedSpeed() const { return selectedSpeed_; }

  private:
    bool obdEnabled_ = false;
    bool gpsEnabled_ = false;

    ObdRuntimeModule* obd_ = nullptr;
    GpsRuntimeModule* gps_ = nullptr;

    SpeedSelection selectedSpeed_ = {};
};
