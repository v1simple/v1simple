#pragma once

// Live V1 input, with no ALP, persisted alerts or display scheduling.
// Route rows through the production composer and voice adapter; the expected
// phrases and playback counts in these suites remain independent.
#include "../../src/modules/display/render_frame_composer.cpp"
#include "../../src/modules/voice/runtime_voice_observation.h"

inline V1VoiceObservation fixtureVoiceObservation(PacketParser& parser, const V1BLEClient& ble) {
    V1Snapshot input;
    input.state = parser.getDisplayState();
    input.hasDisplayRadar = parser.hasDisplayRadar();
    if (parser.hasCurrentAlertDetails()) {
        input.hasRenderablePriority = parser.getRenderablePriorityAlert(input.priority);
        if (parser.canPresentRadarTable()) {
            input.alerts = parser.getAllAlerts().data();
            input.alertCount = static_cast<int>(parser.getAlertCount());
        }
    }
    const auto frame = RenderFrameComposer{}.compose(input, AlpSnapshot{});
    return makeV1VoiceObservation(frame, parser.alertLifetime(), ble.isProxyClientConnected());
}

inline VoiceSettings fixtureVoiceSettings(const V1Settings& settings) {
    return {settings.voiceAlertMode, settings.voiceDirectionEnabled, settings.announceBogeyCount};
}
