#include "speed_source_selector.h"

#include "../gps/gps_runtime_status.h"

#ifndef UNIT_TEST
#include "../obd/obd_runtime_module.h"
#include "../gps/gps_runtime_module.h"
#endif
// In UNIT_TEST builds, native fixtures provide minimal runtime-module stubs
// before including this translation unit.

void SpeedSourceSelector::begin(ObdRuntimeModule* obd, bool obdEnabled, GpsRuntimeModule* gps, bool gpsEnabled) {
    obd_ = obd;
    gps_ = gps;
    syncEnabledInputs(obdEnabled, gpsEnabled);
    selectedSpeed_ = SpeedSelection{};
}

void SpeedSourceSelector::syncEnabledInputs(bool obdEnabled, bool gpsEnabled) {
    obdEnabled_ = obdEnabled;
    gpsEnabled_ = gpsEnabled;
}

SpeedSelectorStatus SpeedSourceSelector::snapshotAt(uint32_t nowMs) const {
    SpeedSelectorStatus status;
    float mph = 0.0f;
    uint32_t timestamp = 0;
    if (obdEnabled_ && obd_ && obd_->getFreshSpeed(nowMs, mph, timestamp) && SpeedValidity::isValidMph(mph)) {
        status.selected = {SpeedSource::OBD, mph, timestamp, nowMs - timestamp, true};
    }

    status.gpsFresh = gpsEnabled_ && gps_ && gps_->getFreshSpeed(nowMs, mph, timestamp) &&
                      SpeedValidity::isValidMph(mph);
    if (status.selected.valid || !status.gpsFresh) return status;

    // GPS is the fallback and requires both a fresh speed and a good fix.
    const GpsRuntimeStatus fix = gps_->snapshot(nowMs);
    if (fix.qualityFresh && fix.stableHasFix && fix.satellites >= GPS_MIN_SATELLITES &&
        fix.hdop > 0.0f && fix.hdop <= GPS_MAX_HDOP) {
        status.selected = {SpeedSource::GPS, mph, timestamp, nowMs - timestamp, true};
    }
    return status;
}

void SpeedSourceSelector::update(uint32_t nowMs) {
    selectedSpeed_ = snapshotAt(nowMs).selected;
}
