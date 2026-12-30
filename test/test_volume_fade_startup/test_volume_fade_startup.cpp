// Exercise the real parser, fade state machine and outgoing quiet-volume
// boundary. An alert can be parsed before the first volume-bearing packet;
// an absent baseline must not become a zero-volume restore command.
#include <unity.h>

#include <initializer_list>
#include <vector>

#include "../mocks/Arduino.h"
#include "../mocks/ble_client.h"
#include "../mocks/settings.h"
#include "../mocks/runtime_presentation_source.h"

SerialClass Serial;
unsigned long mockMillis = 0;
unsigned long mockMicros = 0;

#include "../../include/config.h"

// Include the production parser before the quiet module's mock include: its
// canonical include guard keeps this entire path on the actual parser type.
#include "../../src/packet_parser.h"
#include "../../src/packet_parser.cpp"
#include "../../src/packet_parser_alerts.cpp"
#include "../../src/modules/volume_fade/volume_fade_module.cpp"
#include "../../src/modules/quiet/quiet_coordinator_module.cpp"
#include "../../src/modules/quiet/quiet_coordinator_templates.h"
#include "../mocks/display.h"
#include "../mocks/modules/power/power_module.h"
#include "../mocks/modules/ble/ble_queue_module.h"
#include "../mocks/modules/alert_persistence/alert_persistence_module.h"
#include "../../src/modules/ble/connection_state_module.cpp"
#include "../../src/modules/speed_mute/speed_mute_module.cpp"

// Only preview/restore presentation is inert; the parsed-frame volume gate is
// the production orchestration path, alongside the actual parser and owners.
class DisplayPreviewModule {
  public:
    bool isRunning() const { return false; }
    void update() {}
    bool consumeEnded() { return false; }
};
class DisplayPipelineModule {
  public:
    bool restoreCurrentOwner(uint32_t) { return false; }
};
#include "../../src/modules/display/display_orchestration_module.cpp"

namespace {
V1BLEClient ble;
PacketParser parser;
SettingsManager settings;
RuntimePresentationSource presentation{settings};
VolumeFadeModule fade;
QuietCoordinatorModule quiet;
V1Display display;
PowerModule power;
BleQueueModule queue;
AlertPersistenceModule persistence;
ConnectionStateModule connection;

void openSession(uint32_t generation, uint32_t nowMs, const char* address = "AA:BB:CC:DD:EE:01") {
    mockMillis = nowMs;
    ble.setConnected(true);
    ble.setSessionGeneration(generation);
    // Same owner entrypoint used by DriveRuntime before opening parser intake.
    quiet.beginDetectorVolumeSession(address, &fade);
    connection.handleSessionOpened(generation);
    connection.handleConnected(nowMs, generation);
    connection.process(nowMs);
}

void closeSession(uint32_t generation, uint32_t nowMs) {
    mockMillis = nowMs;
    ble.setConnected(false);
    ble.setSessionGeneration(generation);
    connection.handleSessionClosed(nowMs, generation);
    connection.process(nowMs);
    TEST_ASSERT_FALSE(parser.hasAlerts());
    TEST_ASSERT_FALSE(queue.sessionOpen);
}

void feed(uint8_t id, std::initializer_list<uint8_t> data, uint32_t nowMs, uint32_t queuedIngress = 0) {
    // V1 -> remote. ESP length includes the checksum; the end marker does not.
    const uint8_t destination =
        (id == PACKET_ID_DISPLAY_DATA || id == PACKET_ID_ALERT_DATA) ? 0xD8 : 0xD6;
    std::vector<uint8_t> packet{0xAA, destination, 0xEA, id,
                                static_cast<uint8_t>(data.size() + 1)};
    packet.insert(packet.end(), data.begin(), data.end());
    uint8_t checksum = 0;
    for (uint8_t value : packet) {
        checksum = static_cast<uint8_t>(checksum + value);
    }
    packet.push_back(checksum);
    packet.push_back(0xAB);
    mockMillis = nowMs;
    const uint32_t ingress = queuedIngress ? queuedIngress : ble.noteV1NotificationIngress();
    TEST_ASSERT_TRUE(parser.parse(packet.data(), packet.size(), nowMs, ingress));
    // Same canonical callbacks as BleQueueModule; transport remains a double.
    if (id == 0x65) ble.onV1RequestNotProcessed(packet[5], ingress);
    if (id == PACKET_ID_DISPLAY_DATA) ble.onV1DisplayFlowControl(parser.getDisplayState().timeSliceHoldoff);
}

void alert(uint32_t nowMs) {
    // Complete priority Ka 34.700 GHz row, including its aux0 data byte.
    feed(PACKET_ID_ALERT_DATA, {0x11, 0x87, 0x8C, 0xAC, 0x00, 0x22, 0x80}, nowMs);
    TEST_ASSERT_TRUE(parser.hasAlerts());
}

void secondKa(uint32_t nowMs) {
    // Keep the replacement 35.500 GHz priority live across a long restore.
    feed(PACKET_ID_ALERT_DATA, {0x11, 0x8A, 0xAC, 0xAC, 0, 0x22, 0x80}, nowMs);
}

// The simulated detector retains its own saved pair through temporary writes.
// Only an initial setting or a physical control changes both pairs.
uint8_t savedMain, savedMuted;
void temporary(uint8_t main, uint8_t muted, uint32_t nowMs) {
    feed(PACKET_ID_RESP_ALL_VOLUME, {main, muted, savedMain, savedMuted}, nowMs);
}
void volume(uint8_t main, uint8_t muted, uint32_t nowMs) {
    savedMain = main;
    savedMuted = muted;
    feed(PACKET_ID_RESP_ALL_VOLUME, {main, muted, main, muted}, nowMs);
    TEST_ASSERT_TRUE(parser.getDisplayState().hasVolumeData);
}

void clearAlert(uint32_t nowMs) {
    feed(PACKET_ID_ALERT_DATA, {0, 0, 0, 0, 0, 0, 0}, nowMs);
    TEST_ASSERT_FALSE(parser.hasAlerts());
}

void expectFadeAndRestore(uint32_t fadeAtMs = 12500) {
    const int priorCalls = ble.setVolumeCalls;
    alert(fadeAtMs);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(fadeAtMs, &fade));
    TEST_ASSERT_EQUAL_INT(priorCalls + 1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);

    // Echo the temporary current pair while retaining the detector's saved pair.
    feed(PACKET_ID_RESP_ALL_VOLUME, {1, 2, 6, 2}, fadeAtMs + 100);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(fadeAtMs + 100, &fade));
    clearAlert(fadeAtMs + 1500);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(fadeAtMs + 1500, &fade));
    TEST_ASSERT_EQUAL_INT(priorCalls + 2, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
}
} // namespace

void setUp() {
    ble.reset();
    savedMain = savedMuted = 0;
    ble.firmwareVersion = 41039;
    ble.requestAllVolumeSendHook = [] {
        const auto& state = parser.getDisplayState();
        temporary(state.mainVolume, state.muteVolume, mockMillis);
    };
    parser = PacketParser{};
    settings = SettingsManager{};
    fade = VolumeFadeModule{};
    quiet = QuietCoordinatorModule{};
    settings.settings.alertVolumeFadeEnabled = true;
    settings.settings.alertVolumeFadeDelaySec = 2;
    settings.settings.alertVolumeFadeVolume = 1;
    fade.begin(&settings);
    quiet.begin(&ble, &parser);
    display.reset();
    power.reset();
    queue.reset();
    persistence.reset();
    connection.begin(&ble, &parser, &display, &power, &queue, &persistence, presentation);
    openSession(1, 9000);
}

void tearDown() {}

void test_alert_before_first_volume_preserves_real_baseline_pair() {
    alert(10000); // Normal operation after boot splash; no volume received yet.
    TEST_ASSERT_FALSE(parser.getDisplayState().hasVolumeData);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(10000, &fade));
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);

    volume(6, 2, 10100);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(10100, &fade));
    expectFadeAndRestore();
}

void test_volume_before_first_alert_preserves_existing_fade_and_restore() {
    volume(6, 2, 9900);
    alert(10000);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(10000, &fade));
    expectFadeAndRestore();
}

void test_retained_radar_cannot_start_a_fade() {
    for (int gap = 0; gap < 3; ++gap) {
        setUp();
        volume(6, 2, 9900);
        alert(10000);
        quiet.executeVolumeFade(10000, &fade);
        if (gap != 0) alert(11900);
        if (gap == 1) parser.markAlertStreamDiscontinuous();
        if (gap == 2) ble.alertInputContinuous = false;
        feed(PACKET_ID_DISPLAY_DATA, {0x77,0x77,0,0,0,0x0C,4,0x62}, 12000);
        TEST_ASSERT_TRUE(parser.hasCurrentAlertDetails());
        quiet.executeVolumeFade(12000, &fade);
        TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
        ble.alertInputContinuous = true;
        alert(12100);
        quiet.executeVolumeFade(12100, &fade);
        TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
        expectFadeAndRestore(14100);
    }
}

void test_first_soft_mute_packet_blocks_fade_before_indicator_confirms() {
    volume(6, 2, 9900);
    alert(10000);
    quiet.executeVolumeFade(10000, &fade);
    alert(12000);
    feed(PACKET_ID_DISPLAY_DATA, {6,6,7,0x32,0x32,0x0D,4,0x62}, 12000);
    TEST_ASSERT_TRUE(parser.getDisplayState().softMuted);
    TEST_ASSERT_FALSE(parser.getDisplayState().muted);
    quiet.executeVolumeFade(12000, &fade);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
    feed(PACKET_ID_DISPLAY_DATA, {6,6,7,0x22,0x22,0x0C,4,0x62}, 12100);
    quiet.executeVolumeFade(12100, &fade);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
    expectFadeAndRestore(14100);
}

void test_gap_releases_fade_before_delayed_detector_feedback() {
    volume(6, 2, 9900);
    alert(10000);
    quiet.executeVolumeFade(10000, &fade);
    alert(12000);
    quiet.executeVolumeFade(12000, &fade);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    parser.markAlertStreamDiscontinuous();
    ble.alertInputContinuous = false;
    quiet.executeVolumeFade(12010, &fade);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    temporary(1, 2, 12100);
    quiet.executeVolumeFade(12100, &fade);
    TEST_ASSERT_EQUAL_INT(3, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    volume(6, 2, 12110);
    quiet.executeVolumeFade(12110, &fade);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}

void test_display_laser_can_fade_without_a_radar_table() {
    volume(6, 2, 9900);
    for (uint32_t t : {10000u, 12000u}) {
        feed(PACKET_ID_DISPLAY_DATA, {0x49,0x49,7,0x21,0x21,0x0C,4,0x62}, t);
        TEST_ASSERT_FALSE(parser.hasFreshAlertTable(t));
        quiet.executeVolumeFade(t, &fade);
    }
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
}

void test_new_lamp_band_releases_fade_before_its_radar_table_arrives() {
    volume(6, 2, 9900);
    alert(10000); // Ka ahead.
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(10000, &fade));
    alert(12000);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(12000, &fade));
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);

    // The detector reports our reduction and still shows Ka.
    feed(PACKET_ID_DISPLAY_DATA, {0x5b, 0x5b, 0x0f, 0x22, 0x22, 0x0c, 0x04, 0x12}, 12100);
    TEST_ASSERT_TRUE(parser.canPresentRadarTable());
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(12100, &fade));
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);

    // A K-only display disproves the retained Ka row even if the next
    // detailed table is delayed. The newly displayed band gets full volume.
    feed(PACKET_ID_DISPLAY_DATA, {0x5b, 0x5b, 0x0f, 0x24, 0x24, 0x0c, 0x04, 0x12}, 12200);
    TEST_ASSERT_TRUE(parser.hasDisplayRadar());
    TEST_ASSERT_FALSE(parser.canPresentRadarTable());
    TEST_ASSERT_TRUE_MESSAGE(quiet.executeVolumeFade(12200, &fade), "Restore on the new detector band");
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    volume(6, 2, 12300);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(12300, &fade));
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(15300, &fade));
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);

    feed(PACKET_ID_ALERT_DATA, {0x11, 0x5e, 0x56, 0xac, 0x00, 0x24, 0x80}, 15400);
    TEST_ASSERT_TRUE(parser.canPresentRadarTable());
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(15400, &fade));
    feed(PACKET_ID_ALERT_DATA, {0x11, 0x5e, 0x56, 0xac, 0x00, 0x24, 0x80}, 17399);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(17399, &fade));
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(17400, &fade));
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
}

void test_known_zero_volume_is_preserved() {
    volume(0, 2, 9900);
    alert(10000);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(10000, &fade));
    alert(12500);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(12500, &fade));
    clearAlert(14000);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(14000, &fade));
    TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
    TEST_ASSERT_EQUAL_UINT8(2, parser.getDisplayState().muteVolume);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
}

void test_alert_without_volume_data_never_requests_a_volume_change() {
    alert(10000);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(10000, &fade));
    alert(12500);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(12500, &fade));
    clearAlert(14000);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(14000, &fade));
    TEST_ASSERT_FALSE(parser.getDisplayState().hasVolumeData);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
}

void test_reconnect_alert_before_volume_uses_new_session_baseline() {
    volume(0, 0, 9500);
    closeSession(2, 10000);
    openSession(3, 20000);
    alert(20100);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(20100, &fade));
    volume(6, 2, 20200);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(20200, &fade));
    expectFadeAndRestore(22600);
}

void test_reconnect_volume_before_alert_preserves_normal_restoration() {
    volume(0, 0, 9500);
    closeSession(2, 10000);
    openSession(3, 20000);
    volume(6, 2, 20010);
    alert(20100);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(20100, &fade));
    expectFadeAndRestore(22600);
}

void startActiveFade() {
    volume(6, 2, 9500);
    alert(10000);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(10000, &fade));
    alert(12500);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(12500, &fade));
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    feed(PACKET_ID_RESP_ALL_VOLUME, {1, 2, 6, 2}, 12600);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(12600, &fade));
}

void test_same_detector_reconnect_preserves_active_fade_restore() {
    startActiveFade();
    closeSession(2, 14000);
    openSession(3, 20000);
    feed(PACKET_ID_RESP_ALL_VOLUME, {1, 2, 6, 2}, 20100);
    const int priorCalls = ble.setVolumeCalls;
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(20100, &fade));
    TEST_ASSERT_EQUAL_INT(priorCalls + 1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
}

void test_same_detector_reconnect_alert_before_volume_preserves_active_fade_restore() {
    startActiveFade();
    closeSession(2, 14000);
    openSession(3, 20000);
    alert(20100);
    const int priorCalls = ble.setVolumeCalls;
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(20100, &fade));
    TEST_ASSERT_EQUAL_INT(priorCalls, ble.setVolumeCalls);
    feed(PACKET_ID_RESP_ALL_VOLUME, {1, 2, 6, 2}, 20200);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(20200, &fade));
    clearAlert(23000);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(23000, &fade));
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
}

void test_reconnect_requires_fresh_volume_and_preserves_known_zero() {
    volume(6, 2, 9500);
    closeSession(2, 10000);
    TEST_ASSERT_FALSE(parser.getDisplayState().hasVolumeData);
    TEST_ASSERT_FALSE(parser.getDisplayState().hasSavedVolume);
    TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
    TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().muteVolume);
    TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().savedMainVolume);
    TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().savedMuteVolume);
    openSession(3, 20000);
    TEST_ASSERT_FALSE(parser.getDisplayState().hasVolumeData);
    alert(20100);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(20100, &fade));
    alert(23000);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(23000, &fade));
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
    volume(0, 0, 23100);
    TEST_ASSERT_TRUE(parser.getDisplayState().hasVolumeData);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(23100, &fade));
    clearAlert(24000);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(24000, &fade));
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
}

void test_generation_watchdog_invalidates_volume_before_new_alert() {
    volume(0, 0, 9500);
    ble.setSessionGeneration(3);
    mockMillis = 20000;
    TEST_ASSERT_TRUE(connection.process(20000));
    TEST_ASSERT_FALSE(parser.getDisplayState().hasVolumeData);
    alert(20100);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(20100, &fade));
    volume(6, 2, 20200);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(20200, &fade));
    expectFadeAndRestore(22600);
}

void test_session_open_invalidates_volume_without_close_callback() {
    volume(0, 0, 9500);
    openSession(3, 20000);
    TEST_ASSERT_FALSE(parser.getDisplayState().hasVolumeData);
    alert(20100);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(20100, &fade));
    volume(6, 2, 20200);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(20200, &fade));
    expectFadeAndRestore(22600);
}

namespace {
struct SpeedFadeRuntime {
    SpeedMuteModule speed;
    DisplayPreviewModule preview;
    DisplayPipelineModule pipeline;
    DisplayOrchestrationModule orchestration;

    SpeedFadeRuntime() {
        speed.begin(true, 25, 3, 0);
        orchestration.begin(&display, &ble, &preview, &pipeline, &parser, &fade, &speed, &quiet, presentation);
    }

    void step(uint32_t nowMs, float mph, bool active, bool echo = true) {
        if (active) {
            alert(nowMs);
        } else {
            clearAlert(nowMs);
        }
        speed.update(mph, true, nowMs);
        const int before = ble.setVolumeCalls;
        TEST_ASSERT_TRUE(orchestration.processParsedFrame({nowMs, true, false}));
        if (echo && ble.setVolumeCalls != before) {
            temporary(ble.lastVolume, ble.lastMuteVolume, nowMs);
        }
    }

    void pendingSpeedRestore() {
        volume(6, 2, 9500);
        step(10000, 0, false);
        TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
        step(12000, 50, false, false);
        TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
        TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
        TEST_ASSERT_FALSE(quiet.canApplyAutoPushVolumeExactly());
    }

    void dropDuringFade() {
        startActiveFade();
        step(15000, 0, true);
        TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
    }
};
} // namespace

void test_idle_loop_cannot_start_a_fade_and_releases_an_expired_delay() {
    SpeedFadeRuntime runtime;
    settings.settings.alertVolumeFadeDelaySec = 1;
    volume(6, 2, 9900);
    runtime.step(10000, 50, true);
    for (uint32_t at : {11000u, 11500u, 11501u}) {
        mockMillis = at;
        TEST_ASSERT_FALSE(runtime.orchestration.processParsedFrame({at, false, false}));
        TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
        TEST_ASSERT_EQUAL(at > 11500, quiet.canApplyAutoPushVolumeExactly());
    }
    runtime.step(12000, 50, true);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
    runtime.step(13000, 50, true);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
}

void test_silence_after_fade_restores_once_without_waiting_for_another_packet() {
    SpeedFadeRuntime runtime;
    startActiveFade(); // Last radar table at 12500. The detector echoed 1/2.
    const int before = ble.setVolumeCalls;
    for (uint32_t at : {14000u, 14001u, 14076u, 15000u}) {
        mockMillis = at;
        TEST_ASSERT_FALSE(runtime.orchestration.processParsedFrame({at, false, false}));
        TEST_ASSERT_EQUAL_INT(before + (at > 14000), ble.setVolumeCalls);
    }
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    volume(6, 2, 15100);
    TEST_ASSERT_TRUE(runtime.orchestration.processParsedFrame({15100, true, false}));
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}

void test_deferred_fade_restore_can_finish_after_the_last_clear_packet() {
    SpeedFadeRuntime runtime;
    startActiveFade();
    ble.nextVolumeSendResult = SendResult::NOT_YET;
    runtime.step(13000, 50, false, false);
    const int before = ble.setVolumeCalls;
    ble.nextVolumeSendResult = SendResult::SENT;
    for (uint32_t at : {13074u, 13075u, 13150u}) {
        mockMillis = at;
        TEST_ASSERT_FALSE(runtime.orchestration.processParsedFrame({at, false, false}));
        TEST_ASSERT_EQUAL_INT(before + (at >= 13075), ble.setVolumeCalls);
    }
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
}

void test_coalesced_clear_and_same_frequency_rearms_fade() {
    SpeedFadeRuntime runtime;
    startActiveFade();
    const uint32_t lifetime = parser.alertLifetime();
    // Both publications reach the real parser before one normal owner pass.
    clearAlert(13000);
    alert(13000);
    TEST_ASSERT_EQUAL_UINT32(lifetime + 2, parser.alertLifetime());
    const int before = ble.setVolumeCalls;
    runtime.step(13000, 50, true);
    TEST_ASSERT_EQUAL_INT(before + 1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    runtime.step(14999, 50, true);
    TEST_ASSERT_EQUAL_UINT8(6, parser.getDisplayState().mainVolume);
    runtime.step(15000, 50, true);
    TEST_ASSERT_EQUAL_UINT8(1, parser.getDisplayState().mainVolume);
    runtime.step(16000, 50, false);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
}

void test_coalesced_clear_during_speed_restores_baseline_and_rearms_fade() {
    SpeedFadeRuntime runtime;
    runtime.dropDuringFade();
    const uint32_t lifetime = parser.alertLifetime();
    clearAlert(15100);
    alert(15100);
    TEST_ASSERT_EQUAL_UINT32(lifetime + 2, parser.alertLifetime());
    const int before = ble.setVolumeCalls;
    runtime.step(15100, 0, true);
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
    runtime.step(21000, 50, true);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    runtime.step(21100, 50, true);
    runtime.step(23099, 50, true);
    TEST_ASSERT_EQUAL_UINT8(6, parser.getDisplayState().mainVolume);
    runtime.step(23100, 50, true);
    TEST_ASSERT_EQUAL_UINT8(1, parser.getDisplayState().mainVolume);
    runtime.step(24000, 50, false);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    TEST_ASSERT_EQUAL_INT(0, ble.setMuteCalls);
}

void test_coalesced_clear_before_fade_restarts_the_delay() {
    SpeedFadeRuntime runtime;
    volume(6, 2, 9500);
    runtime.step(10000, 50, true);
    clearAlert(11900);
    runtime.step(11900, 50, true);
    runtime.step(13899, 50, true);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
    runtime.step(13900, 50, true);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
}

void test_coalesced_clear_preserves_known_zero_baseline() {
    SpeedFadeRuntime runtime;
    volume(0, 2, 9500);
    runtime.step(10000, 50, true);
    runtime.step(12500, 50, true);
    clearAlert(13000);
    runtime.step(13000, 50, true);
    runtime.step(15000, 50, true);
    runtime.step(16000, 50, false);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
    TEST_ASSERT_EQUAL_UINT8(2, parser.getDisplayState().muteVolume);
}

void test_coalesced_clear_cancels_deferred_fade_and_confirms_restore_pair() {
    SpeedFadeRuntime runtime;
    volume(6, 2, 9500);
    runtime.step(10000, 50, true);
    ble.nextVolumeSendResult = SendResult::NOT_YET;
    runtime.step(12500, 50, true, false);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    clearAlert(12510);
    ble.nextVolumeSendResult = SendResult::NOT_YET;
    runtime.step(12510, 50, true, false);
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    TEST_ASSERT_FALSE(quiet.canApplyAutoPushVolumeExactly());
    runtime.step(12520, 50, true, false);
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
    // Both earlier commands were deferred. Cached baseline equality cannot
    // release the obligation; the next accepted restore gets a fresh echo.
    runtime.step(12585, 50, true);
    TEST_ASSERT_EQUAL_INT(3, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    runtime.step(14509, 50, true);
    TEST_ASSERT_EQUAL_INT(3, ble.setVolumeCalls);
    runtime.step(14510, 50, true);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
}

void test_repeated_coalesced_clear_retains_unconfirmed_restore_pair() {
    SpeedFadeRuntime runtime;
    startActiveFade();
    clearAlert(13000);
    runtime.step(13000, 50, true, false);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(1, parser.getDisplayState().mainVolume);
    clearAlert(13100);
    runtime.step(13100, 50, true, false);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    TEST_ASSERT_FALSE(quiet.canApplyAutoPushVolumeExactly());
    feed(PACKET_ID_RESP_ALL_VOLUME, {6, 2, 6, 2}, 13200);
    runtime.step(15099, 50, true);
    TEST_ASSERT_EQUAL_UINT8(6, parser.getDisplayState().mainVolume);
    runtime.step(15100, 50, true);
    TEST_ASSERT_EQUAL_UINT8(1, parser.getDisplayState().mainVolume);
    runtime.step(16000, 50, false);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
}

void test_coalesced_clear_during_delayed_speed_restore_replaces_faded_target() {
    SpeedFadeRuntime runtime;
    runtime.dropDuringFade();
    runtime.step(21000, 50, true, false);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    clearAlert(21100);
    runtime.step(21100, 50, true, false);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    feed(PACKET_ID_RESP_ALL_VOLUME, {1, 2, 6, 2}, 21150);
    runtime.step(21200, 50, true, false);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    feed(PACKET_ID_RESP_ALL_VOLUME, {6, 2, 6, 2}, 21300);
    runtime.step(21300, 50, true);
    runtime.step(23299, 50, true);
    TEST_ASSERT_EQUAL_UINT8(6, parser.getDisplayState().mainVolume);
    runtime.step(23300, 50, true);
    TEST_ASSERT_EQUAL_UINT8(1, parser.getDisplayState().mainVolume);
}

void test_speed_owned_clear_rearms_same_frequency_and_restores_baseline_pair() {
    SpeedFadeRuntime runtime;
    runtime.dropDuringFade();
    const int beforeClear = ble.setVolumeCalls;
    runtime.step(15100, 0, false);
    TEST_ASSERT_EQUAL_INT(beforeClear, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
    runtime.step(20000, 0, true);
    TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
    runtime.step(21000, 50, true);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    runtime.step(21100, 50, true);
    runtime.step(22500, 50, true);
    TEST_ASSERT_EQUAL_UINT8(6, parser.getDisplayState().mainVolume);
    runtime.step(23200, 50, true);
    TEST_ASSERT_EQUAL_UINT8(1, parser.getDisplayState().mainVolume);
    runtime.step(24000, 50, false);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    TEST_ASSERT_EQUAL_INT(0, ble.setMuteCalls);
}

void test_new_lamp_band_under_speed_mute_restores_driver_volume_when_speed_rises() {
    SpeedFadeRuntime runtime;
    runtime.dropDuringFade(); // Original 6/2, then fade 1/2, then low speed 0/2.
    const int before = ble.setVolumeCalls;
    feed(PACKET_ID_DISPLAY_DATA, {0x5b, 0x5b, 0x0f, 0x24, 0x24, 0x0c, 0x04, 0x02}, 16000);
    TEST_ASSERT_FALSE(parser.canPresentRadarTable());
    TEST_ASSERT_TRUE(runtime.orchestration.processParsedFrame({16000, true, false}));
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    runtime.speed.update(50, true, 18000);
    TEST_ASSERT_TRUE(runtime.orchestration.processParsedFrame({18000, true, false}));
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(6, ble.lastVolume, "Speed release must use the driver's original pair");
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
}

void test_speed_release_keeps_fade_for_the_same_uninterrupted_alert() {
    SpeedFadeRuntime runtime;
    runtime.dropDuringFade();
    runtime.step(20000, 0, true);
    runtime.step(21000, 50, true);
    runtime.step(21100, 50, true);
    TEST_ASSERT_EQUAL_UINT8(1, parser.getDisplayState().mainVolume);
    runtime.step(24000, 50, false);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
}

void test_clear_on_speed_drop_frame_is_not_lost() {
    SpeedFadeRuntime runtime;
    startActiveFade();
    runtime.step(15000, 0, false);
    TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
    runtime.step(20000, 0, true);
    runtime.step(21000, 50, true);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
}

void test_clear_during_delayed_speed_restore_replaces_the_old_faded_target() {
    SpeedFadeRuntime runtime;
    runtime.dropDuringFade();
    runtime.step(21000, 50, true, false);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    runtime.step(21100, 50, false, false);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    feed(PACKET_ID_RESP_ALL_VOLUME, {1, 2, 6, 2}, 21150); // Late echo of the old restore.
    runtime.step(21200, 50, true, false);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    feed(PACKET_ID_RESP_ALL_VOLUME, {6, 2, 6, 2}, 21300);
    runtime.step(21300, 50, true);
    runtime.step(22500, 50, true);
    TEST_ASSERT_EQUAL_UINT8(6, parser.getDisplayState().mainVolume);
}

void test_speed_owned_clear_discards_a_deferred_fade_command() {
    SpeedFadeRuntime runtime;
    volume(6, 2, 9500);
    alert(10000);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(10000, &fade));
    ble.nextVolumeSendResult = SendResult::NOT_YET;
    alert(12500);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(12500, &fade));
    runtime.step(15000, 0, true);
    runtime.step(15100, 0, false);
    runtime.step(20000, 0, true);
    runtime.step(21000, 50, true);
    runtime.step(21100, 50, true);
    runtime.step(22500, 50, true);
    TEST_ASSERT_EQUAL_UINT8(6, parser.getDisplayState().mainVolume);
}

static void expectAutoPushBaselineAfterSpeedClear(uint8_t main, bool coalesced = false) {
    SpeedFadeRuntime runtime;
    runtime.dropDuringFade();
    TEST_ASSERT_EQUAL_INT(SendResult::SENT, quiet.sendAutoPushVolumeResult(main, 3, 0));
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolume);
    feed(PACKET_ID_RESP_ALL_VOLUME, {0, 3, main, 3}, 15050);
    if (coalesced) clearAlert(15100);
    runtime.step(15100, 0, coalesced);
    runtime.step(20000, 0, true);
    runtime.step(21000, 50, true);
    runtime.step(21100, 50, true);
    TEST_ASSERT_EQUAL_UINT8(main, parser.getDisplayState().mainVolume);
    TEST_ASSERT_EQUAL_UINT8(3, parser.getDisplayState().muteVolume);
}

void test_speed_owned_clear_preserves_new_autopush_baseline() {
    expectAutoPushBaselineAfterSpeedClear(8);
}

void test_speed_owned_clear_preserves_new_autopush_zero_baseline() {
    expectAutoPushBaselineAfterSpeedClear(0);
}

void test_coalesced_speed_clear_preserves_new_autopush_baseline() {
    expectAutoPushBaselineAfterSpeedClear(8, true);
}

void test_coalesced_speed_clear_preserves_new_autopush_zero_baseline() {
    expectAutoPushBaselineAfterSpeedClear(0, true);
}

void test_speed_owned_clear_preserves_autopush_applied_before_speed_drop() {
    SpeedFadeRuntime runtime;
    startActiveFade();
    TEST_ASSERT_EQUAL_INT(SendResult::SENT, quiet.sendAutoPushVolumeResult(8, 3, 0));
    feed(PACKET_ID_RESP_ALL_VOLUME, {8, 3, 8, 3}, 14000);
    runtime.step(15000, 0, true);
    runtime.step(15100, 0, false);
    runtime.step(20000, 0, true);
    runtime.step(21000, 50, true);
    runtime.step(21100, 50, true);
    TEST_ASSERT_EQUAL_UINT8(8, parser.getDisplayState().mainVolume);
    TEST_ASSERT_EQUAL_UINT8(3, parser.getDisplayState().muteVolume);
}

static void expectPendingAutoPushAtSpeedEntry(uint8_t main) {
    SpeedFadeRuntime runtime;
    startActiveFade();
    TEST_ASSERT_EQUAL_INT(SendResult::SENT, quiet.sendAutoPushVolumeResult(main, 3, 0));
    TEST_ASSERT_TRUE(quiet.getDesiredState().volumePending);
    TEST_ASSERT_EQUAL_UINT8(1, parser.getDisplayState().mainVolume); // No AutoPush echo yet.
    runtime.step(15000, 0, true);
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolume);
    const uint8_t temporaryMuteVolume = ble.lastMuteVolume;
    runtime.step(15100, 0, false);
    TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
    runtime.step(20000, 0, true);
    runtime.step(21000, 50, true);
    runtime.step(21100, 50, true);
    TEST_ASSERT_EQUAL_UINT8(main, parser.getDisplayState().mainVolume);
    TEST_ASSERT_EQUAL_UINT8(3, parser.getDisplayState().muteVolume);
    TEST_ASSERT_EQUAL_UINT8(3, temporaryMuteVolume);
    runtime.step(24000, 50, false);
    TEST_ASSERT_EQUAL_UINT8(main, parser.getDisplayState().mainVolume);
    TEST_ASSERT_EQUAL_UINT8(3, parser.getDisplayState().muteVolume);
}

void test_speed_entry_carries_pending_autopush_pair_before_detector_echo() {
    expectPendingAutoPushAtSpeedEntry(8);
}

void test_speed_entry_carries_pending_autopush_zero_before_detector_echo() {
    expectPendingAutoPushAtSpeedEntry(0);
}

void test_confirmed_autopush_does_not_replace_a_later_observed_manual_pair() {
    SpeedFadeRuntime runtime;
    startActiveFade();
    TEST_ASSERT_EQUAL_INT(SendResult::SENT, quiet.sendAutoPushVolumeResult(8, 3, 0));
    feed(PACKET_ID_RESP_ALL_VOLUME, {8, 3, 8, 3}, 14000);
    runtime.step(14500, 50, true);
    TEST_ASSERT_FALSE(quiet.getDesiredState().volumePending);
    volume(7, 4, 14900);
    runtime.step(15000, 0, true);
    TEST_ASSERT_TRUE(quiet.hasDriverVolume());
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(4, ble.lastMuteVolume);
    runtime.step(15100, 0, false);
    runtime.step(20000, 0, true);
    runtime.step(21000, 50, true);
    runtime.step(21100, 50, true);
    TEST_ASSERT_EQUAL_UINT8(7, parser.getDisplayState().mainVolume);
    TEST_ASSERT_EQUAL_UINT8(4, parser.getDisplayState().muteVolume);
}

void test_fade_restore_ownership_releases_only_after_detector_convergence() {
    volume(6, 2, 9500);
    alert(10000);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(10000, &fade));
    alert(12500);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(12500, &fade));
    feed(PACKET_ID_RESP_ALL_VOLUME, {1, 2, 6, 2}, 12600);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(12600, &fade));
    clearAlert(14000);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(14000, &fade));
    TEST_ASSERT_FALSE(quiet.canApplyAutoPushVolumeExactly());

    feed(PACKET_ID_RESP_ALL_VOLUME, {6, 2, 6, 2}, 14100);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(14100, &fade));
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}

void test_failed_fade_down_retains_ownership_until_override_lifecycle_clears() {
    volume(6, 2, 9500);
    alert(10000);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(10000, &fade));

    ble.nextVolumeSendResult = SendResult::FAILED;
    alert(12500);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(12500, &fade));
    TEST_ASSERT_FALSE(quiet.canApplyAutoPushVolumeExactly());

    // The unsuccessful fade never changed the detector, but VolumeFade still
    // retains its baseline and can issue a later restore. Apply stays excluded
    // until that lifecycle observes the canonical original pair and clears.
    clearAlert(14000);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(14000, &fade));
    TEST_ASSERT_FALSE(quiet.canApplyAutoPushVolumeExactly());
    volume(6, 2, 14100);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(14100, &fade));
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}

void test_not_yet_fade_down_retains_ownership_until_override_lifecycle_clears() {
    volume(6, 2, 9500);
    alert(10000);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(10000, &fade));

    ble.nextVolumeSendResult = SendResult::NOT_YET;
    alert(12500);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(12500, &fade));
    TEST_ASSERT_FALSE(quiet.canApplyAutoPushVolumeExactly());

    // Clearing the alert cancels the deferred fade-down and starts the retained
    // baseline restore. Merely sending that restore does not release ownership.
    clearAlert(14000);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(14000, &fade));
    TEST_ASSERT_FALSE(quiet.canApplyAutoPushVolumeExactly());
    volume(6, 2, 14100);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(14100, &fade));
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}

void test_different_detector_does_not_receive_old_fade_restore() {
    startActiveFade();
    closeSession(2, 14000);
    openSession(3, 20000, "AA:BB:CC:DD:EE:02");
    volume(0, 0, 20100);
    const int before = ble.setVolumeCalls;
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(20100, &fade));
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
    TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);

    // The replacement detector can start an ordinary fade with its own pair.
    volume(4, 3, 20200);
    alert(20300);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(20300, &fade));
    alert(23000);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(23000, &fade));
    clearAlert(24000);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(24000, &fade));
    TEST_ASSERT_EQUAL_UINT8(4, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(3, ble.lastMuteVolume);
}

void test_unknown_detector_discards_deferred_fade_and_prior_identity() {
    volume(6, 2, 9500);
    alert(10000);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(10000, &fade));
    ble.nextVolumeSendResult = SendResult::NOT_YET;
    alert(12500);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(12500, &fade));
    closeSession(2, 14000);
    openSession(3, 20000, nullptr);
    volume(0, 0, 20100);
    const int before = ble.setVolumeCalls;
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(20100, &fade));
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    closeSession(4, 21000);
    openSession(5, 22000); // Knowing the original address again cannot revive it.
    volume(0, 0, 22100);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(22100, &fade));
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
}

void test_different_detector_discards_speed_restore_baseline() {
    SpeedFadeRuntime runtime;
    runtime.dropDuringFade();
    closeSession(2, 16000);
    openSession(3, 20000, "AA:BB:CC:DD:EE:02");
    volume(0, 0, 20100);
    const int before = ble.setVolumeCalls;
    runtime.step(21000, 50, false);
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
}

void test_proxy_rejected_speed_drop_cannot_restore_over_phone_choice() {
    SpeedFadeRuntime runtime;
    volume(6, 2, 10000);
    ble.setProxyConnected(true);
    // Production transport rejects local writes while a phone owns the V1.
    ble.nextVolumeSendResult = SendResult::FAILED;
    runtime.step(11000, 0, false, false);
    volume(3, 1, 12000);
    runtime.step(12000, 50, false, false);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
    ble.setProxyConnected(false);
    ble.nextVolumeSendResult = SendResult::SENT;
    runtime.step(12500, 50, false, false);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(3, parser.getDisplayState().mainVolume);
    TEST_ASSERT_EQUAL_UINT8(1, parser.getDisplayState().muteVolume);

    // A later local low-speed episode captures and restores the phone's pair.
    runtime.step(15000, 0, false);
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastMuteVolume);
    runtime.step(17000, 50, false);
    TEST_ASSERT_EQUAL_UINT8(3, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastMuteVolume);
}

void test_proxy_takeover_cancels_pending_restore_without_a_parsed_frame() {
    SpeedFadeRuntime runtime;
    runtime.dropDuringFade();
    runtime.step(21000, 50, false, false);
    TEST_ASSERT_FALSE(quiet.canApplyAutoPushVolumeExactly());
    ble.setProxyConnected(true);
    const int before = ble.setVolumeCalls;
    // DriveRuntime services this owner immediately after BLE callbacks, even
    // when an interactive owner prevents any parsed-frame dispatch.
    TEST_ASSERT_TRUE(quiet.syncProxyVolumeOwnership(&fade));
    TEST_ASSERT_FALSE(runtime.orchestration.processParsedFrame({21100, false, false}));
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
    ble.setProxyConnected(false);
    volume(3, 1, 21200);
    runtime.step(21300, 50, false, false);
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
}

void test_proxy_takeover_discards_active_fade_without_replaying_after_disconnect() {
    SpeedFadeRuntime runtime;
    startActiveFade();
    ble.setProxyConnected(true);
    const int before = ble.setVolumeCalls;
    TEST_ASSERT_TRUE(quiet.syncProxyVolumeOwnership(&fade));
    TEST_ASSERT_FALSE(runtime.orchestration.processParsedFrame({13000, false, false}));
    ble.setProxyConnected(false);
    volume(3, 1, 13100);
    clearAlert(13200);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(13200, &fade));
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}

void test_speed_loss_during_packet_gap_restores_without_starting_new_drops() {
    SpeedFadeRuntime runtime;
    volume(6, 2, 10000);
    for (uint32_t cycle = 0; cycle < 1000; ++cycle) {
        const uint32_t now = UINT32_MAX - 4040u + cycle * 4000u;
        const int before = ble.setVolumeCalls;
        runtime.speed.update(0, true, now);
        TEST_ASSERT_FALSE(runtime.orchestration.processParsedFrame({now, false, false}));
        TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
        runtime.step(now, 0, false);
        TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
        runtime.speed.update(0, false, now + 1);
        ble.nextVolumeSendResult = SendResult::NOT_YET;
        for (uint32_t age : {1u, 75u, 76u, 150u, 151u}) {
            mockMillis = now + age;
            TEST_ASSERT_FALSE(runtime.orchestration.processParsedFrame({now + age, false, false}));
            TEST_ASSERT_EQUAL_INT(before + (age < 76 ? 1 : age < 151 ? 2 : 3), ble.setVolumeCalls);
        }
        TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
        TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
        volume(6, 2, now + 175);
        runtime.step(now + 175, 50, false);
        TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
    }
}

void test_speed_drop_not_yet_retries_and_restores_original_pair() {
    SpeedFadeRuntime runtime;
    volume(6, 2, 10000);
    ble.nextVolumeSendResult = SendResult::NOT_YET;
    runtime.step(11000, 0, false, false);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    volume(6, 2, 11050); // The unchanged pair before delivery still needs a retry.
    runtime.step(11050, 0, false, false);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    runtime.step(11100, 0, false);
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
    runtime.step(14000, 50, false);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
}

void test_speed_restore_survives_long_holdoff_and_requires_complete_pair() {
    SpeedFadeRuntime runtime;
    volume(6, 2, 10000);
    runtime.step(11000, 0, false);
    for (uint32_t now = 14000; now <= 17000; now += 100) {
        ble.nextVolumeSendResult = SendResult::NOT_YET;
        runtime.step(now, 50, false, false);
    }
    TEST_ASSERT_FALSE(quiet.canApplyAutoPushVolumeExactly());
    const int before = ble.setVolumeCalls;
    runtime.step(17025, 50, false, false);
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    runtime.step(17100, 50, false, false);
    TEST_ASSERT_EQUAL_INT(before + 1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);

    temporary(0, 2, 17200); // Delayed reduction feedback still requires restoration.
    runtime.step(17200, 50, false, false);
    TEST_ASSERT_FALSE(quiet.canApplyAutoPushVolumeExactly());
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    volume(6, 2, 17300);
    runtime.step(17300, 50, false, false);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
    const int confirmed = ble.setVolumeCalls;
    runtime.step(20000, 50, false, false);
    TEST_ASSERT_EQUAL_INT(confirmed, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setMuteCalls);
}

void test_late_restore_on_low_reentry_preserves_the_pair_through_fade_clear() {
    for (int clear : {0, 1, 2}) {
        const bool fading = clear != 0;
        for (bool stale : {false, true}) {
            setUp();
            SpeedFadeRuntime runtime;
            if (fading) {
                runtime.dropDuringFade();
            } else {
                volume(4, 0, 9500);
                runtime.step(15000, 0, false);
            }
            const uint8_t muted = fading ? 2 : 0;
            runtime.step(21000, 50, fading, false);
            runtime.step(22480, 50, fading, false);
            TEST_ASSERT_EQUAL_UINT8(fading ? 1 : 4, ble.lastVolume);
            if (clear == 2) runtime.step(22490, 50, false, false); // Fade clear before low.
            const int before = ble.setVolumeCalls;
            runtime.step(22500, 0, false, false);
            if (stale) {
                temporary(0, muted, 22505);
                runtime.step(22505, 0, false, false);
            }
            TEST_ASSERT_TRUE(quiet.getPresentationState().speedVolZeroActive);
            TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
            temporary(fading ? 1 : 4, muted, 22510);
            runtime.step(22510, 0, false);
            TEST_ASSERT_FALSE(quiet.hasDriverVolume());
            TEST_ASSERT_EQUAL_INT(before + 1, ble.setVolumeCalls);
            TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
            runtime.step(22520, 0, false);
            runtime.step(25000, 50, false);
            TEST_ASSERT_EQUAL_UINT8(fading ? 6 : 4, parser.getDisplayState().mainVolume);
            TEST_ASSERT_EQUAL_UINT8(muted, parser.getDisplayState().muteVolume);
        }
    }
}

void test_low_reentry_accepts_a_knob_change_and_recovers_a_lost_restore() {
    for (int choice : {0, 1, 2}) {
        const bool knob = choice != 0;
        setUp();
        SpeedFadeRuntime runtime;
        volume(4, 0, 9500);
        runtime.step(10000, 0, false);
        runtime.step(12000, 50, false, false);
        runtime.step(13480, 50, false, false);
        const int before = ble.setVolumeCalls;
        runtime.step(13500, 0, false);
        // A fresh reduced panel after the feedback window retires the
        // exception. Even a later turn to the old baseline must win.
        temporary(0, 0, choice == 1 ? 13520 : 13600);
        runtime.step(choice == 1 ? 13520 : 13600, 0, false);
        if (knob) volume(4, choice == 1 ? 2 : 0, 13700);
        runtime.step(13700, 0, false);
        TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
        runtime.step(16000, 50, false);
        TEST_ASSERT_EQUAL_INT(before + (knob ? 0 : 1), ble.setVolumeCalls);
        TEST_ASSERT_EQUAL_UINT8(4, parser.getDisplayState().mainVolume);
        TEST_ASSERT_EQUAL_UINT8(choice == 1 ? 2 : 0, parser.getDisplayState().muteVolume);
    }
}

void test_manual_pair_before_late_feedback_retires_both_speed_writes() {
    SpeedFadeRuntime runtime;
    volume(4, 0, 9500);
    runtime.step(10000, 0, false);
    runtime.step(12000, 50, false, false);
    runtime.step(13480, 50, false, false);
    const int before = ble.setVolumeCalls;
    runtime.step(13500, 0, false);
    volume(7, 0, 13520);
    runtime.step(13520, 0, false);
    TEST_ASSERT_TRUE(quiet.hasDriverVolume());
    volume(4, 0, 13560);
    runtime.step(13560, 0, false);
    runtime.step(16000, 50, false);
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
}

void test_speed_reentry_preserves_unconfirmed_restore_pair() {
    SpeedFadeRuntime runtime;
    volume(6, 2, 10000);
    runtime.step(11000, 0, false);
    ble.nextVolumeSendResult = SendResult::NOT_YET;
    runtime.step(14000, 50, false, false);
    runtime.step(15500, 0, false);
    TEST_ASSERT_TRUE(runtime.speed.getState().muteActive);
    runtime.step(18000, 50, false, false);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
}

void test_live_new_threat_restore_retries_until_complete_pair_after_long_holdoff() {
    startActiveFade();
    // New Ka priority, 35.500 GHz. Transport acceptance does not update the
    // production parser's canonical pair: model an unapplied detector write.
    feed(PACKET_ID_ALERT_DATA, {0x11, 0x8A, 0xAC, 0xAC, 0x00, 0x22, 0x80}, 13000);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(13000, &fade));
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    const int firstRestore = ble.setVolumeCalls;
    quiet.executeVolumeFade(13010, &fade);
    TEST_ASSERT_EQUAL_INT(firstRestore, ble.setVolumeCalls);
    for (uint32_t now = 13100; now <= 17000; now += 100) {
        ble.nextVolumeSendResult = SendResult::NOT_YET;
        quiet.executeVolumeFade(now, &fade);
    }
    TEST_ASSERT_GREATER_THAN_INT(firstRestore, ble.setVolumeCalls);
    TEST_ASSERT_TRUE(fade.hasActiveVolumeOverride());
    TEST_ASSERT_FALSE(quiet.canApplyAutoPushVolumeExactly());
    ble.nextVolumeSendResult = SendResult::SENT;
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(17100, &fade));
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);

    temporary(1, 2, 17200); // Delayed reduction feedback cannot acknowledge restoration.
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(17200, &fade));
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    clearAlert(17300);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(17300, &fade));
    volume(6, 2, 17400);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(17400, &fade));
    TEST_ASSERT_FALSE(fade.hasActiveVolumeOverride());
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
    const int confirmed = ble.setVolumeCalls;
    quiet.executeVolumeFade(20000, &fade);
    TEST_ASSERT_EQUAL_INT(confirmed, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_INT(0, ble.setMuteCalls);
}

void test_invalid_speed_restore_survives_same_detector_reconnect_without_default_confirmation() {
    SpeedFadeRuntime runtime;
    volume(6, 2, 10000);
    runtime.step(11000, 0, false);
    runtime.speed.update(0, false, 11100);
    ble.nextVolumeSendResult = SendResult::FAILED;
    TEST_ASSERT_TRUE(quiet.processSpeedVolume(11100, runtime.speed, &fade));
    closeSession(2, 11200);
    openSession(3, 20000);
    const int before = ble.setVolumeCalls;
    TEST_ASSERT_TRUE(quiet.processSpeedVolume(20000, runtime.speed, &fade));
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    TEST_ASSERT_FALSE(quiet.canApplyAutoPushVolumeExactly());
    temporary(0, 2, 20100);
    TEST_ASSERT_TRUE(quiet.processSpeedVolume(20100, runtime.speed, &fade));
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    volume(6, 2, 20200);
    TEST_ASSERT_FALSE(quiet.processSpeedVolume(20200, runtime.speed, &fade));
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}

void test_new_profile_supersedes_long_pending_speed_restore_including_zero() {
    for (uint8_t target : {uint8_t(8), uint8_t(0)}) {
        setUp();
        SpeedFadeRuntime runtime;
        volume(6, 2, 10000);
        runtime.step(11000, 0, false);
        ble.nextVolumeSendResult = SendResult::NOT_YET;
        runtime.step(14000, 50, false, false);
        TEST_ASSERT_EQUAL_INT(SendResult::SENT, quiet.sendAutoPushVolumeResult(target, 3, 0));
        runtime.step(18000, 50, false, false);
        TEST_ASSERT_EQUAL_UINT8(target, ble.lastVolume);
        TEST_ASSERT_EQUAL_UINT8(3, ble.lastMuteVolume);
        volume(target, 3, 18100);
        runtime.step(18100, 50, false, false);
        TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
    }
}

void test_reappearing_same_frequency_rearms_while_clear_restore_is_pending() {
    startActiveFade();
    clearAlert(13000);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(13000, &fade));
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);

    // A separate policy pass has already consumed the clear. The same
    // frequency returns before the restored volume reaches the parser.
    alert(13020);
    quiet.executeVolumeFade(13020, &fade);
    volume(6, 2, 13100);
    alert(13100);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(13100, &fade));
    alert(15099);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(15099, &fade));
    alert(15100);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(15100, &fade));
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
}

void test_new_priority_gets_full_delay_after_waiting_for_saved_volume() {
    startActiveFade();
    ble.requestAllVolumeSendHook = nullptr;
    for (uint32_t t = 13000; t < 14900; t += 50) {
        secondKa(t);
        quiet.executeVolumeFade(t, &fade);
    }
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    TEST_ASSERT_GREATER_THAN(0, ble.requestAllVolumeCalls);

    // The detector is still at the old fade level during the saved-pair read.
    temporary(1, 2, 14900);
    secondKa(14900);
    quiet.executeVolumeFade(14900, &fade);
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    temporary(6, 2, 14950);
    for (uint32_t t = 14950; t < 16950; t += 50) {
        secondKa(t);
        quiet.executeVolumeFade(t, &fade);
        TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
    }
    secondKa(16950);
    quiet.executeVolumeFade(16950, &fade);
    TEST_ASSERT_EQUAL_INT(3, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
}

void test_restoring_late_in_delay_does_not_immediately_refade_a_new_threat() {
    startActiveFade();
    secondKa(13000);
    ble.nextVolumeSendResult = SendResult::NOT_YET;
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(13000, &fade));
    secondKa(14800);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(14800, &fade));
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    volume(6, 2, 14900);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(14900, &fade));
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(15000, &fade));
    secondKa(16899);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(16899, &fade));
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(16900, &fade));
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
}

void test_delayed_live_restore_sounds_before_refade_and_then_honors_new_profile() {
    startActiveFade();
    secondKa(13000);
    ble.nextVolumeSendResult = SendResult::FAILED;
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(13000, &fade));
    secondKa(17000);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(17000, &fade));
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    volume(6, 2, 17100);
    const int confirmed = ble.setVolumeCalls;
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(17100, &fade));
    secondKa(19099);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(19099, &fade));
    TEST_ASSERT_EQUAL_INT(confirmed, ble.setVolumeCalls);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(19100, &fade));
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    temporary(1, 2, 19200);
    clearAlert(20000);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(20000, &fade));
    volume(6, 2, 20100);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(20100, &fade));
    TEST_ASSERT_TRUE(quiet.beginAutoPushVolumeTransaction());
    TEST_ASSERT_EQUAL_INT(SendResult::SENT, quiet.sendAutoPushVolumeResult(0, 3, 0));
    volume(0, 3, 20200);
    quiet.endAutoPushVolumeTransaction(true);
    alert(21000);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(21000, &fade));
    alert(24000);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(24000, &fade));
    clearAlert(25000);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(25000, &fade));
    TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
    TEST_ASSERT_EQUAL_UINT8(3, parser.getDisplayState().muteVolume);
}

void test_pending_new_threat_restore_yields_to_proxy_and_changed_detector() {
    for (bool proxy : {false, true}) {
        setUp();
        startActiveFade();
        feed(PACKET_ID_ALERT_DATA, {0x11, 0x8A, 0xAC, 0xAC, 0x00, 0x22, 0x80}, 13000);
        TEST_ASSERT_TRUE(quiet.executeVolumeFade(13000, &fade));
        const int before = ble.setVolumeCalls;
        if (proxy) {
            ble.setProxyConnected(true);
            TEST_ASSERT_TRUE(quiet.syncProxyVolumeOwnership(&fade));
            ble.setProxyConnected(false);
        } else {
            closeSession(2, 14000);
            openSession(3, 20000, "AA:BB:CC:DD:EE:02");
        }
        volume(3, 1, 20100);
        clearAlert(20200);
        TEST_ASSERT_FALSE(quiet.executeVolumeFade(20200, &fade));
        TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
        TEST_ASSERT_FALSE(fade.hasActiveVolumeOverride());
        TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
    }
}

// A detector can echo the reduction after policy has already released it. Use
// the real parsed-frame owner and canonical packets; BLE delivery is the first
// mocked boundary. Both ordinary feedback and the delayed-feedback schedule
// must retain the restore through SENT, NOT_YET and FAILED transport outcomes.
void test_delayed_reduction_feedback_cannot_confirm_an_unsent_restore() {
    for (bool speedOwner : {false, true}) {
        for (bool dropObserved : {false, true}) {
            for (SendResult restoreResult : {SendResult::SENT, SendResult::NOT_YET, SendResult::FAILED}) {
                setUp();
                SpeedFadeRuntime runtime;
                volume(6, 2, 10000);
                if (speedOwner) {
                    runtime.step(11000, 0, false, false);
                } else {
                    runtime.step(10000, 50, true, false);
                    runtime.step(12500, 50, true, false);
                }
                TEST_ASSERT_EQUAL_UINT8(speedOwner ? 0 : 1, ble.lastVolume);
                TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
                if (dropObserved) temporary(speedOwner ? 0 : 1, 2, 12501);
                // This original pair entered before restoration. Parse it only
                // after the write: it must not count as later detector evidence.
                const uint32_t queuedBaseline = ble.noteV1NotificationIngress();
                ble.nextVolumeSendResult = restoreResult;
                if (speedOwner) runtime.speed.update(0, false, 12600);
                clearAlert(12600);
                runtime.orchestration.processParsedFrame({12600, true, false});
                TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
                TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
                feed(PACKET_ID_RESP_ALL_VOLUME, {6, 2, 6, 2}, 12610, queuedBaseline);
                runtime.orchestration.processParsedFrame({12610, true, false});
                TEST_ASSERT_FALSE(quiet.canApplyAutoPushVolumeExactly());
                TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
                // Now the delayed drop becomes visible. Both owners must retry.
                temporary(speedOwner ? 0 : 1, 2, 12700);
                runtime.orchestration.processParsedFrame({12700, true, false});
                TEST_ASSERT_EQUAL_INT(3, ble.setVolumeCalls);
                TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
                TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
                volume(6, 2, 12710);
                runtime.orchestration.processParsedFrame({12710, true, false});
                TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
                runtime.orchestration.processParsedFrame({14000, true, false});
                TEST_ASSERT_EQUAL_INT(3, ble.setVolumeCalls);
            }
        }
    }
}

void test_restore_accepts_volume_feedback_received_inside_the_send() {
    static uint32_t duringSendIngress = 0;
    for (bool speedOwner : {false, true}) {
        setUp();
        SpeedFadeRuntime runtime;
        volume(6, 2, 10000);
        if (speedOwner) runtime.step(11000, 0, false);
        else {
            runtime.step(10000, 50, true);
            runtime.step(12500, 50, true);
        }
        if (speedOwner) runtime.speed.update(0, false, 12600);
        clearAlert(12600);
        ble.setVolumeSendHook = [] { duringSendIngress = ble.noteV1NotificationIngress(); };
        runtime.orchestration.processParsedFrame({12600, true, false});
        ble.setVolumeSendHook = nullptr;
        TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
        TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
        // As on hardware, the callback arrived during the synchronous write,
        // and the main loop parses its canonical volume packet after return.
        feed(PACKET_ID_RESP_ALL_VOLUME, {6, 2, 6, 2}, 12610, duringSendIngress);
        runtime.orchestration.processParsedFrame({12610, true, false});
        TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
        runtime.orchestration.processParsedFrame({14000, true, false});
        TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
    }
}

void test_restore_acknowledgement_survives_retry_and_ingress_rollover() {
    for (bool speedOwner : {false, true}) {
        setUp();
        SpeedFadeRuntime runtime;
        // Start before the first notification so that the alert clear is
        // newer than its alert even when the ingress counter wraps.
        ble.v1NotificationIngressSequenceValue = UINT32_MAX - (speedOwner ? 5u : 6u);
        volume(6, 2, 10000);
        if (speedOwner) runtime.step(11000, 0, false);
        else {
            runtime.step(10000, 50, true);
            runtime.step(12500, 50, true);
        }
        TEST_ASSERT_EQUAL_UINT32(UINT32_MAX - 2, ble.latestV1NotificationIngressSequence());
        if (speedOwner) runtime.speed.update(0, false, 12600);
        clearAlert(12600);
        runtime.orchestration.processParsedFrame({12600, true, false});
        TEST_ASSERT_EQUAL_INT(1, ble.requestAllVolumeCalls);
        const uint32_t acknowledgement = ble.noteV1NotificationIngress();
        TEST_ASSERT_EQUAL_UINT32(1, acknowledgement);
        clearAlert(12700);
        runtime.orchestration.processParsedFrame({12700, true, false});
        TEST_ASSERT_EQUAL_INT(3, ble.setVolumeCalls);
        // Receipt after the first send still acknowledges it if a retry was
        // transmitted before this already-queued packet reached the parser.
        feed(PACKET_ID_RESP_ALL_VOLUME, {6, 2, 6, 2}, 12710, acknowledgement);
        runtime.orchestration.processParsedFrame({12710, true, false});
        TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
        TEST_ASSERT_EQUAL_INT(3, ble.setVolumeCalls);
    }
}

void startUnconfirmedFade() {
    ble.enforceVolumeFlowControl = true;
    ble.onV1DisplayFlowControl(false);
    volume(6, 2, 9500);
    alert(10000);
    TEST_ASSERT_FALSE(quiet.executeVolumeFade(10000, &fade));
    alert(12500);
    TEST_ASSERT_TRUE(quiet.executeVolumeFade(12500, &fade));
    TEST_ASSERT_EQUAL_UINT32(1, ble.volumeWriteRevision());
}

void test_rejected_fade_retries_only_after_holdoff_then_stops_on_confirmation() {
    startUnconfirmedFade();
    feed(0x65, {0x39}, 12510);
    TEST_ASSERT_TRUE(ble.volumeWriteRejected(1));
    alert(12600);
    quiet.executeVolumeFade(12600, &fade);
    TEST_ASSERT_EQUAL_UINT32(1, ble.volumeWriteRevision()); // Explicit rejection still holds the write.
    const uint8_t busy[] = {0x39};
    ble.onV1Busy(busy, 1);
    ble.onV1DisplayFlowControl(false);
    alert(12700);
    quiet.executeVolumeFade(12700, &fade);
    TEST_ASSERT_EQUAL_UINT32(1, ble.volumeWriteRevision()); // First display after busy still holds it.
    ble.onV1DisplayFlowControl(false);
    quiet.executeVolumeFade(12710, &fade);
    TEST_ASSERT_EQUAL_UINT32(1, ble.volumeWriteRevision()); // Retry interval remains bounded.
    volume(6, 2, 12800);
    alert(12800);
    quiet.executeVolumeFade(12800, &fade);
    TEST_ASSERT_EQUAL_UINT32(2, ble.volumeWriteRevision());
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    temporary(1, 2, 12900);
    quiet.executeVolumeFade(12900, &fade);
    // A later duplicate rejection cannot reopen an already confirmed action.
    feed(0x65, {0x39}, 12910);
    ble.onV1DisplayFlowControl(false);
    for (uint32_t now = 13000; now < 60000; now += 100) {
        temporary(1, 2, now); alert(now); quiet.executeVolumeFade(now, &fade);
    }
    TEST_ASSERT_EQUAL_UINT32(2, ble.volumeWriteRevision());
}

void test_unconfirmed_fade_without_explicit_rejection_is_not_periodically_replayed() {
    startUnconfirmedFade();
    for (uint32_t now = 12600; now < 30000; now += 100) {
        volume(6, 2, now); alert(now); quiet.executeVolumeFade(now, &fade);
    }
    TEST_ASSERT_EQUAL_UINT32(1, ble.volumeWriteRevision());
}

void test_rejected_fade_yields_to_manual_pair_new_writer_and_session() {
    for (unsigned newer = 0; newer < 3; ++newer) {
        setUp(); startUnconfirmedFade();
        feed(0x65, {0x39}, 12510);
        alert(12600); quiet.executeVolumeFade(12600, &fade); // Held pending retry.
        ble.onV1DisplayFlowControl(false);
        if (newer == 0) volume(7, 4, 12700); // Detector/manual observation.
        if (newer == 1) TEST_ASSERT_EQUAL_INT(SendResult::SENT, quiet.sendAutoPushVolumeResult(8, 3, 0));
        if (newer == 2) ble.setSessionGeneration(2);
        const uint32_t writes = ble.volumeWriteRevision();
        for (uint32_t now = 12800; now < 15000; now += 100) {
            alert(now); quiet.executeVolumeFade(now, &fade);
        }
        TEST_ASSERT_EQUAL_UINT32(writes, ble.volumeWriteRevision());
    }
}

void test_rejected_fade_yields_to_phone_and_disabled_setting() {
    for (bool phone : {false, true}) {
        setUp(); startUnconfirmedFade();
        feed(0x65, {0x39}, 12510);
        ble.onV1DisplayFlowControl(false);
        if (phone) ble.setProxyConnected(true);
        else settings.settings.alertVolumeFadeEnabled = false;
        alert(12600); quiet.executeVolumeFade(12600, &fade);
        TEST_ASSERT_EQUAL_UINT32(1, ble.volumeWriteRevision());
    }
}

void test_rejected_fade_releases_new_threat_before_any_reduction() {
    for (bool coalescedClear : {false, true}) {
        setUp(); startUnconfirmedFade();
        feed(0x65, {0x39}, 12510);
        ble.onV1DisplayFlowControl(false);
        if (coalescedClear) { clearAlert(12600); alert(12601); }
        else feed(PACKET_ID_ALERT_DATA, {0x11, 0x8A, 0xAC, 0xAC, 0x00, 0x22, 0x80}, 12601);
        quiet.executeVolumeFade(12601, &fade);
        TEST_ASSERT_EQUAL_UINT32(2, ble.volumeWriteRevision());
        TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume); // Restore wins over the rejected reduction.
        volume(6, 2, 12700);
        quiet.executeVolumeFade(12700, &fade);
        TEST_ASSERT_EQUAL_UINT32(2, ble.volumeWriteRevision());
    }
}

void manualDisplayVolume(uint8_t main, uint8_t muted, uint32_t nowMs) {
    savedMain = main;
    savedMuted = muted;
    feed(PACKET_ID_DISPLAY_DATA,
         {0x06, 0x06, 0x07, 0x22, 0x22, 0x0C, 0,
          static_cast<uint8_t>((main << 4) | muted)}, nowMs);
    TEST_ASSERT_EQUAL_UINT8(main, parser.getDisplayState().mainVolume);
    TEST_ASSERT_EQUAL_UINT8(muted, parser.getDisplayState().muteVolume);
}

void test_manual_pair_retires_fade_across_the_complete_restore_lifecycle() {
    // Captured delay, unapplied/rejected/confirmed reduction, and accepted
    // restoration all yield to a fresh manual pair, including explicit zero
    // and a mute-only change. Clear may arrive in the very same owner pass.
    for (unsigned stage = 0; stage < 5; ++stage) {
        for (unsigned pair = 0; pair < 3; ++pair) {
            for (bool coalescedClear : {false, true}) {
                setUp();
                volume(6, 2, 9500);
                alert(10000);
                quiet.executeVolumeFade(10000, &fade);
                if (stage > 0) {
                    alert(12500);
                    quiet.executeVolumeFade(12500, &fade);
                }
                if (stage == 2) feed(0x65, {0x39}, 12510);
                if (stage >= 3) {
                    temporary(1, 2, 12510);
                    quiet.executeVolumeFade(12510, &fade);
                }
                if (stage == 4) {
                    clearAlert(12600);
                    quiet.executeVolumeFade(12600, &fade);
                    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
                }
                const uint8_t main = pair == 0 ? 0 : pair == 1 ? 3 : 6;
                const uint8_t muted = pair == 2 ? 1 : 4;
                manualDisplayVolume(main, muted, 12700);
                if (coalescedClear) clearAlert(12700);
                const int before = ble.setVolumeCalls;
                quiet.executeVolumeFade(12700, &fade);
                TEST_ASSERT_FALSE(fade.hasActiveVolumeOverride());
                for (uint32_t now = 12800; now < 18000; now += 100)
                    quiet.executeVolumeFade(now, &fade);
                clearAlert(18000);
                quiet.executeVolumeFade(18000, &fade);
                TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
                TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
            }
        }
    }
}

void test_manual_pair_becomes_the_next_threats_baseline_without_old_restore() {
    for (uint8_t manualMain : {uint8_t(0), uint8_t(3)}) {
        setUp();
        startActiveFade();
        manualDisplayVolume(manualMain, 4, 12700);
        const int before = ble.setVolumeCalls;
        quiet.executeVolumeFade(12700, &fade);
        secondKa(14000);
        quiet.executeVolumeFade(14000, &fade);
        TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
        secondKa(16100);
        quiet.executeVolumeFade(16100, &fade);
        if (manualMain != 0) {
            TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
            TEST_ASSERT_EQUAL_UINT8(4, ble.lastMuteVolume);
            temporary(1, 4, 16110);
            quiet.executeVolumeFade(16110, &fade);
            clearAlert(17000);
            quiet.executeVolumeFade(17000, &fade);
            TEST_ASSERT_EQUAL_UINT8(3, ble.lastVolume);
            TEST_ASSERT_EQUAL_UINT8(4, ble.lastMuteVolume);
            volume(3, 4, 17010);
            quiet.executeVolumeFade(17010, &fade);
        } else {
            clearAlert(17000);
            quiet.executeVolumeFade(17000, &fade);
            TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
        }
        TEST_ASSERT_FALSE(fade.hasActiveVolumeOverride());
    }
}

void test_new_writer_retires_fade_authority_before_its_volume_echo() {
    for (bool confirmed : {false, true}) {
        setUp();
        if (confirmed) startActiveFade();
        else startUnconfirmedFade();
        ble.onV1DisplayFlowControl(false);
        TEST_ASSERT_EQUAL_INT(SendResult::SENT, quiet.sendAutoPushVolumeResult(0, 4, 0));
        const int before = ble.setVolumeCalls;
        clearAlert(13000);
        quiet.executeVolumeFade(13000, &fade);
        TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
        TEST_ASSERT_FALSE(fade.hasActiveVolumeOverride());
        volume(0, 4, 13100);
        quiet.executeVolumeFade(13100, &fade);
        TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    }
}

void test_speed_handoff_cannot_revive_a_fade_baseline_superseded_in_the_same_frame() {
    for (bool clearOnEntry : {false, true}) {
        for (uint8_t manualMain : {uint8_t(0), uint8_t(3)}) {
            setUp();
            SpeedFadeRuntime runtime;
            startActiveFade();
            manualDisplayVolume(manualMain, 4, 14000);
            runtime.step(14000, 0, !clearOnEntry);
            TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolume);
            TEST_ASSERT_EQUAL_UINT8(4, ble.lastMuteVolume);
            runtime.step(15000, 0, false);
            runtime.step(18000, 50, false);
            TEST_ASSERT_EQUAL_UINT8(manualMain, ble.lastVolume);
            TEST_ASSERT_EQUAL_UINT8(4, ble.lastMuteVolume);
            const int before = ble.setVolumeCalls;
            runtime.step(18100, 50, false);
            TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
            TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
        }
    }
}

void completePriorityTable(unsigned count, unsigned priority, uint16_t firstMHz, uint32_t nowMs) {
    for (unsigned i = 0; i < count; ++i) {
        const uint16_t mhz = static_cast<uint16_t>(firstMHz + i * 10);
        feed(PACKET_ID_ALERT_DATA,
             {static_cast<uint8_t>(((i + 1) << 4) | count), static_cast<uint8_t>(mhz >> 8),
              static_cast<uint8_t>(mhz), 0xAC, 0, 0x24, static_cast<uint8_t>(i == priority ? 0x80 : 0)},
             nowMs);
    }
    TEST_ASSERT_EQUAL_UINT32(count, parser.getAlertCount());
    AlertData selected{};
    TEST_ASSERT_TRUE(parser.getRenderablePriorityAlert(selected));
    TEST_ASSERT_EQUAL_UINT32(firstMHz + priority * 10, selected.frequency);
}

void checkFadeHistory(unsigned priorities, bool completeTable) {
    volume(6, 2, 9900);
    uint32_t now = 10000;
    for (unsigned priority = 0; priority < priorities; ++priority) {
        const auto publish = [&](uint32_t atMs) {
            completePriorityTable(completeTable ? 15 : 1, completeTable ? priority : 0,
                                  completeTable ? 24050 : 24000 + priority * 10, atMs);
        };
        publish(now);
        quiet.executeVolumeFade(now, &fade);
        if (priority > 0) {
            TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
            volume(6, 2, now + 100);
            publish(now + 100);
            quiet.executeVolumeFade(now + 100, &fade);
        }
        publish(now + 2500);
        quiet.executeVolumeFade(now + 2500, &fade);
        TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
        temporary(1, 2, now + 2510);
        const int before = ble.setVolumeCalls;
        for (uint32_t offset = 2510; offset < 4000; offset += 100) {
            publish(now + offset);
            quiet.executeVolumeFade(now + offset, &fade);
        }
        TEST_ASSERT_EQUAL_INT_MESSAGE(before, ble.setVolumeCalls,
                                     "An unchanged priority must remain faded after history fills");
        now += 4000;
    }
    if (completeTable) {
        const int before = ble.setVolumeCalls;
        for (unsigned priority = 0; priority < 15; ++priority) {
            completePriorityTable(15, priority, 24050, now++);
            quiet.executeVolumeFade(now, &fade);
        }
        TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    }
    clearAlert(now + 100);
    quiet.executeVolumeFade(now + 100, &fade);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    volume(6, 2, now + 110);
    quiet.executeVolumeFade(now + 110, &fade);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}

void test_all_fifteen_table_priorities_remain_faded() { checkFadeHistory(15, true); }
void test_long_continuous_encounter_remembers_each_current_priority() { checkFadeHistory(64, false); }

void test_same_detector_reconnect_keeps_normal_speed_restore_retry_interval() {
    SpeedFadeRuntime runtime;
    runtime.pendingSpeedRestore();
    closeSession(2, 12010);
    openSession(3, 12040);
    temporary(0, 2, 12050);
    const int before = ble.setVolumeCalls;
    TEST_ASSERT_TRUE(quiet.processSpeedVolume(12074, runtime.speed, &fade));
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    TEST_ASSERT_TRUE(quiet.processSpeedVolume(12075, runtime.speed, &fade));
    TEST_ASSERT_EQUAL_INT(before + 1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    volume(6, 2, 12090);
    TEST_ASSERT_FALSE(quiet.processSpeedVolume(12090, runtime.speed, &fade));
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}

void test_speed_restore_respects_new_manual_zero() {
    SpeedFadeRuntime runtime;
    runtime.pendingSpeedRestore();
    manualDisplayVolume(0, 4, 12100);
    const int before = ble.setVolumeCalls;
    quiet.processSpeedVolume(12200, runtime.speed, &fade);
    TEST_ASSERT_EQUAL_INT_MESSAGE(before, ble.setVolumeCalls,
        "Pending speed restore overwrote newer canonical driver zero/4 with old6/2");
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}
void test_speed_restore_respects_new_manual_current_volume() {
    SpeedFadeRuntime runtime;
    runtime.pendingSpeedRestore();
    feed(PACKET_ID_RESP_CURRENT_VOLUME, {3, 4}, 12100);
    const int before = ble.setVolumeCalls;
    quiet.processSpeedVolume(12200, runtime.speed, &fade);
    TEST_ASSERT_EQUAL_INT_MESSAGE(before, ble.setVolumeCalls,
        "Pending speed restore overwrote newer canonical driver3/4 with old6/2");
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}
void test_speed_restore_respects_new_manual_all_volume() {
    SpeedFadeRuntime runtime;
    runtime.pendingSpeedRestore();
    volume(3, 4, 12100);
    const int before = ble.setVolumeCalls;
    quiet.processSpeedVolume(12200, runtime.speed, &fade);
    TEST_ASSERT_EQUAL_INT_MESSAGE(before, ble.setVolumeCalls,
        "Pending speed restore overwrote newer canonical all-volume3/4 with old6/2");
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}
void test_pending_restore_retries_original_reduced_pair_control() {
    SpeedFadeRuntime runtime;
    runtime.pendingSpeedRestore();
    temporary(0, 2, 12100);
    const int before = ble.setVolumeCalls;
    TEST_ASSERT_TRUE(quiet.processSpeedVolume(12200, runtime.speed, &fade));
    TEST_ASSERT_EQUAL_INT(before + 1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
}
void test_matching_restore_releases_control() {
    SpeedFadeRuntime runtime;
    runtime.pendingSpeedRestore();
    volume(6, 2, 12100);
    const int before = ble.setVolumeCalls;
    TEST_ASSERT_FALSE(quiet.processSpeedVolume(12200, runtime.speed, &fade));
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}
void test_deferred_speed_restore_respects_new_manual_pair() {
    SpeedFadeRuntime runtime;
    volume(6, 2, 9500);
    runtime.step(10000, 0, false);
    ble.nextVolumeSendResult = SendResult::NOT_YET;
    runtime.step(12000, 50, false, false);
    feed(PACKET_ID_RESP_CURRENT_VOLUME, {3, 2}, 12100);
    const int before = ble.setVolumeCalls;
    runtime.step(12200, 50, false, false);
    TEST_ASSERT_EQUAL_INT_MESSAGE(before, ble.setVolumeCalls, "Deferred speed restoration revived old baseline");
}
void test_rejected_speed_restore_respects_new_manual_pair() {
    SpeedFadeRuntime runtime;
    runtime.pendingSpeedRestore();
    feed(0x65, {0x39}, 12050);
    TEST_ASSERT_TRUE(ble.volumeWriteRejected(ble.volumeWriteRevision()));
    feed(PACKET_ID_RESP_CURRENT_VOLUME, {3, 2}, 12100);
    const int before = ble.setVolumeCalls;
    runtime.step(12200, 50, false, false);
    TEST_ASSERT_EQUAL_INT_MESSAGE(before, ble.setVolumeCalls, "Rejected speed restoration revived old baseline");
}
void test_fade_handoff_speed_restore_respects_new_manual_pair() {
    SpeedFadeRuntime runtime;
    runtime.dropDuringFade();
    runtime.step(18000, 0, false); // Speed mute takes over from fade.
    runtime.step(21000, 50, false, false);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    manualDisplayVolume(0, 4, 21100);
    const int before = ble.setVolumeCalls;
    runtime.step(21200, 50, false, false);
    TEST_ASSERT_EQUAL_INT_MESSAGE(before, ble.setVolumeCalls, "Speed revived former fade baseline over driver choice");
}
void test_low_speed_reentry_does_not_carry_superseded_pending_restore() {
    SpeedFadeRuntime runtime;
    runtime.pendingSpeedRestore();
    volume(3, 4, 14000);
    runtime.step(14000, 0, false);
    runtime.step(16000, 50, false, false);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(3, ble.lastVolume, "New low-speed episode carried obsolete6/2 instead of current3/4");
    TEST_ASSERT_EQUAL_UINT8(4, ble.lastMuteVolume);
}
void test_new_autopush_pair_replaces_pending_restore_control() {
    SpeedFadeRuntime runtime;
    runtime.pendingSpeedRestore();
    TEST_ASSERT_EQUAL_INT(SendResult::SENT, quiet.sendAutoPushVolumeResult(8, 3, 0));
    temporary(0, 2, 12100);
    runtime.step(12200, 50, false, false);
    TEST_ASSERT_EQUAL_UINT8(8, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(3, ble.lastMuteVolume);
    volume(8, 3, 12300);
    runtime.step(12300, 50, false, false);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}
void test_confirmed_speed_restore_leaves_later_manual_pair_control() {
    SpeedFadeRuntime runtime;
    runtime.pendingSpeedRestore();
    volume(6, 2, 12100);
    runtime.step(12100, 50, false, false);
    const int before = ble.setVolumeCalls;
    volume(0, 4, 12200);
    runtime.step(12200, 50, false, false);
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}
void test_phone_takeover_retires_pending_speed_restore_control() {
    SpeedFadeRuntime runtime;
    runtime.pendingSpeedRestore();
    const int before = ble.setVolumeCalls;
    ble.setProxyConnected(true);
    quiet.syncProxyVolumeOwnership(&fade);
    runtime.step(12100, 50, false, false);
    ble.setProxyConnected(false);
    volume(0, 4, 12200);
    runtime.step(12200, 50, false, false);
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}
void test_different_detector_retires_pending_speed_restore_control() {
    SpeedFadeRuntime runtime;
    runtime.pendingSpeedRestore();
    const int before = ble.setVolumeCalls;
    closeSession(2, 12500);
    openSession(3, 13000, "AA:BB:CC:DD:EE:02");
    volume(0, 4, 13100);
    runtime.step(13200, 50, false, false);
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}
void activeReductionThenReconnect(SpeedFadeRuntime& runtime, const char* address = "AA:BB:CC:DD:EE:01") {
    volume(6, 2, 9500);
    runtime.step(10000, 0, false);
    TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
    TEST_ASSERT_EQUAL_UINT8(2, parser.getDisplayState().muteVolume);
    closeSession(2, 11000);
    openSession(3, 15000, address);
    TEST_ASSERT_FALSE(parser.getDisplayState().hasVolumeData);
}

void test_reconnect_alert_before_pair_waits_for_the_detector() {
    SpeedFadeRuntime runtime;
    activeReductionThenReconnect(runtime);
    const int before = ble.setVolumeCalls;
    runtime.step(15100, 50, true, false);
    TEST_ASSERT_EQUAL_INT_MESSAGE(before, ble.setVolumeCalls, "An alert packet has no volume: do not restore yet");
    volume(3, 4, 15200);
    runtime.step(15200, 50, true, false);
    TEST_ASSERT_EQUAL_INT_MESSAGE(before, ble.setVolumeCalls, "Preserve the driver's fresh pair after reconnect");
}

void test_reconnect_exit_with_changed_pair_keeps_manual_volume() {
    SpeedFadeRuntime runtime;
    activeReductionThenReconnect(runtime);
    volume(3, 4, 15100);
    const int before = ble.setVolumeCalls;
    runtime.step(15100, 50, false, false);
    TEST_ASSERT_EQUAL_INT_MESSAGE(before, ble.setVolumeCalls, "Do not overwrite the first fresh manual pair");
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}

void test_reconnect_exit_with_reduced_pair_recovers_original() {
    SpeedFadeRuntime runtime;
    activeReductionThenReconnect(runtime);
    temporary(0, 2, 15100);
    const int before = ble.setVolumeCalls;
    runtime.step(15100, 50, false, false);
    TEST_ASSERT_EQUAL_INT(before + 1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    volume(6, 2, 15200);
    runtime.step(15200, 50, false, false);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}

void test_reconnect_continued_low_speed_then_restores_new_manual_baseline() {
    SpeedFadeRuntime runtime;
    activeReductionThenReconnect(runtime);
    const int before = ble.setVolumeCalls;
    volume(3, 4, 15100);
    runtime.step(15100, 0, false);
    runtime.step(15500, 50, false);
    TEST_ASSERT_EQUAL_INT_MESSAGE(before, ble.setVolumeCalls, "Reconnect is not a new speed transition");
    runtime.step(17500, 0, false);
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(4, ble.lastMuteVolume);
    runtime.step(19500, 50, false);
    TEST_ASSERT_EQUAL_UINT8(3, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(4, ble.lastMuteVolume);
}

void test_changed_detector_never_inherits_active_reduction() {
    SpeedFadeRuntime runtime;
    activeReductionThenReconnect(runtime, "AA:BB:CC:DD:EE:02");
    temporary(0, 2, 15100);
    const int before = ble.setVolumeCalls;
    runtime.step(15100, 50, false, false);
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}

void test_reconnect_continued_reduction_remembers_original_pair() {
    SpeedFadeRuntime runtime;
    activeReductionThenReconnect(runtime);
    temporary(0, 2, 15100);
    runtime.step(15100, 0, false);
    runtime.step(15500, 50, false);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
}

void test_reconnect_proxy_before_pair_cancels_carried_reduction() {
    SpeedFadeRuntime runtime;
    activeReductionThenReconnect(runtime);
    const int before = ble.setVolumeCalls;
    ble.setProxyConnected(true);
    quiet.syncProxyVolumeOwnership(&fade);
    ble.setProxyConnected(false);
    temporary(0, 2, 15100);
    runtime.step(15100, 50, false);
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}

void test_speed_and_fade_reconnect_clear_recovers_the_underlying_pair() {
    SpeedFadeRuntime runtime;
    runtime.dropDuringFade();
    closeSession(2, 15200);
    openSession(3, 18000);
    temporary(0, 2, 18100);
    runtime.step(18100, 50, false, false);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
}

void test_speed_and_fade_reconnect_clear_yields_to_new_driver_pair() {
    SpeedFadeRuntime runtime;
    runtime.dropDuringFade();
    closeSession(2, 15200);
    openSession(3, 18000);
    volume(3, 4, 18100);
    const int before = ble.setVolumeCalls;
    runtime.step(18100, 50, false, false);
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
    TEST_ASSERT_FALSE(fade.hasActiveVolumeOverride());
}

void test_same_detector_reconnect_preserves_recovery_control() {
    SpeedFadeRuntime runtime;
    runtime.pendingSpeedRestore();
    closeSession(2, 12500);
    openSession(3, 13000);
    temporary(0, 2, 13100);
    runtime.step(13200, 50, false, false);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    volume(6, 2, 13300);
    runtime.step(13300, 50, false, false);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}
void test_stale_baseline_does_not_acknowledge_pending_restore_control() {
    SpeedFadeRuntime runtime;
    volume(6, 2, 9500);
    runtime.step(10000, 0, false);
    const uint32_t staleIngress = ble.noteV1NotificationIngress();
    runtime.step(12000, 50, false, false);
    feed(PACKET_ID_RESP_ALL_VOLUME, {6, 2, 6, 2}, 12010, staleIngress);
    runtime.step(12010, 50, false, false);
    TEST_ASSERT_FALSE(quiet.canApplyAutoPushVolumeExactly());
    temporary(0, 2, 12100);
    const int before = ble.setVolumeCalls;
    runtime.step(12200, 50, false, false);
    TEST_ASSERT_EQUAL_INT(before + 1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
}
static void reconnectAtLowSpeed(SpeedFadeRuntime& runtime, bool panel) {
    volume(6, 2, 9500);
    runtime.step(10000, 60, false);
    closeSession(2, 11000);
    openSession(3, 15000);
    volume(6, 2, 16900);
    runtime.step(17000, 10, false);
    runtime.step(17075, 10, false);
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolume);

    // A late starting pair can resemble a button press after zero was confirmed.
    if (panel) manualDisplayVolume(6, 2, 17150);
    else temporary(6, 2, 17150);
    runtime.step(17150, 10, false);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
}

void test_reconnect_rechecks_temporary_zero_on_speed_release() {
    for (bool panel : {false, true}) {
        setUp();
        SpeedFadeRuntime runtime;
        reconnectAtLowSpeed(runtime, panel);
        temporary(0, 2, 17225);
        runtime.step(17225, 10, false);
        TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
        const int reads = ble.requestAllVolumeCalls;
        runtime.step(23500, 60, false);
        TEST_ASSERT_EQUAL_INT(reads + 1, ble.requestAllVolumeCalls);
        TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
        TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
        TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    }
}

void test_reconnect_recheck_preserves_driver_zero_and_changed_pair() {
    for (uint8_t choice : {0, 3}) {
        setUp();
        SpeedFadeRuntime runtime;
        reconnectAtLowSpeed(runtime, true);
        manualDisplayVolume(choice, 2, 17225);
        runtime.step(17225, 10, false);
        runtime.step(23500, 60, false);
        runtime.step(24000, 60, false);
        TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
        TEST_ASSERT_EQUAL_UINT8(choice, parser.getDisplayState().mainVolume);
    }
}

void test_reconnect_recheck_yields_to_fresh_choice_during_read() {
    SpeedFadeRuntime runtime;
    reconnectAtLowSpeed(runtime, false);
    temporary(0, 2, 17225);
    runtime.step(17225, 10, false);
    ble.requestAllVolumeSendHook = [] { volume(4, 1, mockMillis); };
    const int reads = ble.requestAllVolumeCalls;
    runtime.step(23500, 60, false);
    TEST_ASSERT_EQUAL_INT(reads + 1, ble.requestAllVolumeCalls);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(4, parser.getDisplayState().mainVolume);
}

void test_reconnect_recheck_accepts_a_reply_between_timeout_and_retry() {
    SpeedFadeRuntime runtime;
    reconnectAtLowSpeed(runtime, false);
    temporary(0, 2, 17225);
    runtime.step(17225, 10, false);
    ble.requestAllVolumeSendHook = nullptr;
    runtime.step(23500, 60, true);
    runtime.step(24000, 60, true);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);

    // The detector answers just after the timeout, before the next frame.
    temporary(0, 2, 24001);
    runtime.step(24025, 60, true);
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    runtime.step(24100, 60, true);
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
}

void test_new_alert_during_speed_restore_gets_full_delay_after_confirmation() {
    SpeedFadeRuntime runtime;
    reconnectAtLowSpeed(runtime, true);
    temporary(0, 2, 17225);
    runtime.step(17225, 10, false);
    ble.requestAllVolumeSendHook = nullptr;
    runtime.step(23500, 60, false);
    TEST_ASSERT_EQUAL_INT(1, ble.requestAllVolumeCalls);

    // Ka starts while the detector is still at zero. The configured
    // two seconds elapse before the saved pair arrives.
    for (uint32_t t = 23600; t < 26000; t += 100) runtime.step(t, 60, true);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    temporary(0, 2, 26000);
    runtime.step(26000, 60, true, false);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);

    temporary(6, 2, 26100);
    runtime.step(26100, 60, true);
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
    runtime.step(28099, 60, true);
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
    runtime.step(28100, 60, true);
    TEST_ASSERT_EQUAL_INT(3, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
}

void test_reconnect_recheck_requires_a_fresh_reply_from_the_same_session() {
    SpeedFadeRuntime runtime;
    reconnectAtLowSpeed(runtime, false);
    temporary(0, 2, 17225);
    runtime.step(17225, 10, false);
    ble.requestAllVolumeSendHook = nullptr;
    runtime.step(23500, 60, false);
    runtime.step(23700, 60, false);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    closeSession(4, 23800);
    openSession(5, 25000);
    temporary(0, 2, 25100);
    runtime.step(25200, 60, false);
    runtime.step(25300, 60, false);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
}

void test_manual_panel_volume_wins_until_next_speed_cycle() {
    SpeedFadeRuntime runtime;
    volume(4, 0, 9500);
    runtime.step(10000, 10, true);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
    runtime.step(10100, 10, true);

    // The knob stores both levels. Only the display packet reaches the V2 here.
    savedMain = 6;
    savedMuted = 0;
    feed(PACKET_ID_DISPLAY_DATA, {0x5b, 0x5b, 0x3f, 0xa6, 0x24, 0x8c, 0xc8, 0x60}, 14678);
    TEST_ASSERT_TRUE(runtime.orchestration.processParsedFrame({14678, true, false}));
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, ble.setVolumeCalls, "Do not reissue zero after the driver selects six");
    TEST_ASSERT_FALSE(quiet.getPresentationState().speedVolZeroActive);
    runtime.step(19000, 10, true);
    runtime.step(20000, 60, false);
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, ble.setVolumeCalls, "Do not restore the old four");
    TEST_ASSERT_EQUAL_UINT8(6, parser.getDisplayState().mainVolume);

    runtime.step(23000, 10, false);
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolume);
    runtime.step(26000, 60, false);
    TEST_ASSERT_EQUAL_INT(3, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(0, ble.lastMuteVolume);

    // Once zero was confirmed, turning back to the starting pair also wins.
    runtime.step(29000, 10, false);
    runtime.step(29100, 10, false);
    manualDisplayVolume(6, 0, 30000);
    runtime.step(30000, 10, false);
    runtime.step(32000, 60, false);
    TEST_ASSERT_EQUAL_INT(4, ble.setVolumeCalls);
}

void test_manual_pair_on_release_frame_retires_speed_and_fade_together() {
    SpeedFadeRuntime runtime;
    runtime.dropDuringFade();
    const int before = ble.setVolumeCalls;
    feed(PACKET_ID_RESP_CURRENT_VOLUME, {7, 3}, 18000);
    runtime.step(18000, 50, false);
    runtime.step(19000, 50, false);
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}

void test_pre_restore_manual_packet_parsed_late_does_not_retire_speed_recovery() {
    SpeedFadeRuntime runtime;
    volume(6, 2, 9500);
    runtime.step(10000, 0, false);
    const uint32_t staleIngress = ble.noteV1NotificationIngress();
    runtime.step(12000, 50, false, false);
    feed(PACKET_ID_RESP_CURRENT_VOLUME, {3, 4}, 12100, staleIngress);
    const int before = ble.setVolumeCalls;
    TEST_ASSERT_TRUE(quiet.processSpeedVolume(12200, runtime.speed, &fade));
    TEST_ASSERT_EQUAL_INT(before + 1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
}

void test_new_quiet_writer_retires_speed_restore_before_detector_echo() {
    SpeedFadeRuntime runtime;
    runtime.pendingSpeedRestore();
    TEST_ASSERT_EQUAL_INT(SendResult::SENT, quiet.sendVolumeResult(QuietOwner::WifiCommand, 8, 3));
    const int before = ble.setVolumeCalls;
    TEST_ASSERT_FALSE(quiet.processSpeedVolume(12200, runtime.speed, &fade));
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}

void test_failed_new_writer_does_not_cancel_speed_recovery() {
    SpeedFadeRuntime runtime;
    runtime.pendingSpeedRestore();
    ble.nextVolumeSendResult = SendResult::FAILED;
    TEST_ASSERT_EQUAL_INT(SendResult::FAILED, quiet.sendVolumeResult(QuietOwner::WifiCommand, 8, 3));
    const int before = ble.setVolumeCalls;
    TEST_ASSERT_TRUE(quiet.processSpeedVolume(12200, runtime.speed, &fade));
    TEST_ASSERT_EQUAL_INT(before + 1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
}

void test_new_app_baseline_ignores_preceding_manual_observation_then_honors_later_choice() {
    SpeedFadeRuntime runtime;
    runtime.pendingSpeedRestore();
    volume(3, 4, 12100);
    TEST_ASSERT_EQUAL_INT(SendResult::SENT, quiet.sendAutoPushVolumeResult(8, 3, 0));
    const int before = ble.setVolumeCalls;
    TEST_ASSERT_TRUE(quiet.processSpeedVolume(12200, runtime.speed, &fade));
    TEST_ASSERT_EQUAL_INT(before + 1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(8, ble.lastVolume);
    volume(0, 4, 12300);
    const int after = ble.setVolumeCalls;
    TEST_ASSERT_FALSE(quiet.processSpeedVolume(12400, runtime.speed, &fade));
    TEST_ASSERT_EQUAL_INT(after, ble.setVolumeCalls);
}

void test_manual_speed_restore_retirement_discards_old_fade_hint_for_next_alert() {
    SpeedFadeRuntime runtime;
    runtime.pendingSpeedRestore();
    volume(3, 4, 12100);
    runtime.step(12200, 50, true, false);
    runtime.step(14300, 50, true);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(4, ble.lastMuteVolume);
    runtime.step(14400, 50, false, false);
    TEST_ASSERT_EQUAL_UINT8(3, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(4, ble.lastMuteVolume);
}

void test_speed_restore_accepts_fresh_canonical_pair_arriving_inside_send() {
    SpeedFadeRuntime runtime;
    volume(6, 2, 9500);
    runtime.step(10000, 0, false);
    ble.setVolumeSendHook = [] { volume(6, 2, 12000); };
    runtime.step(12000, 50, false, false);
    ble.setVolumeSendHook = nullptr;
    TEST_ASSERT_TRUE(quiet.canApplyAutoPushVolumeExactly());
}

void checkSpeedReleasePriority(bool changed, bool echo, bool applyZero = false) {
    SpeedFadeRuntime runtime;
    runtime.dropDuringFade(); // Main 6/2, faded 1/2, low speed 0/2.
    if (applyZero) {
        TEST_ASSERT_EQUAL_INT(SendResult::SENT, quiet.sendAutoPushVolumeResult(0, 3, 0));
        temporary(0, 3, 15050);
    }
    const int before = ble.setVolumeCalls;
    auto frame = [&](uint32_t t, float speed, bool second) {
        if (second) {
            feed(PACKET_ID_ALERT_DATA, {0x11, 0x8A, 0xAC, 0xAC, 0x00, 0x22, 0x80}, t);
        } else {
            alert(t);
        }
        AlertData priority;
        TEST_ASSERT_TRUE(parser.getRenderablePriorityAlert(priority));
        TEST_ASSERT_EQUAL_UINT16(second ? 35500 : 34700, priority.frequency);
        runtime.speed.update(speed, true, t);
        const int writes = ble.setVolumeCalls;
        TEST_ASSERT_TRUE(runtime.orchestration.processParsedFrame({t, true, false}));
        if (echo && ble.setVolumeCalls != writes)
            temporary(ble.lastVolume, ble.lastMuteVolume, t);
    };
    for (unsigned t = 15100; t < 17000; t += 100) frame(t, 10, changed);
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    const int expected = applyZero ? 0 : (changed ? 6 : 1);
    for (unsigned t = 17000; t <= 19000; t += 100) {
        frame(t, 35, changed);
        TEST_ASSERT_GREATER_THAN_INT(before, ble.setVolumeCalls);
        TEST_ASSERT_EQUAL_UINT8(expected, ble.lastVolume);
        TEST_ASSERT_EQUAL_UINT8(applyZero ? 3 : 2, ble.lastMuteVolume);
    }
    if (echo && changed && !applyZero) {
        TEST_ASSERT_EQUAL_INT(before + 1, ble.setVolumeCalls);
        frame(19100, 35, true); // Two seconds since the confirmed restore.
        TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
        frame(19200, 35, false); // Original priority already heard in this encounter.
        TEST_ASSERT_EQUAL_INT(before + 2, ble.setVolumeCalls);
        runtime.step(19300, 35, false);
        TEST_ASSERT_EQUAL_UINT8(6, ble.lastVolume);
        TEST_ASSERT_EQUAL_UINT8(2, ble.lastMuteVolume);
    }
}

void test_speed_release_new_priority_restores_first_then_rearms() { checkSpeedReleasePriority(true, true); }
void test_speed_release_retries_driver_pair_for_new_priority() { checkSpeedReleasePriority(true, false); }
void test_speed_release_retries_fade_for_unchanged_priority() { checkSpeedReleasePriority(false, false); }
void test_speed_release_preserves_new_zero_over_new_priority() { checkSpeedReleasePriority(true, true, true); }

static void loseSpeed(SpeedFadeRuntime& runtime, uint32_t now, bool active = false) {
    runtime.speed.update(0, false, now);
    if (active) alert(now);
    else clearAlert(now);
    TEST_ASSERT_FALSE(runtime.speed.getState().muteActive);
    TEST_ASSERT_TRUE(runtime.orchestration.processParsedFrame({now, true, false}));
}

enum class KnobTiming { None, BeforeLoss, DuringRestore, AfterRestore };

static void checkSpeedOutage(KnobTiming turn) {
    SpeedFadeRuntime runtime;
    runtime.speed.begin(true, 30, 3, 0);
    volume(4, 0, 9500);
    runtime.step(10000, 10, false);
    runtime.step(10100, 10, false);
    TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
    if (turn == KnobTiming::BeforeLoss) {
        manualDisplayVolume(6, 0, 11900);
        runtime.step(11900, 10, false);
    }
    loseSpeed(runtime, 15000);
    if (turn != KnobTiming::BeforeLoss) {
        TEST_ASSERT_EQUAL_UINT8(4, ble.lastVolume);
        manualDisplayVolume(turn == KnobTiming::DuringRestore ? 7 : 4, 0, 15060);
        loseSpeed(runtime, 15060);
        if (turn == KnobTiming::AfterRestore) manualDisplayVolume(8, 0, 17000);
    }
    loseSpeed(runtime, 17000);
    const int before = ble.setVolumeCalls;
    TEST_ASSERT_EQUAL_INT(turn == KnobTiming::BeforeLoss ? 1 : 2, before);
    const bool manual = turn != KnobTiming::None;
    const uint8_t chosen = parser.getDisplayState().mainVolume;
    runtime.step(18000, 32.9f, false);
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    runtime.step(20000, 10, false);
    TEST_ASSERT_TRUE(runtime.speed.getState().muteActive);
    TEST_ASSERT_EQUAL_INT(before + (manual ? 0 : 1), ble.setVolumeCalls);
    TEST_ASSERT_EQUAL(manual, quiet.hasDriverVolume());
    TEST_ASSERT_EQUAL_UINT8(manual ? chosen : 0, parser.getDisplayState().mainVolume);
    runtime.step(22500, 33, false);
    TEST_ASSERT_EQUAL_INT(before + (manual ? 0 : 2), ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(chosen, parser.getDisplayState().mainVolume);

    // A real release allows the next low to capture the driver's new level.
    runtime.step(25000, 10, false);
    TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
    runtime.step(28000, 33, false);
    TEST_ASSERT_EQUAL_UINT8(chosen, parser.getDisplayState().mainVolume);
}

void test_automatic_speed_volume_rearms_after_loss() { checkSpeedOutage(KnobTiming::None); }
void test_knob_before_loss_survives_low_return() { checkSpeedOutage(KnobTiming::BeforeLoss); }
void test_knob_during_loss_restore_survives_low_return() { checkSpeedOutage(KnobTiming::DuringRestore); }
void test_knob_after_loss_restore_survives_low_return() { checkSpeedOutage(KnobTiming::AfterRestore); }

void test_release_without_detector_frame_ends_driver_choice() {
    for (bool disable : {false, true}) {
        setUp();
        SpeedFadeRuntime runtime;
        volume(4, 0, 9500);
        runtime.step(10000, 10, false);
        runtime.step(10100, 10, false);
        manualDisplayVolume(6, 0, 11900);
        runtime.step(11900, 10, false);
        loseSpeed(runtime, 15000);
        runtime.step(17000, 10, false);
        TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
        runtime.speed.update(0, false, 20000);
        runtime.speed.syncSettings(!disable, 25, 3);
        runtime.speed.update(28, !disable, 20100);
        runtime.speed.syncSettings(true, 25, 3);
        runtime.step(22000, 10, false);
        TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
        TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolume);
    }
}

void test_driver_override_does_not_block_next_alert_fade_on_speed_return() {
    SpeedFadeRuntime runtime;
    volume(4, 0, 9500);
    runtime.step(10000, 10, true);
    runtime.step(10100, 10, true);
    manualDisplayVolume(6, 0, 11000);
    runtime.step(11000, 10, true);
    loseSpeed(runtime, 12000, true);
    loseSpeed(runtime, 14500, true);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls); // Same threat.
    loseSpeed(runtime, 15000);
    loseSpeed(runtime, 15500, true);
    loseSpeed(runtime, 17700, true);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    temporary(1, 0, 17760);
    runtime.step(18000, 10, false);
    TEST_ASSERT_EQUAL_UINT8(6, parser.getDisplayState().mainVolume);
    runtime.step(19000, 10, false);
    TEST_ASSERT_EQUAL_INT(3, ble.setVolumeCalls);
}

void test_only_a_new_volume_write_can_displace_observation_after_speed_loss() {
    for (bool sent : {false, true}) {
        setUp();
        SpeedFadeRuntime runtime;
        volume(4, 0, 9500);
        runtime.step(10000, 10, false);
        runtime.step(10100, 10, false);
        loseSpeed(runtime, 15000);
        manualDisplayVolume(4, 0, 15060);
        loseSpeed(runtime, 15060);
        const uint32_t revision = ble.volumeWriteRevision();
        if (!sent) ble.nextVolumeSendResult = SendResult::FAILED;
        TEST_ASSERT_EQUAL_INT(sent ? SendResult::SENT : SendResult::FAILED, quiet.sendVolumeResult(QuietOwner::WifiCommand, 7, 3));
        TEST_ASSERT_EQUAL(sent, revision != ble.volumeWriteRevision());
        const int before = ble.setVolumeCalls;
        manualDisplayVolume(7, 3, 17000);
        loseSpeed(runtime, 17000);
        runtime.step(20000, 10, false);
        TEST_ASSERT_EQUAL_INT(before + (sent ? 1 : 0), ble.setVolumeCalls);
        TEST_ASSERT_EQUAL(!sent, quiet.hasDriverVolume());
        runtime.step(22000, 50, false);
        TEST_ASSERT_EQUAL_UINT8(7, parser.getDisplayState().mainVolume);
        TEST_ASSERT_EQUAL_UINT8(3, parser.getDisplayState().muteVolume);
    }
}

void test_deferred_fade_does_not_hide_a_later_knob_turn_during_loss() {
    SpeedFadeRuntime runtime;
    volume(4, 0, 9500);
    runtime.step(10000, 10, false);
    runtime.step(10100, 10, false);
    loseSpeed(runtime, 15000);
    manualDisplayVolume(4, 0, 15060);
    loseSpeed(runtime, 15060);
    loseSpeed(runtime, 16000, true);
    ble.nextVolumeSendResult = SendResult::NOT_YET;
    loseSpeed(runtime, 18100, true);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    manualDisplayVolume(8, 0, 18150);
    loseSpeed(runtime, 18150);
    const int before = ble.setVolumeCalls;
    runtime.step(20000, 10, false);
    TEST_ASSERT_EQUAL_INT(before, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(8, parser.getDisplayState().mainVolume);
}

void test_unsupported_and_unknown_firmware_disable_both_volume_owners() {
    for (uint32_t version : {0u, 41036u, 41037u}) {
        setUp();
        ble.firmwareVersion = version;
        SpeedFadeRuntime runtime;
        volume(6, 2, 9500);
        runtime.step(10000, 50, true);
        runtime.step(12500, 50, true);
        TEST_ASSERT_EQUAL_INT(version == 41037, ble.setVolumeCalls);
        runtime.step(15000, 0, true);
        TEST_ASSERT_EQUAL_INT(version == 41037 ? 2 : 0, ble.setVolumeCalls);
        runtime.step(18000, 50, false);
        TEST_ASSERT_EQUAL_INT(version == 41037, ble.requestAllVolumeCalls);
        TEST_ASSERT_EQUAL_INT(version == 41037 ? 3 : 0, ble.setVolumeCalls);
    }
}

void test_lowest_active_limit_never_lifts_above_saved_choice() {
    for (uint8_t saved : {2, 7}) {
        setUp();
        SpeedFadeRuntime runtime;
        runtime.speed.begin(true, 25, 3, 4);
        savedMain = saved;
        savedMuted = 3;
        temporary(6, 2, 9500);
        runtime.step(10000, 0, true);
        TEST_ASSERT_EQUAL_UINT8(4, ble.lastVolume);
        runtime.step(12500, 0, true);
        TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
        runtime.step(12600, 0, false);
        TEST_ASSERT_EQUAL_UINT8(saved < 4 ? saved : 4, ble.lastVolume);
        TEST_ASSERT_EQUAL_INT(1, ble.requestAllVolumeCalls);
        TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolumeAux);
        runtime.step(16000, 50, false);
        TEST_ASSERT_EQUAL_INT(2, ble.requestAllVolumeCalls);
        TEST_ASSERT_EQUAL_UINT8(saved, ble.lastVolume);
        TEST_ASSERT_EQUAL_UINT8(3, ble.lastMuteVolume);
        TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolumeAux);
    }
}

void test_turn_during_fade_delay_wins_for_that_alert() {
    SpeedFadeRuntime runtime;
    volume(6, 2, 9500);
    runtime.step(10000, 50, true);
    manualDisplayVolume(4, 2, 11800);
    runtime.step(11900, 50, true);
    runtime.step(12500, 50, true);
    runtime.step(14500, 50, true);
    runtime.step(15000, 50, false);
    TEST_ASSERT_EQUAL_INT(0, ble.setVolumeCalls);
    runtime.step(15500, 50, true);
    runtime.step(17500, 50, true);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    runtime.step(18000, 50, false);
    TEST_ASSERT_EQUAL_UINT8(4, ble.lastVolume);
}

void test_driver_choice_during_restore_read_holds_for_the_current_alert() {
    SpeedFadeRuntime runtime;
    volume(6, 2, 9500);
    runtime.step(10000, 10, false);
    runtime.step(10100, 10, false);
    ble.requestAllVolumeSendHook = nullptr;
    runtime.step(12000, 50, false);
    runtime.step(12100, 50, true);
    TEST_ASSERT_EQUAL_INT(1, ble.requestAllVolumeCalls);

    // The reply identifies a driver change while Ka is active.
    volume(4, 1, 12200);
    runtime.step(12200, 50, true);
    TEST_ASSERT_TRUE(quiet.hasDriverVolume());
    for (uint32_t t = 12300; t <= 15000; t += 100) runtime.step(t, 50, true);
    TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(4, parser.getDisplayState().mainVolume);

    runtime.step(15100, 50, false);
    runtime.step(15200, 50, true);
    runtime.step(17200, 50, true);
    TEST_ASSERT_EQUAL_INT(2, ble.setVolumeCalls);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastVolume);
    TEST_ASSERT_EQUAL_UINT8(1, ble.lastMuteVolume);
}

void test_fresh_restore_read_yields_to_knob_or_phone() {
    for (int choice : {0, 1, 2, 3}) {
        setUp();
        SpeedFadeRuntime runtime;
        volume(6, 2, 9500);
        runtime.step(10000, 0, false);
        runtime.step(10100, 0, false);
        ble.requestAllVolumeSendHook = nullptr;
        runtime.step(12000, 50, false);
        runtime.step(12090, 50, false);
        TEST_ASSERT_EQUAL_INT(1, ble.setVolumeCalls);
        TEST_ASSERT_EQUAL_INT(1, ble.requestAllVolumeCalls);
        if (choice == 1) volume(5, 4, 12100);
        else feed(PACKET_ID_RESP_ALL_VOLUME, {0, 2, 7, 3}, 12100);
        if (choice == 2) manualDisplayVolume(8, 1, 12105);
        if (choice == 3) ble.setProxyConnected(true);
        runtime.step(12110, 50, false);
        TEST_ASSERT_EQUAL_INT(choice ? 1 : 2, ble.setVolumeCalls);
        if (!choice) {
            TEST_ASSERT_EQUAL_UINT8(7, ble.lastVolume);
            TEST_ASSERT_EQUAL_UINT8(3, ble.lastMuteVolume);
            TEST_ASSERT_EQUAL_UINT8(0, ble.lastVolumeAux);
        } else if (choice != 3) TEST_ASSERT_TRUE(quiet.hasDriverVolume());
    }
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_unsupported_and_unknown_firmware_disable_both_volume_owners);
    RUN_TEST(test_lowest_active_limit_never_lifts_above_saved_choice);
    RUN_TEST(test_driver_choice_during_restore_read_holds_for_the_current_alert);
    RUN_TEST(test_fresh_restore_read_yields_to_knob_or_phone);
    RUN_TEST(test_turn_during_fade_delay_wins_for_that_alert);
    RUN_TEST(test_retained_radar_cannot_start_a_fade);
    RUN_TEST(test_first_soft_mute_packet_blocks_fade_before_indicator_confirms);
    RUN_TEST(test_gap_releases_fade_before_delayed_detector_feedback);
    RUN_TEST(test_idle_loop_cannot_start_a_fade_and_releases_an_expired_delay);
    RUN_TEST(test_silence_after_fade_restores_once_without_waiting_for_another_packet);
    RUN_TEST(test_deferred_fade_restore_can_finish_after_the_last_clear_packet);
    RUN_TEST(test_display_laser_can_fade_without_a_radar_table);
    RUN_TEST(test_only_a_new_volume_write_can_displace_observation_after_speed_loss);
    RUN_TEST(test_deferred_fade_does_not_hide_a_later_knob_turn_during_loss);
    RUN_TEST(test_automatic_speed_volume_rearms_after_loss);
    RUN_TEST(test_knob_before_loss_survives_low_return);
    RUN_TEST(test_knob_during_loss_restore_survives_low_return);
    RUN_TEST(test_knob_after_loss_restore_survives_low_return);
    RUN_TEST(test_release_without_detector_frame_ends_driver_choice);
    RUN_TEST(test_driver_override_does_not_block_next_alert_fade_on_speed_return);
    RUN_TEST(test_speed_release_new_priority_restores_first_then_rearms);
    RUN_TEST(test_speed_release_retries_driver_pair_for_new_priority);
    RUN_TEST(test_speed_release_retries_fade_for_unchanged_priority);
    RUN_TEST(test_speed_release_preserves_new_zero_over_new_priority);
    RUN_TEST(test_pre_restore_manual_packet_parsed_late_does_not_retire_speed_recovery);
    RUN_TEST(test_new_quiet_writer_retires_speed_restore_before_detector_echo);
    RUN_TEST(test_failed_new_writer_does_not_cancel_speed_recovery);
    RUN_TEST(test_new_app_baseline_ignores_preceding_manual_observation_then_honors_later_choice);
    RUN_TEST(test_manual_speed_restore_retirement_discards_old_fade_hint_for_next_alert);
    RUN_TEST(test_speed_restore_accepts_fresh_canonical_pair_arriving_inside_send);
    RUN_TEST(test_same_detector_reconnect_keeps_normal_speed_restore_retry_interval);
    RUN_TEST(test_speed_restore_respects_new_manual_zero);
    RUN_TEST(test_speed_restore_respects_new_manual_current_volume);
    RUN_TEST(test_speed_restore_respects_new_manual_all_volume);
    RUN_TEST(test_pending_restore_retries_original_reduced_pair_control);
    RUN_TEST(test_matching_restore_releases_control);
    RUN_TEST(test_deferred_speed_restore_respects_new_manual_pair);
    RUN_TEST(test_rejected_speed_restore_respects_new_manual_pair);
    RUN_TEST(test_fade_handoff_speed_restore_respects_new_manual_pair);
    RUN_TEST(test_low_speed_reentry_does_not_carry_superseded_pending_restore);
    RUN_TEST(test_new_autopush_pair_replaces_pending_restore_control);
    RUN_TEST(test_confirmed_speed_restore_leaves_later_manual_pair_control);
    RUN_TEST(test_phone_takeover_retires_pending_speed_restore_control);
    RUN_TEST(test_different_detector_retires_pending_speed_restore_control);
    RUN_TEST(test_reconnect_alert_before_pair_waits_for_the_detector);
    RUN_TEST(test_reconnect_exit_with_changed_pair_keeps_manual_volume);
    RUN_TEST(test_reconnect_exit_with_reduced_pair_recovers_original);
    RUN_TEST(test_reconnect_continued_low_speed_then_restores_new_manual_baseline);
    RUN_TEST(test_changed_detector_never_inherits_active_reduction);
    RUN_TEST(test_reconnect_continued_reduction_remembers_original_pair);
    RUN_TEST(test_reconnect_proxy_before_pair_cancels_carried_reduction);
    RUN_TEST(test_speed_and_fade_reconnect_clear_recovers_the_underlying_pair);
    RUN_TEST(test_speed_and_fade_reconnect_clear_yields_to_new_driver_pair);
    RUN_TEST(test_same_detector_reconnect_preserves_recovery_control);
    RUN_TEST(test_stale_baseline_does_not_acknowledge_pending_restore_control);
    RUN_TEST(test_reconnect_rechecks_temporary_zero_on_speed_release);
    RUN_TEST(test_reconnect_recheck_preserves_driver_zero_and_changed_pair);
    RUN_TEST(test_reconnect_recheck_yields_to_fresh_choice_during_read);
    RUN_TEST(test_reconnect_recheck_accepts_a_reply_between_timeout_and_retry);
    RUN_TEST(test_new_alert_during_speed_restore_gets_full_delay_after_confirmation);
    RUN_TEST(test_reconnect_recheck_requires_a_fresh_reply_from_the_same_session);
    RUN_TEST(test_manual_panel_volume_wins_until_next_speed_cycle);
    RUN_TEST(test_manual_pair_on_release_frame_retires_speed_and_fade_together);
    RUN_TEST(test_manual_pair_retires_fade_across_the_complete_restore_lifecycle);
    RUN_TEST(test_manual_pair_becomes_the_next_threats_baseline_without_old_restore);
    RUN_TEST(test_new_writer_retires_fade_authority_before_its_volume_echo);
    RUN_TEST(test_speed_handoff_cannot_revive_a_fade_baseline_superseded_in_the_same_frame);
    RUN_TEST(test_all_fifteen_table_priorities_remain_faded);
    RUN_TEST(test_long_continuous_encounter_remembers_each_current_priority);
    RUN_TEST(test_rejected_fade_retries_only_after_holdoff_then_stops_on_confirmation);
    RUN_TEST(test_unconfirmed_fade_without_explicit_rejection_is_not_periodically_replayed);
    RUN_TEST(test_rejected_fade_yields_to_manual_pair_new_writer_and_session);
    RUN_TEST(test_rejected_fade_yields_to_phone_and_disabled_setting);
    RUN_TEST(test_rejected_fade_releases_new_threat_before_any_reduction);
    RUN_TEST(test_delayed_reduction_feedback_cannot_confirm_an_unsent_restore);
    RUN_TEST(test_restore_acknowledgement_survives_retry_and_ingress_rollover);
    RUN_TEST(test_restore_accepts_volume_feedback_received_inside_the_send);
    RUN_TEST(test_speed_restore_survives_long_holdoff_and_requires_complete_pair);
    RUN_TEST(test_late_restore_on_low_reentry_preserves_the_pair_through_fade_clear);
    RUN_TEST(test_low_reentry_accepts_a_knob_change_and_recovers_a_lost_restore);
    RUN_TEST(test_manual_pair_before_late_feedback_retires_both_speed_writes);
    RUN_TEST(test_speed_reentry_preserves_unconfirmed_restore_pair);
    RUN_TEST(test_live_new_threat_restore_retries_until_complete_pair_after_long_holdoff);
    RUN_TEST(test_invalid_speed_restore_survives_same_detector_reconnect_without_default_confirmation);
    RUN_TEST(test_new_profile_supersedes_long_pending_speed_restore_including_zero);
    RUN_TEST(test_reappearing_same_frequency_rearms_while_clear_restore_is_pending);
    RUN_TEST(test_new_priority_gets_full_delay_after_waiting_for_saved_volume);
    RUN_TEST(test_restoring_late_in_delay_does_not_immediately_refade_a_new_threat);
    RUN_TEST(test_delayed_live_restore_sounds_before_refade_and_then_honors_new_profile);
    RUN_TEST(test_pending_new_threat_restore_yields_to_proxy_and_changed_detector);
    RUN_TEST(test_coalesced_clear_and_same_frequency_rearms_fade);
    RUN_TEST(test_coalesced_clear_during_speed_restores_baseline_and_rearms_fade);
    RUN_TEST(test_coalesced_clear_before_fade_restarts_the_delay);
    RUN_TEST(test_coalesced_clear_preserves_known_zero_baseline);
    RUN_TEST(test_coalesced_clear_cancels_deferred_fade_and_confirms_restore_pair);
    RUN_TEST(test_repeated_coalesced_clear_retains_unconfirmed_restore_pair);
    RUN_TEST(test_coalesced_clear_during_delayed_speed_restore_replaces_faded_target);
    RUN_TEST(test_coalesced_speed_clear_preserves_new_autopush_baseline);
    RUN_TEST(test_coalesced_speed_clear_preserves_new_autopush_zero_baseline);
    RUN_TEST(test_alert_before_first_volume_preserves_real_baseline_pair);
    RUN_TEST(test_volume_before_first_alert_preserves_existing_fade_and_restore);
    RUN_TEST(test_new_lamp_band_releases_fade_before_its_radar_table_arrives);
    RUN_TEST(test_known_zero_volume_is_preserved);
    RUN_TEST(test_alert_without_volume_data_never_requests_a_volume_change);
    RUN_TEST(test_reconnect_alert_before_volume_uses_new_session_baseline);
    RUN_TEST(test_reconnect_volume_before_alert_preserves_normal_restoration);
    RUN_TEST(test_same_detector_reconnect_preserves_active_fade_restore);
    RUN_TEST(test_same_detector_reconnect_alert_before_volume_preserves_active_fade_restore);
    RUN_TEST(test_reconnect_requires_fresh_volume_and_preserves_known_zero);
    RUN_TEST(test_generation_watchdog_invalidates_volume_before_new_alert);
    RUN_TEST(test_session_open_invalidates_volume_without_close_callback);
    RUN_TEST(test_speed_owned_clear_rearms_same_frequency_and_restores_baseline_pair);
    RUN_TEST(test_new_lamp_band_under_speed_mute_restores_driver_volume_when_speed_rises);
    RUN_TEST(test_speed_release_keeps_fade_for_the_same_uninterrupted_alert);
    RUN_TEST(test_clear_on_speed_drop_frame_is_not_lost);
    RUN_TEST(test_clear_during_delayed_speed_restore_replaces_the_old_faded_target);
    RUN_TEST(test_speed_owned_clear_discards_a_deferred_fade_command);
    RUN_TEST(test_speed_owned_clear_preserves_new_autopush_baseline);
    RUN_TEST(test_speed_owned_clear_preserves_new_autopush_zero_baseline);
    RUN_TEST(test_speed_owned_clear_preserves_autopush_applied_before_speed_drop);
    RUN_TEST(test_speed_entry_carries_pending_autopush_pair_before_detector_echo);
    RUN_TEST(test_speed_entry_carries_pending_autopush_zero_before_detector_echo);
    RUN_TEST(test_confirmed_autopush_does_not_replace_a_later_observed_manual_pair);
    RUN_TEST(test_fade_restore_ownership_releases_only_after_detector_convergence);
    RUN_TEST(test_failed_fade_down_retains_ownership_until_override_lifecycle_clears);
    RUN_TEST(test_not_yet_fade_down_retains_ownership_until_override_lifecycle_clears);
    RUN_TEST(test_different_detector_does_not_receive_old_fade_restore);
    RUN_TEST(test_unknown_detector_discards_deferred_fade_and_prior_identity);
    RUN_TEST(test_different_detector_discards_speed_restore_baseline);
    RUN_TEST(test_proxy_rejected_speed_drop_cannot_restore_over_phone_choice);
    RUN_TEST(test_proxy_takeover_cancels_pending_restore_without_a_parsed_frame);
    RUN_TEST(test_proxy_takeover_discards_active_fade_without_replaying_after_disconnect);
    RUN_TEST(test_speed_loss_during_packet_gap_restores_without_starting_new_drops);
    RUN_TEST(test_speed_drop_not_yet_retries_and_restores_original_pair);
    return UNITY_END();
}
