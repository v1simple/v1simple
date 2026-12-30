#pragma once

#include <algorithm>

#include <WebServer.h>

#include "../../settings_types.h"

namespace WifiQuietSettingsFields {

inline void parseFlag(WebServer& server, const char* key, bool& present, bool& value) {
    if (!server.hasArg(key)) return;
    present = true;
    const String raw = server.arg(key);
    value = raw == "true" || raw == "1";
}

inline void parse(WebServer& server, AudioSettingsUpdate& update, bool includeSpeedMuteVoice) {
    parseFlag(server, "alertVolumeFadeEnabled", update.hasAlertVolumeFadeEnabled, update.alertVolumeFadeEnabled);
    if (server.hasArg("alertVolumeFadeDelaySec")) {
        const int delaySec = server.arg("alertVolumeFadeDelaySec").toInt();
        update.hasAlertVolumeFadeDelaySec = true;
        update.alertVolumeFadeDelaySec = static_cast<uint8_t>(std::max(1, std::min(delaySec, 10)));
    }
    if (server.hasArg("alertVolumeFadeVolume")) {
        const int fadeVolume = server.arg("alertVolumeFadeVolume").toInt();
        update.hasAlertVolumeFadeVolume = true;
        update.alertVolumeFadeVolume = static_cast<uint8_t>(std::max(1, std::min(fadeVolume, 9)));
    }
    parseFlag(server, "speedMuteEnabled", update.hasSpeedMuteEnabled, update.speedMuteEnabled);
    if (server.hasArg("speedMuteThresholdMph")) {
        const int threshold = server.arg("speedMuteThresholdMph").toInt();
        update.hasSpeedMuteThresholdMph = true;
        update.speedMuteThresholdMph = SpeedMute::thresholdMph.clamp(threshold);
    }
    if (server.hasArg("speedMuteHysteresisMph")) {
        const int hysteresis = server.arg("speedMuteHysteresisMph").toInt();
        update.hasSpeedMuteHysteresisMph = true;
        update.speedMuteHysteresisMph = SpeedMute::hysteresisMph.clamp(hysteresis);
    }
    if (server.hasArg("speedMuteVolume")) {
        const int volume = server.arg("speedMuteVolume").toInt();
        update.hasSpeedMuteVolume = true;
        update.speedMuteVolume = SpeedMute::volumeOrDefault(volume);
    }
    if (includeSpeedMuteVoice) {
        parseFlag(server, "speedMuteVoice", update.hasSpeedMuteVoice, update.speedMuteVoice);
    }
    parseFlag(server, "stealthEnabled", update.hasStealthEnabled, update.stealthEnabled);
}

} // namespace WifiQuietSettingsFields
