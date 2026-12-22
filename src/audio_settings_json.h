#pragma once

#include <ArduinoJson.h>

#include "settings_types.h"

namespace AudioSettingsJson {

inline void appendQuiet(JsonDocument& doc, const V1Settings& settings, bool includeSpeedMuteVoice) {
    doc["alertVolumeFadeEnabled"] = settings.alertVolumeFadeEnabled;
    doc["alertVolumeFadeDelaySec"] = settings.alertVolumeFadeDelaySec;
    doc["alertVolumeFadeVolume"] = settings.alertVolumeFadeVolume;
    doc["speedMuteEnabled"] = settings.speedMuteEnabled;
    doc["speedMuteThresholdMph"] = settings.speedMuteThresholdMph;
    doc["speedMuteHysteresisMph"] = settings.speedMuteHysteresisMph;
    doc["speedMuteVolume"] = settings.speedMuteVolume;
    if (includeSpeedMuteVoice) {
        doc["speedMuteVoice"] = settings.speedMuteVoice;
    }
    doc["stealthEnabled"] = settings.stealthEnabled;
}

// The audio endpoint and backups use the same fields in the same order.
inline void append(JsonDocument& doc, const V1Settings& settings) {
    doc["voiceAlertMode"] = static_cast<int>(settings.voiceAlertMode);
    doc["voiceDirectionEnabled"] = settings.voiceDirectionEnabled;
    doc["announceBogeyCount"] = settings.announceBogeyCount;
    doc["muteVoiceIfVolZero"] = settings.muteVoiceIfVolZero;
    doc["voiceVolume"] = settings.voiceVolume;
    doc["announceSecondaryAlerts"] = settings.announceSecondaryAlerts;
    doc["secondaryLaser"] = settings.secondaryLaser;
    doc["secondaryKa"] = settings.secondaryKa;
    doc["secondaryK"] = settings.secondaryK;
    doc["secondaryX"] = settings.secondaryX;
    appendQuiet(doc, settings, true);
}

} // namespace AudioSettingsJson
