#include "wifi_audio_api_service.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>

#include <ArduinoJson.h>

#include "../../audio_settings_json.h"
#include "wifi_api_response.h"
#include "wifi_json_document.h"
#include "wifi_quiet_settings_fields.h"

namespace WifiAudioApiService {

namespace {

bool parseIntStrict(const String& raw, int& value) {
    errno = 0;
    char* end = nullptr;
    const long parsed = std::strtol(raw.c_str(), &end, 10);
    if (errno != 0 || !end || end == raw.c_str() || *end != '\0' || parsed < INT_MIN || parsed > INT_MAX) {
        return false;
    }
    value = static_cast<int>(parsed);
    return true;
}

} // namespace

void handleApiGet(WebServer& server, const Runtime& runtime) {
    if (!runtime.getSettings) {
        server.send(500, "application/json", "{\"error\":\"Settings unavailable\"}");
        return;
    }

    const V1Settings& settings = runtime.getSettings(runtime.ctx);

    WifiJson::Document doc;
    AudioSettingsJson::append(doc, settings);

    WifiApiResponse::sendJsonDocument(server, 200, doc);
}

void handleApiSave(WebServer& server, const Runtime& runtime) {
    if (runtime.checkRateLimit && !runtime.checkRateLimit(runtime.ctx))
        return;

    if (!runtime.getSettings || !runtime.applySettingsUpdate) {
        server.send(500, "application/json", "{\"error\":\"Settings unavailable\"}");
        return;
    }

    Serial.println("[HTTP] POST /api/audio/settings");

    AudioSettingsUpdate update;

    if (server.hasArg("voiceAlertMode")) {
        int mode = 0;
        if (!parseIntStrict(server.arg("voiceAlertMode"), mode)) {
            server.send(400, "application/json", "{\"success\":false,\"error\":\"invalid_voice_alert_mode\"}");
            return;
        }
        mode = std::max(0, std::min(mode, 3));
        update.hasVoiceAlertMode = true;
        update.voiceAlertMode = static_cast<VoiceAlertMode>(mode);
    }
    WifiQuietSettingsFields::parseFlag(server, "voiceDirectionEnabled", update.hasVoiceDirectionEnabled, update.voiceDirectionEnabled);
    WifiQuietSettingsFields::parseFlag(server, "announceBogeyCount", update.hasAnnounceBogeyCount, update.announceBogeyCount);
    WifiQuietSettingsFields::parseFlag(server, "muteVoiceIfVolZero", update.hasMuteVoiceIfVolZero, update.muteVoiceIfVolZero);
    if (server.hasArg("voiceVolume")) {
        int volume = 0;
        if (!parseIntStrict(server.arg("voiceVolume"), volume)) {
            server.send(400, "application/json", "{\"success\":false,\"error\":\"invalid_voice_volume\"}");
            return;
        }
        volume = std::max(0, std::min(volume, 100));
        update.hasVoiceVolume = true;
        update.voiceVolume = static_cast<uint8_t>(volume);
    }
    WifiQuietSettingsFields::parseFlag(server, "announceSecondaryAlerts", update.hasAnnounceSecondaryAlerts, update.announceSecondaryAlerts);
    WifiQuietSettingsFields::parseFlag(server, "secondaryLaser", update.hasSecondaryLaser, update.secondaryLaser);
    WifiQuietSettingsFields::parseFlag(server, "secondaryKa", update.hasSecondaryKa, update.secondaryKa);
    WifiQuietSettingsFields::parseFlag(server, "secondaryK", update.hasSecondaryK, update.secondaryK);
    WifiQuietSettingsFields::parseFlag(server, "secondaryX", update.hasSecondaryX, update.secondaryX);
    WifiQuietSettingsFields::parse(server, update, true);

    const SettingsPersistResult result = runtime.applySettingsUpdate(update, runtime.ctx);
    if (!result.success) {
        server.send(500, "application/json", "{\"success\":false,\"error\":\"settings_persist_failed\"}");
        return;
    }

    if (update.hasVoiceVolume && runtime.setAudioVolume) {
        runtime.setAudioVolume(update.voiceVolume, runtime.ctx);
    }

    server.send(200, "application/json", "{\"success\":true}");
}

} // namespace WifiAudioApiService
