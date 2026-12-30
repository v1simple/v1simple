#include <unity.h>
#include <algorithm>

#include "../mocks/Arduino.h"
#include "../mocks/WebServer.h"
#include "../mocks/mock_heap_caps_state.h"
#include "../../src/modules/wifi/wifi_audio_api_service.h"
#include "../../src/modules/wifi/wifi_quiet_api_service.h"
#include "../../src/modules/wifi/wifi_settings_api_service.h"
#include "../../src/modules/wifi/wifi_display_colors_api_service.h"
#include "../../src/modules/wifi/wifi_audio_api_service.cpp"
#include "../../src/modules/wifi/wifi_quiet_api_service.cpp"
#include "../../src/modules/wifi/wifi_settings_api_service.cpp"
#include "../../src/modules/wifi/wifi_display_colors_api_service.cpp"

// The settings-persistence suite exercises actual flash diagnostics.
SettingsManager::NvsDiagnostic SettingsManager::getNvsDiagnostic() const { return {}; }

#ifndef ARDUINO
SerialClass Serial;
unsigned long mockMillis = 0;
unsigned long mockMicros = 0;
#endif

namespace {

struct Probe {
    V1Settings settings;
    AudioSettingsUpdate update;
    DeviceSettingsUpdate deviceUpdate;
    DisplaySettingsUpdate displayUpdate;
    int applyCalls = 0;
    int deviceApplyCalls = 0;
    int displayApplyCalls = 0;
    int resetCalls = 0;
    int volumeCalls = 0;
    int brightnessCalls = 0;
    int redrawCalls = 0;
    int previewCalls = 0;
    uint8_t volume = 0;
    bool persistSuccess = true;
};

WifiAudioSettingsRuntime makeRuntime(Probe& probe) {
    WifiAudioSettingsRuntime runtime;
    runtime.ctx = &probe;
    runtime.getSettings = [](void* ctx) -> const V1Settings& { return static_cast<Probe*>(ctx)->settings; };
    runtime.applySettingsUpdate = [](const AudioSettingsUpdate& update, void* ctx) {
        auto* state = static_cast<Probe*>(ctx);
        state->update = update;
        state->applyCalls++;
        return SettingsPersistResult{state->persistSuccess, true, false};
    };
    runtime.setAudioVolume = [](uint8_t volume, void* ctx) {
        auto* state = static_cast<Probe*>(ctx);
        state->volume = volume;
        state->volumeCalls++;
    };
    return runtime;
}

WifiSettingsApiService::Runtime makeDeviceRuntime(Probe& probe) {
    WifiSettingsApiService::Runtime runtime;
    runtime.ctx = &probe;
    runtime.getSettings = [](void* ctx) -> const V1Settings& { return static_cast<Probe*>(ctx)->settings; };
    runtime.applySettingsUpdate = [](const DeviceSettingsUpdate& update, void* ctx) {
        auto* state = static_cast<Probe*>(ctx);
        state->deviceUpdate = update;
        state->deviceApplyCalls++;
        return SettingsPersistResult{state->persistSuccess, true, false};
    };
    return runtime;
}

WifiDisplayColorsApiService::Runtime makeDisplayRuntime(Probe& probe) {
    WifiDisplayColorsApiService::Runtime runtime;
    runtime.getSettings = [](void* ctx) -> const V1Settings& { return static_cast<Probe*>(ctx)->settings; };
    runtime.getSettingsCtx = &probe;
    runtime.applySettingsUpdate = [](const DisplaySettingsUpdate& update, void* ctx) {
        auto* state = static_cast<Probe*>(ctx);
        state->displayUpdate = update;
        state->displayApplyCalls++;
        return SettingsPersistResult{state->persistSuccess, true, false};
    };
    runtime.applySettingsUpdateCtx = &probe;
    runtime.resetDisplaySettings = [](void* ctx) {
        auto* state = static_cast<Probe*>(ctx);
        state->resetCalls++;
        return SettingsPersistResult{state->persistSuccess, true, false};
    };
    runtime.resetDisplaySettingsCtx = &probe;
    runtime.setDisplayBrightness = [](uint8_t, void* ctx) { static_cast<Probe*>(ctx)->brightnessCalls++; };
    runtime.setDisplayBrightnessCtx = &probe;
    runtime.forceDisplayRedraw = [](void* ctx) { static_cast<Probe*>(ctx)->redrawCalls++; };
    runtime.forceDisplayRedrawCtx = &probe;
    runtime.requestColorPreviewHoldMs = [](uint32_t, void* ctx) { static_cast<Probe*>(ctx)->previewCalls++; };
    runtime.requestColorPreviewHoldMsCtx = &probe;
    return runtime;
}

bool contains(const String& body, const char* text) {
    return body.indexOf(text) >= 0;
}

} // namespace

void setUp() { mock_reset_heap_caps(); }
void tearDown() {}

void test_quiet_get_preserves_its_exact_field_set() {
    Probe probe;
    WebServer server(80);

    WifiQuietApiService::handleApiGet(server, makeRuntime(probe));

    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_EQUAL_STRING(
        "{\"alertVolumeFadeEnabled\":false,\"alertVolumeFadeDelaySec\":2,\"alertVolumeFadeVolume\":1,"
        "\"speedMuteEnabled\":false,\"speedMuteThresholdMph\":25,\"speedMuteHysteresisMph\":3,"
        "\"speedMuteVolume\":0,\"stealthEnabled\":false}",
        server.lastBody.c_str());
    TEST_ASSERT_FALSE(contains(server.lastBody, "speedMuteVoice"));
    TEST_ASSERT_FALSE(contains(server.lastBody, "voiceVolume"));
}

void test_audio_get_preserves_quiet_superset_order_and_fields() {
    Probe probe;
    WebServer server(80);

    WifiAudioApiService::handleApiGet(server, makeRuntime(probe));

    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_TRUE(contains(server.lastBody,
                              "\"secondaryX\":false,\"alertVolumeFadeEnabled\":false,"
                              "\"alertVolumeFadeDelaySec\":2,\"alertVolumeFadeVolume\":1"));
    TEST_ASSERT_TRUE(contains(server.lastBody,
                              "\"speedMuteVolume\":0,\"speedMuteVoice\":true,\"stealthEnabled\":false"));
}

void test_quiet_post_uses_shared_update_but_ignores_audio_only_fields() {
    Probe probe;
    WebServer server(80);
    server.setArg("alertVolumeFadeDelaySec", "99");
    server.setArg("speedMuteVolume", "11");
    server.setArg("speedMuteThresholdMph", "61");
    server.setArg("speedMuteHysteresisMph", "0");
    server.setArg("stealthEnabled", "1");
    server.setArg("speedMuteVoice", "false");
    server.setArg("voiceVolume", "44");

    WifiQuietApiService::handleApiSave(server, makeRuntime(probe));

    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_EQUAL_STRING("{\"success\":true}", server.lastBody.c_str());
    TEST_ASSERT_EQUAL_INT(1, probe.applyCalls);
    TEST_ASSERT_TRUE(probe.update.hasAlertVolumeFadeDelaySec);
    TEST_ASSERT_EQUAL_UINT8(10, probe.update.alertVolumeFadeDelaySec);
    TEST_ASSERT_EQUAL_UINT8(60, probe.update.speedMuteThresholdMph);
    TEST_ASSERT_EQUAL_UINT8(1, probe.update.speedMuteHysteresisMph);
    TEST_ASSERT_TRUE(probe.update.hasSpeedMuteVolume);
    TEST_ASSERT_EQUAL_UINT8(0, probe.update.speedMuteVolume);
    TEST_ASSERT_TRUE(probe.update.hasStealthEnabled);
    TEST_ASSERT_TRUE(probe.update.stealthEnabled);
    TEST_ASSERT_FALSE(probe.update.hasSpeedMuteVoice);
    TEST_ASSERT_FALSE(probe.update.hasVoiceVolume);
    TEST_ASSERT_EQUAL_INT(0, probe.volumeCalls);
}

void test_audio_post_applies_shared_and_audio_only_fields_once() {
    Probe probe;
    WebServer server(80);
    server.setArg("speedMuteThresholdMph", "4");
    server.setArg("speedMuteHysteresisMph", "11");
    server.setArg("speedMuteVoice", "false");
    server.setArg("voiceVolume", "120");

    WifiAudioApiService::handleApiSave(server, makeRuntime(probe));

    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, probe.applyCalls);
    TEST_ASSERT_TRUE(probe.update.hasSpeedMuteThresholdMph);
    TEST_ASSERT_EQUAL_UINT8(5, probe.update.speedMuteThresholdMph);
    TEST_ASSERT_EQUAL_UINT8(10, probe.update.speedMuteHysteresisMph);
    TEST_ASSERT_TRUE(probe.update.hasSpeedMuteVoice);
    TEST_ASSERT_FALSE(probe.update.speedMuteVoice);
    TEST_ASSERT_TRUE(probe.update.hasVoiceVolume);
    TEST_ASSERT_EQUAL_UINT8(100, probe.update.voiceVolume);
    TEST_ASSERT_EQUAL_INT(1, probe.volumeCalls);
    TEST_ASSERT_EQUAL_UINT8(100, probe.volume);
}

void test_audio_post_reports_persist_failure_without_live_volume_change() {
    Probe probe;
    probe.persistSuccess = false;
    WebServer server(80);
    server.setArg("voiceVolume", "44");

    WifiAudioApiService::handleApiSave(server, makeRuntime(probe));

    TEST_ASSERT_EQUAL_INT(500, server.lastStatusCode);
    TEST_ASSERT_TRUE(contains(server.lastBody, "settings_persist_failed"));
    TEST_ASSERT_EQUAL_INT(1, probe.applyCalls);
    TEST_ASSERT_EQUAL_INT(0, probe.volumeCalls);
}

void test_audio_post_rejects_malformed_voice_volume_without_side_effects() {
    Probe probe;
    WebServer server(80);
    server.setArg("voiceVolume", "0oops");

    WifiAudioApiService::handleApiSave(server, makeRuntime(probe));

    TEST_ASSERT_EQUAL_INT(400, server.lastStatusCode);
    TEST_ASSERT_TRUE(contains(server.lastBody, "invalid_voice_volume"));
    TEST_ASSERT_EQUAL_INT(0, probe.applyCalls);
    TEST_ASSERT_EQUAL_INT(0, probe.volumeCalls);
}

void test_quiet_post_reports_persist_failure() {
    Probe probe;
    probe.persistSuccess = false;
    WebServer server(80);
    server.setArg("stealthEnabled", "true");

    WifiQuietApiService::handleApiSave(server, makeRuntime(probe));

    TEST_ASSERT_EQUAL_INT(500, server.lastStatusCode);
    TEST_ASSERT_TRUE(contains(server.lastBody, "settings_persist_failed"));
    TEST_ASSERT_EQUAL_INT(1, probe.applyCalls);
}

void test_device_settings_post_reports_persist_failure() {
    Probe probe;
    probe.persistSuccess = false;
    WebServer server(80);
    const char body[] = "proxy_ble=false";
    WifiSettingsApiService::handleApiDeviceSettingsSaveBody(
        server, makeDeviceRuntime(probe), reinterpret_cast<const uint8_t*>(body), sizeof(body) - 1u);

    TEST_ASSERT_EQUAL_INT(500, server.lastStatusCode);
    TEST_ASSERT_TRUE(contains(server.lastBody, "settings_persist_failed"));
    TEST_ASSERT_EQUAL_INT(1, probe.deviceApplyCalls);
    TEST_ASSERT_TRUE(probe.deviceUpdate.hasProxyBLE);
}

void test_device_settings_exact_body_rejects_unknown_and_incomplete_fields_without_apply() {
    Probe probe;
    for (const char* body : {
             "proxy_ble=true&proxy_nmae=Road",
             "ap_password=12345678",
             "ap_ssid=Road",
             "ap_ssid=Road&ap_password_action=keep&ap_password=12345678",
             "ap_password_action=keep",
             "ap_ssid=Road&ap_password_action=replace",
             "ap_ssid=Road&ap_password=12345678&ap_password_action=unknown",
             "ap_ssid=Road&ap_password=12345678&ap_password_action=",
         }) {
        WebServer server(80);
        WifiSettingsApiService::handleApiDeviceSettingsSaveBody(
            server, makeDeviceRuntime(probe), reinterpret_cast<const uint8_t*>(body), std::strlen(body));
        TEST_ASSERT_EQUAL_INT(400, server.lastStatusCode);
        TEST_ASSERT_EQUAL_INT(0, probe.deviceApplyCalls);
    }
}

void test_device_settings_ap_password_intent_preserves_legacy_and_literal_values() {
    Probe probe;
    probe.settings.apSSID = "Original AP";
    probe.settings.apPassword = "OriginalPassword";
    WebServer server(80);
    const auto save = [&](const char* body) {
        WifiSettingsApiService::handleApiDeviceSettingsSaveBody(
            server, makeDeviceRuntime(probe), reinterpret_cast<const uint8_t*>(body), std::strlen(body));
        TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    };

    save("autoPowerOffMinutes=10");
    TEST_ASSERT_FALSE(probe.deviceUpdate.hasApCredentials);
    TEST_ASSERT_TRUE(probe.deviceUpdate.hasAutoPowerOffMinutes);

    save("ap_ssid=Renamed&ap_password_action=keep");
    TEST_ASSERT_TRUE(probe.deviceUpdate.hasApCredentials);
    TEST_ASSERT_EQUAL_STRING("Renamed", probe.deviceUpdate.apSSID.c_str());
    TEST_ASSERT_EQUAL_STRING("OriginalPassword", probe.deviceUpdate.apPassword.c_str());

    save("ap_password_action=replace&ap_password=********");
    TEST_ASSERT_EQUAL_STRING("Original AP", probe.deviceUpdate.apSSID.c_str());
    TEST_ASSERT_EQUAL_STRING("********", probe.deviceUpdate.apPassword.c_str());

    save("ap_ssid=Other&ap_password_action=replace&ap_password=UpdatedPassword");
    TEST_ASSERT_EQUAL_STRING("Other", probe.deviceUpdate.apSSID.c_str());
    TEST_ASSERT_EQUAL_STRING("UpdatedPassword", probe.deviceUpdate.apPassword.c_str());

    save("ap_ssid=Legacy&ap_password=********");
    TEST_ASSERT_EQUAL_STRING("Legacy", probe.deviceUpdate.apSSID.c_str());
    TEST_ASSERT_EQUAL_STRING("OriginalPassword", probe.deviceUpdate.apPassword.c_str());
    TEST_ASSERT_EQUAL_INT(5, probe.deviceApplyCalls);
}

void test_device_settings_exact_body_uses_utf8_byte_limits_without_truncation() {
    Probe probe;
    const char accepted[] =
        "proxy_name=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa%C3%A9&proxy_ble=true";
    WebServer acceptedServer(80);
    WifiSettingsApiService::handleApiDeviceSettingsSaveBody(
        acceptedServer, makeDeviceRuntime(probe), reinterpret_cast<const uint8_t*>(accepted),
        sizeof(accepted) - 1u);
    TEST_ASSERT_EQUAL_INT(200, acceptedServer.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, probe.deviceApplyCalls);
    TEST_ASSERT_TRUE(probe.deviceUpdate.hasProxyName);
    TEST_ASSERT_EQUAL_UINT(32u, probe.deviceUpdate.proxyName.length());

    const char rejected[] =
        "proxy_name=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa%C3%A9&proxy_ble=false";
    WebServer rejectedServer(80);
    WifiSettingsApiService::handleApiDeviceSettingsSaveBody(
        rejectedServer, makeDeviceRuntime(probe), reinterpret_cast<const uint8_t*>(rejected),
        sizeof(rejected) - 1u);
    TEST_ASSERT_EQUAL_INT(400, rejectedServer.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, probe.deviceApplyCalls);

    const char unsafe[] = "proxy_name=%01&proxy_ble=true";
    WebServer unsafeServer(80);
    WifiSettingsApiService::handleApiDeviceSettingsSaveBody(
        unsafeServer, makeDeviceRuntime(probe), reinterpret_cast<const uint8_t*>(unsafe),
        sizeof(unsafe) - 1u);
    TEST_ASSERT_EQUAL_INT(400, unsafeServer.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, probe.deviceApplyCalls);
}

void test_shipped_ui_multipart_device_settings_form_remains_compatible() {
    constexpr char boundary[] = "legacy-v203";
    const char body[] =
        "--legacy-v203\r\nContent-Disposition: form-data; name=\"proxy_ble\"\r\n\r\ntrue\r\n"
        "--legacy-v203\r\nContent-Disposition: form-data; name=\"proxy_name\"\r\n\r\nRoad Proxy\r\n"
        "--legacy-v203--\r\n";
    Probe probe;
    WebServer server(80);
    WifiSettingsApiService::handleApiDeviceSettingsSaveBody(
        server, makeDeviceRuntime(probe), reinterpret_cast<const uint8_t*>(body), sizeof(body) - 1u,
        boundary, sizeof(boundary) - 1u);
    TEST_ASSERT_EQUAL_INT(200, server.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, probe.deviceApplyCalls);
    TEST_ASSERT_TRUE(probe.deviceUpdate.hasProxyBLE);
    TEST_ASSERT_TRUE(probe.deviceUpdate.proxyBLE);
    TEST_ASSERT_TRUE(probe.deviceUpdate.hasProxyName);
    TEST_ASSERT_EQUAL_STRING("Road Proxy", probe.deviceUpdate.proxyName.c_str());
}

void test_display_save_reports_persist_failure_without_live_effects() {
    Probe probe;
    probe.persistSuccess = false;
    WebServer server(80);
    server.setArg("brightness", "44");
    server.setArg("bogey", "123");

    WifiDisplayColorsApiService::handleApiSave(server, makeDisplayRuntime(probe), nullptr, nullptr);

    TEST_ASSERT_EQUAL_INT(500, server.lastStatusCode);
    TEST_ASSERT_TRUE(contains(server.lastBody, "settings_persist_failed"));
    TEST_ASSERT_EQUAL_INT(1, probe.displayApplyCalls);
    TEST_ASSERT_EQUAL_INT(0, probe.brightnessCalls);
    TEST_ASSERT_EQUAL_INT(0, probe.redrawCalls);
    TEST_ASSERT_EQUAL_INT(0, probe.previewCalls);
}

void test_display_reset_reports_persist_failure_without_live_effects() {
    Probe probe;
    probe.persistSuccess = false;
    WebServer server(80);

    WifiDisplayColorsApiService::handleApiReset(server, makeDisplayRuntime(probe), nullptr, nullptr);

    TEST_ASSERT_EQUAL_INT(500, server.lastStatusCode);
    TEST_ASSERT_TRUE(contains(server.lastBody, "settings_persist_failed"));
    TEST_ASSERT_EQUAL_INT(1, probe.resetCalls);
    TEST_ASSERT_EQUAL_INT(0, probe.redrawCalls);
    TEST_ASSERT_EQUAL_INT(0, probe.previewCalls);
}

void test_display_read_rejects_empty_and_partial_documents_on_allocation_failure() {
    Probe probe;
    probe.settings.colorFrequency = 0x1234;
    for (bool persistentFailure : {true, false}) {
        mock_reset_heap_caps_tracking();
        // Both heaps refuse the first pool. On the transient path later fields
        // can still be written, so a nonempty document alone cannot prove success.
        g_mock_heap_caps_fail_all_allocations = persistentFailure;
        g_mock_heap_caps_fail_call_mask = 0x3u;
        WebServer failed(80);
        WifiDisplayColorsApiService::handleApiGet(failed, makeDisplayRuntime(probe));
        TEST_ASSERT_EQUAL_INT(503, failed.lastStatusCode);
        JsonDocument error;
        TEST_ASSERT_FALSE(deserializeJson(error, failed.lastBody.c_str()));
        TEST_ASSERT_TRUE(error["error"].is<const char*>());
        TEST_ASSERT_EQUAL_UINT(1, error.size());
    }

    mock_reset_heap_caps_tracking();
    WebServer retry(80);
    WifiDisplayColorsApiService::handleApiGet(retry, makeDisplayRuntime(probe));
    TEST_ASSERT_EQUAL_INT(200, retry.lastStatusCode);
    JsonDocument theme;
    TEST_ASSERT_FALSE(deserializeJson(theme, retry.lastBody.c_str()));
    TEST_ASSERT_EQUAL_UINT16(0x1234, theme["freq"].as<uint16_t>());
    TEST_ASSERT_EQUAL_INT(0, probe.displayApplyCalls);
}

void test_display_legacy_read_save_preserves_all_six_colors() {
    Probe probe;
    const uint16_t colors[6] = {0xF800, 0x07E0, 0x001F, 0xFFE0, 0xF81F, 0x07FF};
    std::copy(colors, colors + 6, probe.settings.colorBars);
    WebServer get(80);
    WifiDisplayColorsApiService::handleApiGet(get, makeDisplayRuntime(probe));
    TEST_ASSERT_EQUAL_INT(200, get.lastStatusCode);
    JsonDocument response;
    TEST_ASSERT_FALSE(deserializeJson(response, get.lastBody.c_str()));

    WebServer save(80);
    for (int i = 1; i <= 8; ++i) {
        const String key = String("barS") + String(i);
        save.setArg(key, String(response[key].as<unsigned>()));
    }
    WifiDisplayColorsApiService::handleApiSave(save, makeDisplayRuntime(probe), nullptr, nullptr);
    TEST_ASSERT_EQUAL_INT(200, save.lastStatusCode);
    TEST_ASSERT_EQUAL_UINT16_ARRAY(colors, probe.displayUpdate.colorBars, 6);
}

void test_display_partial_legacy_save_preserves_omitted_colors_and_modern_precedence() {
    const uint16_t colors[6] = {0xF800, 0x07E0, 0x001F, 0xFFE0, 0xF81F, 0x07FF};
    for (bool modernOverride : {false, true}) {
        Probe probe;
        std::copy(colors, colors + 6, probe.settings.colorBars);
        WebServer save(80);
        save.setArg("barS1", "65535");
        if (modernOverride) save.setArg("bar1", "12345");
        WifiDisplayColorsApiService::handleApiSave(save, makeDisplayRuntime(probe), nullptr, nullptr);
        TEST_ASSERT_EQUAL_INT(200, save.lastStatusCode);
        TEST_ASSERT_EQUAL_UINT16(modernOverride ? 12345 : 65535, probe.displayUpdate.colorBars[0]);
        TEST_ASSERT_EQUAL_UINT16_ARRAY(colors + 1, probe.displayUpdate.colorBars + 1, 5);
    }
}

void test_display_modern_partial_save_does_not_update_other_bars() {
    Probe probe;
    WebServer save(80);
    save.setArg("bar1", "65535");
    WifiDisplayColorsApiService::handleApiSave(save, makeDisplayRuntime(probe), nullptr, nullptr);
    TEST_ASSERT_EQUAL_INT(200, save.lastStatusCode);
    TEST_ASSERT_TRUE(probe.displayUpdate.hasColorBar[0]);
    TEST_ASSERT_EQUAL_UINT16(65535, probe.displayUpdate.colorBars[0]);
    for (int i = 1; i < 6; ++i) TEST_ASSERT_FALSE(probe.displayUpdate.hasColorBar[i]);
}

void test_display_form_conversion_and_brightness_redraw_policies() {
    Probe probe;
    WebServer empty(80);
    WifiDisplayColorsApiService::handleApiSave(empty, makeDisplayRuntime(probe), nullptr, nullptr);
    TEST_ASSERT_EQUAL_INT(200, empty.lastStatusCode);
    TEST_ASSERT_EQUAL_INT(1, probe.previewCalls);
    TEST_ASSERT_EQUAL_INT(0, probe.redrawCalls);
    for (int input : {-5, 999}) {
        WebServer brightness(80);
        brightness.setArg("brightness", String(input));
        brightness.setArg("skipPreview", "true");
        WifiDisplayColorsApiService::handleApiSave(brightness, makeDisplayRuntime(probe), nullptr, nullptr);
        TEST_ASSERT_TRUE(probe.displayUpdate.hasBrightness);
        TEST_ASSERT_EQUAL_UINT8(input < 0 ? 1 : 255, probe.displayUpdate.brightness);
        TEST_ASSERT_EQUAL_INT(0, probe.redrawCalls);
        TEST_ASSERT_EQUAL_INT(1, probe.previewCalls);
    }
    TEST_ASSERT_EQUAL_INT(2, probe.brightnessCalls);
    WebServer form(80);
    form.setArg("bogey", "-1");
    form.setArg("freq", "not a number");
    form.setArg("hideWifiIcon", "1");
    form.setArg("hideBatteryIcon", "true");
    form.setArg("hideBleIcon", "TRUE");
    WifiDisplayColorsApiService::handleApiSave(form, makeDisplayRuntime(probe), nullptr, nullptr);
    TEST_ASSERT_EQUAL_UINT16(65535, probe.displayUpdate.colorBogey);
    TEST_ASSERT_EQUAL_UINT16(0, probe.displayUpdate.colorFrequency);
    TEST_ASSERT_TRUE(probe.displayUpdate.hideWifiIcon);
    TEST_ASSERT_TRUE(probe.displayUpdate.hideBatteryIcon);
    TEST_ASSERT_FALSE(probe.displayUpdate.hideBleIcon);
    TEST_ASSERT_EQUAL_INT(1, probe.redrawCalls);
    TEST_ASSERT_EQUAL_INT(2, probe.previewCalls);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_quiet_get_preserves_its_exact_field_set);
    RUN_TEST(test_audio_get_preserves_quiet_superset_order_and_fields);
    RUN_TEST(test_quiet_post_uses_shared_update_but_ignores_audio_only_fields);
    RUN_TEST(test_audio_post_applies_shared_and_audio_only_fields_once);
    RUN_TEST(test_audio_post_reports_persist_failure_without_live_volume_change);
    RUN_TEST(test_audio_post_rejects_malformed_voice_volume_without_side_effects);
    RUN_TEST(test_quiet_post_reports_persist_failure);
    RUN_TEST(test_device_settings_post_reports_persist_failure);
    RUN_TEST(test_device_settings_exact_body_rejects_unknown_and_incomplete_fields_without_apply);
    RUN_TEST(test_device_settings_ap_password_intent_preserves_legacy_and_literal_values);
    RUN_TEST(test_device_settings_exact_body_uses_utf8_byte_limits_without_truncation);
    RUN_TEST(test_shipped_ui_multipart_device_settings_form_remains_compatible);
    RUN_TEST(test_display_save_reports_persist_failure_without_live_effects);
    RUN_TEST(test_display_reset_reports_persist_failure_without_live_effects);
    RUN_TEST(test_display_read_rejects_empty_and_partial_documents_on_allocation_failure);
    RUN_TEST(test_display_legacy_read_save_preserves_all_six_colors);
    RUN_TEST(test_display_partial_legacy_save_preserves_omitted_colors_and_modern_precedence);
    RUN_TEST(test_display_modern_partial_save_does_not_update_other_bars);
    RUN_TEST(test_display_form_conversion_and_brightness_redraw_policies);
    return UNITY_END();
}
