// VolumeFadeModule distinct-alert release — Valentine's Law surface.
//
// Screen/speaker contract (docs/VALENTINE_PHILOSOPHY.md): within the volume
// the user allows, a newly detected, distinct alert releases any active fade
// mute and sounds again. Radar alerts are identified by frequency; laser has
// no frequency, so it is deduped as its own distinct-alert class. This suite
// pins the defect where a laser arriving mid-fade — the highest-urgency
// threat — was the one alert class that could ride through a fade silently.

#include <unity.h>

#include "../mocks/Arduino.h"
#include "../mocks/ble_client.h"
#include "../mocks/packet_parser.h"
#include "../mocks/settings.h"

#ifndef ARDUINO
SerialClass Serial;
unsigned long mockMillis = 0;
unsigned long mockMicros = 0;
#endif

#include "../../src/modules/volume_fade/volume_fade_module.cpp"
#include "../../src/modules/quiet/quiet_coordinator_module.cpp"
#include "../../src/modules/quiet/quiet_coordinator_templates.h"

namespace {

SettingsManager settings;
VolumeFadeModule fade;
QuietCoordinatorModule quiet;
V1BLEClient ble;
PacketParser parser;

void replyWithSavedVolume() {
    const auto ingress = ble.noteV1NotificationIngress();
    auto& reply = parser.allVolumeObservationValue;
    reply = {reply.revision + 1, ingress, ingress, true, parser.state.mainVolume, parser.state.muteVolume, 6, 5};
}

bool tick(uint32_t now, uint16_t freq, bool laser, uint8_t main = 6, bool muted = false) {
    mockMillis = now;
    const Band band = laser ? BAND_LASER : freq == 24150 ? BAND_K : freq ? BAND_KA : BAND_NONE;
    if (band == BAND_NONE) parser.setAlerts({});
    else parser.setAlerts({AlertData::create(band, DIR_FRONT, 6, 0, freq, true, true)});
    parser.setActiveBands(band);
    parser.state.muted = muted;
    parser.setMainVolume(main);
    parser.setMuteVolume(5);
    const auto ingress = ble.noteV1NotificationIngress();
    auto& panel = parser.displayVolumeObservationValue;
    panel = {panel.revision + 1, ingress, ingress, true, main, 5};
    return quiet.executeVolumeFade(now, &fade);
}

void expectWrite(int count, uint8_t main) {
    TEST_ASSERT_EQUAL_INT(count, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(main, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(5, ble.lastMuteVolume);
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolumeAux);
    TEST_ASSERT_EQUAL(V1CommandOwner::VolumeFade, ble.lastCommandOwner);
}

void expectRestore() {
    expectWrite(2, 6);
    TEST_ASSERT_EQUAL_INT(1, ble.requestAllVolumeCalls);
    TEST_ASSERT_EQUAL_INT(3, ble.commandHistory.size());
    TEST_ASSERT_EQUAL_STRING("volume-write", ble.commandHistory[0]);
    TEST_ASSERT_EQUAL_STRING("volume-read", ble.commandHistory[1]);
    TEST_ASSERT_EQUAL_STRING("volume-write", ble.commandHistory[2]);
}

void startFadedKbandSession() {
    TEST_ASSERT_FALSE(tick(1000, 24150, false));
    TEST_ASSERT_TRUE(tick(3500, 24150, false));
    expectWrite(1, 1);
}

} // namespace

void setUp() {
    ble.reset();
    ble.firmwareVersion = 41039;
    ble.requestAllVolumeSendHook = replyWithSavedVolume;
    parser.reset();
    settings = SettingsManager{};
    settings.settings.alertVolumeFadeEnabled = true;
    settings.settings.alertVolumeFadeDelaySec = 2;
    settings.settings.alertVolumeFadeVolume = 1;
    fade = VolumeFadeModule{};
    fade.begin(&settings);
    quiet.begin(&ble, &parser);
}

void tearDown() {}

void test_alert_at_clock_zero_keeps_its_original_fade_deadline() {
    TEST_ASSERT_FALSE(tick(0, 24150, false));
    TEST_ASSERT_FALSE(tick(1999, 24150, false));
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
    TEST_ASSERT_TRUE(tick(2000, 24150, false));
    expectWrite(1, 1);
}

void test_restore_at_clock_zero_observes_retry_spacing() {
    TEST_ASSERT_FALSE(tick(UINT32_MAX - 3000u, 24150, false));
    TEST_ASSERT_TRUE(tick(UINT32_MAX - 1000u, 24150, false));
    expectWrite(1, 1);
    TEST_ASSERT_TRUE(tick(0, 0, false, 1));
    expectRestore();
    TEST_ASSERT_FALSE(tick(74, 0, false, 1));
    expectWrite(2, 6);
    TEST_ASSERT_TRUE(tick(75, 0, false, 1));
    expectWrite(3, 6);
    TEST_ASSERT_FALSE(tick(76, 0, false));
    TEST_ASSERT_FALSE(quiet.getDesiredState().volumePending);
}

void test_new_laser_releases_active_fade() {
    startFadedKbandSession();
    TEST_ASSERT_TRUE(tick(4000, 0, true, 1));
    expectRestore();
    TEST_ASSERT_FALSE(tick(4100, 0, true));
    TEST_ASSERT_FALSE(tick(5999, 0, true));
    expectWrite(2, 6);
    TEST_ASSERT_TRUE(tick(6100, 0, true));
    expectWrite(3, 1);
}

void test_new_frequency_still_releases_active_fade() {
    startFadedKbandSession();
    TEST_ASSERT_TRUE(tick(4000, 34700, false, 1));
    expectRestore();
}

void test_laser_at_session_start_is_not_a_release() {
    TEST_ASSERT_FALSE(tick(1000, 0, true));
    TEST_ASSERT_TRUE(tick(3500, 0, true));
    TEST_ASSERT_FALSE(tick(3600, 0, true, 1));
    expectWrite(1, 1);
    TEST_ASSERT_EQUAL_INT(0, ble.requestAllVolumeCalls);
}

void test_external_mute_during_restore_requires_pair_and_stops_after_confirmation() {
    startFadedKbandSession();
    TEST_ASSERT_TRUE(tick(4000, 0, true, 1));
    expectRestore();
    // The delayed reduced panel cannot confirm the restore, even during mute.
    TEST_ASSERT_TRUE(tick(6000, 0, true, 1, true));
    expectWrite(3, 6);
    TEST_ASSERT_TRUE(quiet.getDesiredState().volumePending);
    TEST_ASSERT_FALSE(tick(6100, 0, true, 6, true));
    TEST_ASSERT_FALSE(quiet.getDesiredState().volumePending);
    TEST_ASSERT_FALSE(fade.hasActiveVolumeOverride());
    TEST_ASSERT_FALSE(tick(6200, 0, true, 6, true));
    expectWrite(3, 6);
}

void test_priority_changed_during_delay_does_not_undo_its_own_fade() {
    for (bool laser : {false, true}) {
        setUp();
        TEST_ASSERT_FALSE(tick(1000, 24150, false));
        TEST_ASSERT_FALSE(tick(2000, laser ? 0 : 34700, laser));
        TEST_ASSERT_TRUE(tick(3500, laser ? 0 : 34700, laser));
        TEST_ASSERT_FALSE(tick(3600, laser ? 0 : 34700, laser, 1));
        expectWrite(1, 1);
        TEST_ASSERT_EQUAL_INT(0, ble.requestAllVolumeCalls);
    }
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_priority_changed_during_delay_does_not_undo_its_own_fade);
    RUN_TEST(test_alert_at_clock_zero_keeps_its_original_fade_deadline);
    RUN_TEST(test_restore_at_clock_zero_observes_retry_spacing);
    RUN_TEST(test_new_laser_releases_active_fade);
    RUN_TEST(test_new_frequency_still_releases_active_fade);
    RUN_TEST(test_laser_at_session_start_is_not_a_release);
    RUN_TEST(test_external_mute_during_restore_requires_pair_and_stops_after_confirmation);
    return UNITY_END();
}
