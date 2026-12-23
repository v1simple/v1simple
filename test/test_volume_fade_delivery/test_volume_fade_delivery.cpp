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
V1BLEClient ble;
PacketParser parser;
SettingsManager settings;
VolumeFadeModule fade;
QuietCoordinatorModule quiet;

void configureAlert() {
    settings.settings.alertVolumeFadeEnabled = true;
    settings.settings.alertVolumeFadeDelaySec = 2;
    settings.settings.alertVolumeFadeVolume = 1;
    parser.setMainVolume(6);
    parser.setMuteVolume(2);
    parser.setAlerts({AlertData::create(BAND_KA, DIR_FRONT, 6, 0, 34700, true, true)});
}
}

void setUp() {
    ble.reset();
    ble.firmwareVersion = 41039;
    ble.requestAllVolumeSendHook = [] {
        auto& reply = parser.allVolumeObservationValue;
        reply.available = true;
        ++reply.revision;
        ++reply.sequence;
        reply.ingressSequence = ble.noteV1NotificationIngress();
        reply.currentMain = parser.state.mainVolume;
        reply.currentMuted = parser.state.muteVolume;
        reply.savedMain = 6;
        reply.savedMuted = 2;
    };
    parser.reset();
    settings = SettingsManager{};
    fade = VolumeFadeModule{};
    quiet = QuietCoordinatorModule{};
    configureAlert();
    fade.begin(&settings);
    quiet.begin(&ble, &parser);
}

void tearDown() {}

void test_not_yet_retries_fade_without_spin_or_resend_after_success() {
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(1000, &fade));
    ble.nextVolumeSendResult = SendResult::NOT_YET;
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(3500, &fade));
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);

    TEST_ASSERT_TRUE(quiet.executeVolumeFade(3510, &fade));
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(3525, &fade));
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);

    TEST_ASSERT_FALSE(quiet.executeVolumeFade(3600, &fade));
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
}

void test_pending_fade_is_replaced_by_restore_when_new_alert_arrives() {
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(1000, &fade));
    ble.nextVolumeSendResult = SendResult::NOT_YET;
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(3500, &fade));
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);

    parser.setAlerts({AlertData::create(BAND_KA, DIR_FRONT, 6, 0, 35500, true, true)});
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(3510, &fade));
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
}


void test_fade_keeps_pending_ack_until_completed_without_reissuing_after_feedback() {
    quiet.executeVolumeFade(1000, &fade);
    ble.nextVolumeSendResult = SendResult::IN_FLIGHT;
    quiet.executeVolumeFade(3500, &fade);
    TEST_ASSERT_TRUE(ble.commandInFlight(V1CommandOwner::VolumeFade));
    parser.setMainVolume(1);
    quiet.executeVolumeFade(3525, &fade);
    TEST_ASSERT_FALSE(ble.commandInFlight(V1CommandOwner::VolumeFade));
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
    quiet.executeVolumeFade(3600, &fade);
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
}

void test_new_threat_cancels_inflight_fade_before_restore() {
    quiet.executeVolumeFade(1000, &fade);
    ble.nextVolumeSendResult = SendResult::IN_FLIGHT;
    quiet.executeVolumeFade(3500, &fade);
    parser.setAlerts({AlertData::create(BAND_KA, DIR_FRONT, 6, 0, 35500, true, true)});
    quiet.executeVolumeFade(3510, &fade);
    TEST_ASSERT_EQUAL_INT(1, ble.cancelCommandCalls);
    TEST_ASSERT_EQUAL_INT(static_cast<int>(V1CommandOwner::VolumeFade),
                          static_cast<int>(ble.lastCancelledCommandOwner));
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_fade_keeps_pending_ack_until_completed_without_reissuing_after_feedback);
    RUN_TEST(test_new_threat_cancels_inflight_fade_before_restore);

    RUN_TEST(test_not_yet_retries_fade_without_spin_or_resend_after_success);
    RUN_TEST(test_pending_fade_is_replaced_by_restore_when_new_alert_arrives);
    return UNITY_END();
}
