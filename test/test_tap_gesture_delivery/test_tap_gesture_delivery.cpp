#include <unity.h>

#include "../mocks/Arduino.h"
#include "../../src/packet_parser.h"
#include "../../src/touch_handler.cpp"
#include "../mocks/ble_client.h"
#include "../mocks/display.h"
#include "../mocks/settings.h"
#include "../mocks/runtime_presentation_source.h"
#include "../../include/display_mode.h"

#ifndef ARDUINO
SerialClass Serial;
unsigned long mockMillis = 0;
unsigned long mockMicros = 0;
#endif

#include "../../src/packet_parser.cpp"
#include "../../src/packet_parser_alerts.cpp"

class AutoPushModule {
  public:
    enum class QueueResult : uint8_t { QUEUED };
    bool isActive() const { return false; }
    QueueResult queueSlotPush(int) { return QueueResult::QUEUED; }
};

class AlertPersistenceModule {
  public:
    void clearPersistence() {}
};

#include "../../src/modules/quiet/quiet_coordinator_module.cpp"
#include "../../src/modules/touch/tap_gesture_module.cpp"
#include "../../src/modules/touch/touch_ui_module.cpp"

void audio_set_volume(uint8_t) {}
void play_test_voice() {}

namespace {
TouchHandler touch;
SettingsManager settings;
RuntimePresentationSource presentation{settings};
V1Display display;
V1BLEClient ble;
PacketParser parser;
AutoPushModule autoPush;
AlertPersistenceModule persistence;
DisplayMode displayMode = DisplayMode::IDLE;
QuietCoordinatorModule quiet;
TapGestureModule tap;
TouchUiModule touchUi;
int maintenanceBootRequests = 0;
bool profileCycleAllowed = true;
int profileCycleCallbackCalls = 0;
int profileCycleCallbackSlot = -1;
bool profileCycleCallbackResult = false;
unsigned profilePresentationCalls = 0;
void presentProfile(int, void*) { ++profilePresentationCalls; }

bool beginProfileCycleCallback(int slot, void*) {
    ++profileCycleCallbackCalls;
    profileCycleCallbackSlot = slot;
    return profileCycleCallbackResult;
}

void parseV1Packet(uint8_t packetId, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> bytes{0xAA, 0xD8, 0xEA, packetId, static_cast<uint8_t>(payload.size() + 1)};
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    uint8_t checksum = 0;
    for (uint8_t byte : bytes) {
        checksum += byte;
    }
    bytes.push_back(checksum);
    bytes.push_back(0xAB);
    TEST_ASSERT_TRUE(parser.parse(bytes.data(), bytes.size(), mockMillis));
}

void setV1Alert(bool active, uint16_t frequency = 34700) {
    if (!active) {
        parseV1Packet(0x43, {0, 0, 0, 0, 0, 0, 0});
        return;
    }
    parseV1Packet(0x43, {0x11, static_cast<uint8_t>(frequency >> 8), static_cast<uint8_t>(frequency),
                         0xB0, 0, 0x22, 0x80});
}

void setV1Display(bool laser, bool muted = false, int softMuted = -1) {
    const uint8_t image = static_cast<uint8_t>(0x20 | (laser ? 0x01 : 0) | (muted ? 0x10 : 0));
    const uint8_t audio = static_cast<uint8_t>(0x04 | ((softMuted < 0 ? muted : softMuted != 0) ? 0x01 : 0));
    parseV1Packet(0x31, {0x06, 0x06, 0x03, image, image, audio, 0, 0x73});
}

void setV1KLamps(bool active, bool softMuted = false) {
    const uint8_t image = active ? 0x24 : 0x20; // Front arrow, with or without K.
    const uint8_t audio = softMuted ? 0x05 : 0x04;
    parseV1Packet(0x31, {0x06, 0x06, 0x03, image, image, audio, 0, 0x73});
}

void requestMaintenanceBoot(void*) { ++maintenanceBootRequests; }

void processInput(unsigned long nowMs, bool bootPressed = false) {
    mockMillis = nowMs;
    // Match normal runtime ownership: BOOT/settings first, then screen taps.
    if (touchUi.process(nowMs, bootPressed)) {
        tap.suspendForPresentationOwner();
    } else {
        tap.process(nowMs, profileCycleAllowed);
    }
}

void pollTouch(unsigned long nowMs, bool active, uint16_t coordinate = 10) {
    std::vector<uint8_t> data(32, 0);
    data[1] = active ? 1 : 0;
    data[2] = data[4] = coordinate >> 8;
    data[3] = data[5] = coordinate;
    Wire.queueRequestFrom(data.size(), data);
    processInput(nowMs);
}
}

void setUp() {
    mockMillis = 0;
    Wire.resetMock();
    touch = TouchHandler{};
    TEST_ASSERT_TRUE(touch.begin());
    settings = SettingsManager{};
    display = V1Display{};
    ble.reset();
    parser = PacketParser{};
    setV1Alert(true);
    quiet = QuietCoordinatorModule{};
    quiet.begin(&ble, &parser);
    tap = TapGestureModule{};
    touchUi = TouchUiModule{};
    maintenanceBootRequests = 0;
    profileCycleAllowed = true;
    profileCycleCallbackCalls = 0;
    profileCycleCallbackSlot = -1;
    profileCycleCallbackResult = false;
    profilePresentationCalls = 0;
    TouchUiModule::Callbacks callbacks{};
    callbacks.requestMaintenanceBoot = requestMaintenanceBoot;
    touchUi.begin(&display, &touch, &settings, callbacks, presentation);
    TapGestureModule::Callbacks tapCallbacks{};
    tapCallbacks.presentProfile = presentProfile;
    tap.begin(&touch, &settings, &ble, &parser, &autoPush, &persistence, &displayMode, &quiet, tapCallbacks);
}

void installProfileCycleCallback(bool result) {
    profileCycleCallbackResult = result;
    TapGestureModule::Callbacks callbacks{};
    callbacks.beginProfileCycle = beginProfileCycleCallback;
    callbacks.presentProfile = presentProfile;
    tap.begin(&touch, &settings, &ble, &parser, &autoPush, &persistence,
              &displayMode, &quiet, callbacks);
}

void test_alert_clear_drops_stale_mute_retry() {
    ble.nextMuteSendResult = SendResult::NOT_YET;
    pollTouch(200, true);
    TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);

    setV1Alert(false);
    pollTouch(225, false);
    TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);

    pollTouch(450, true); // Allow the real reader's tap/release debounce.
    TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
}

void tearDown() {}

void test_active_alert_tap_retries_one_transient_mute_without_resend_after_success() {
    ble.nextMuteSendResult = SendResult::NOT_YET;
    pollTouch(200, true);
    TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
    TEST_ASSERT_TRUE(ble.lastMuteValue);

    processInput(210);
    TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
    pollTouch(225, false);
    TEST_ASSERT_EQUAL_INT(2, ble.setMuteCalls);
    TEST_ASSERT_TRUE(ble.lastMuteValue);

    pollTouch(250, false);
    TEST_ASSERT_EQUAL_INT(2, ble.setMuteCalls);
}

void test_failed_touch_reads_invalidate_level_without_turning_recovery_into_a_tap() {
    for (bool shortRead : {false, true}) {
        setUp();
        setV1Alert(false);
        pollTouch(1000, true);

        for (unsigned long nowMs = 1025; nowMs <= 5100; nowMs += 25) {
            if (shortRead) {
                Wire.queueRequestFrom(0, {});
            } else {
                Wire.queueEndTransmission(2);
            }
            processInput(nowMs);
            TEST_ASSERT_FALSE(touch.isTouchActive());
        }
        TEST_ASSERT_GREATER_THAN_INT(0, Wire.endCalls); // Includes recovery backoff.
        TEST_ASSERT_EQUAL_INT(0, maintenanceBootRequests);

        Wire.resetMock(); // Discard fault responses queued during backoff.
        setV1Alert(true);
        pollTouch(5500, true);
        TEST_ASSERT_EQUAL_INT(0, ble.setMuteCalls);

        pollTouch(9500, true);
        TEST_ASSERT_EQUAL_INT(0, ble.setMuteCalls);

        pollTouch(9525, false);
        pollTouch(9700, true);
        TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
        pollTouch(13700, true);
        TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
        TEST_ASSERT_EQUAL_INT(0, maintenanceBootRequests);
    }
}

void test_screen_holds_cannot_request_maintenance_but_boot_hold_can() {
    for (uint16_t coordinate : {10, 514}) {
        setUp();
        setV1Alert(false);
        for (unsigned long nowMs = 1000; nowMs <= 5500; nowMs += 25) {
            pollTouch(nowMs, true, coordinate);
            TEST_ASSERT_EQUAL(coordinate == 10, touch.isTouchActive());
            TEST_ASSERT_EQUAL_INT(0, maintenanceBootRequests);
        }
        TEST_ASSERT_EQUAL_UINT8(0, settings.get().activeSlot);

        // Exercise the same live callback through its sole authorized input.
        processInput(6000, true);
        processInput(10000, true);
        TEST_ASSERT_EQUAL_INT(0, maintenanceBootRequests);
        processInput(10025, false);
        TEST_ASSERT_EQUAL_INT(1, maintenanceBootRequests);
    }
}

void test_three_screen_taps_still_cycle_profile_once() {
    setV1Alert(false);
    pollTouch(1000, true);
    pollTouch(1050, false);
    pollTouch(1250, true);
    TEST_ASSERT_EQUAL_UINT8(0, settings.get().activeSlot);
    pollTouch(1300, false);
    pollTouch(1500, true);
    TEST_ASSERT_EQUAL_UINT8(1, settings.get().activeSlot);
    TEST_ASSERT_EQUAL_INT(1, settings.saveDeferredBackupCalls);
    TEST_ASSERT_EQUAL_INT(1, profilePresentationCalls);
    pollTouch(5500, true);
    TEST_ASSERT_EQUAL_UINT8(1, settings.get().activeSlot);
    TEST_ASSERT_EQUAL_INT(1, profilePresentationCalls);
    TEST_ASSERT_EQUAL_INT(0, maintenanceBootRequests);
}

void test_profile_cycle_callback_owns_admission_and_defers_local_presentation() {
    for (bool admitted : {false, true}) {
        setUp();
        setV1Alert(false);
        installProfileCycleCallback(admitted);
        pollTouch(1000, true);
        pollTouch(1050, false);
        pollTouch(1250, true);
        pollTouch(1300, false);
        pollTouch(1500, true);
        TEST_ASSERT_EQUAL_INT(1, profileCycleCallbackCalls);
        TEST_ASSERT_EQUAL_INT(1, profileCycleCallbackSlot);
        TEST_ASSERT_EQUAL_UINT8(0, settings.get().activeSlot);
        TEST_ASSERT_EQUAL_INT(0, profilePresentationCalls);
        TEST_ASSERT_EQUAL_INT(0, settings.saveDeferredBackupCalls);
    }
}

void test_invalid_touch_coordinates_cannot_mute_a_live_alert() {
    pollTouch(1000, true, 514);
    TEST_ASSERT_FALSE(touch.isTouchActive());
    TEST_ASSERT_EQUAL_INT(0, ble.setMuteCalls);
    pollTouch(1250, true, 10);
    TEST_ASSERT_TRUE(touch.isTouchActive());
    TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
    TEST_ASSERT_TRUE(ble.lastMuteValue);
}


void test_pending_mute_cannot_cross_complete_alert_replacement_between_polls() {
    for (uint16_t replacement : {34700, 35500}) {
        setUp();
        ble.nextMuteSendResult = SendResult::NOT_YET;
        pollTouch(1000, true);
        setV1Alert(false);
        setV1Alert(true, replacement);
        pollTouch(1025, false);
        TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
    }
}

void test_pending_mute_cannot_cross_session_reset_before_next_poll() {
    ble.nextMuteSendResult = SendResult::NOT_YET;
    pollTouch(1000, true);
    parser.resetAlertState();
    setV1Alert(true);
    pollTouch(1025, false);
    TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
}

void test_pending_mute_survives_ongoing_priority_change() {
    ble.nextMuteSendResult = SendResult::NOT_YET;
    pollTouch(1000, true);
    setV1Alert(true, 35500); // No aggregate clear: this remains one episode.
    pollTouch(1025, false);
    TEST_ASSERT_EQUAL_INT(2, ble.setMuteCalls);
    TEST_ASSERT_TRUE(ble.lastMuteValue);
}

void test_empty_radar_table_does_not_cancel_live_laser_mute() {
    setV1Alert(false);
    setV1Display(true);
    TEST_ASSERT_TRUE(parser.hasAlerts());
    ble.nextMuteSendResult = SendResult::NOT_YET;
    pollTouch(1000, true);
    setV1Alert(false);
    TEST_ASSERT_TRUE(parser.hasAlerts());
    pollTouch(1025, false);
    TEST_ASSERT_EQUAL_INT(2, ble.setMuteCalls);
    TEST_ASSERT_TRUE(ble.lastMuteValue);
}

void test_tap_toggles_lamp_only_k_once_using_detector_audio_state() {
    for (bool softMuted : {false, true}) {
        setUp();
        setV1Alert(false);
        const uint32_t tableLifetime = parser.alertLifetime();
        setV1KLamps(true, softMuted);
        TEST_ASSERT_TRUE(parser.hasDisplayRadar());
        TEST_ASSERT_EQUAL_UINT(0, parser.getAlertCount());
        TEST_ASSERT_FALSE(parser.hasAlerts());
        TEST_ASSERT_EQUAL_UINT32(tableLifetime, parser.alertLifetime());
        profileCycleAllowed = false; // Runtime also blocks idle gestures during live V1 radar.
        pollTouch(1000, false);
        TEST_ASSERT_EQUAL_INT(0, ble.setMuteCalls);
        pollTouch(1250, true);
        TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
        TEST_ASSERT_EQUAL(!softMuted, ble.lastMuteValue);
        pollTouch(1500, true);
        TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
        TEST_ASSERT_EQUAL_UINT8(0, settings.get().activeSlot);
    }
}

void test_pending_tap_survives_lamps_to_matching_detail_without_a_clear() {
    setV1Alert(false);
    setV1KLamps(true);
    ble.nextMuteSendResult = SendResult::NOT_YET;
    pollTouch(1000, true);
    parseV1Packet(0x43, {0x11, 0x5E, 0x56, 0xB0, 0, 0x24, 0x80}); // Matching 24.150 GHz K row.
    ble.nextMuteSendResult = SendResult::NOT_YET;
    pollTouch(1025, false);
    TEST_ASSERT_EQUAL_INT(2, ble.setMuteCalls);
    setV1KLamps(false);
    pollTouch(1050, false);
    TEST_ASSERT_EQUAL_INT(3, ble.setMuteCalls);
    TEST_ASSERT_TRUE(ble.lastMuteValue);
    pollTouch(1075, false);
    TEST_ASSERT_EQUAL_INT(3, ble.setMuteCalls);
}

void test_lamp_encounter_end_cancels_deferred_and_inflight_taps_before_reappearance() {
    enum class End { DisplayClear, EmptyTable, SessionReset };
    for (End end : {End::DisplayClear, End::EmptyTable, End::SessionReset}) {
        for (SendResult admission : {SendResult::NOT_YET, SendResult::IN_FLIGHT}) {
            setUp();
            setV1Alert(false);
            setV1KLamps(true);
            ble.nextMuteSendResult = admission;
            pollTouch(1000, true);
            TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
            if (end == End::SessionReset) parser.resetAlertState();
            else if (end == End::EmptyTable) setV1Alert(false);
            else setV1KLamps(false);
            setV1KLamps(true); // The old and new K encounters look identical at the next poll.
            processInput(1010); // Cancellation must precede reader throttling.
            TEST_ASSERT_FALSE(ble.commandInFlight(V1CommandOwner::TapGesture));
            TEST_ASSERT_EQUAL_INT(admission == SendResult::IN_FLIGHT ? 1 : 0, ble.cancelCommandCalls);
            pollTouch(1025, false);
            TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
            pollTouch(1250, true);
            TEST_ASSERT_EQUAL_INT(2, ble.setMuteCalls);
            TEST_ASSERT_TRUE(ble.lastMuteValue);
        }
    }
}

void test_lamps_authorize_no_frequency_mute_until_a_matching_outside_row_arrives() {
    setV1Alert(false);
    setV1KLamps(true);
    V1InTheBoxSettings box;
    box.bands[2].muteOutside = true;
    quiet.setInTheBoxSettings(box, ble.sessionGeneration());
    quiet.processInTheBox(0);
    TEST_ASSERT_EQUAL_INT(0, ble.setMuteCalls);
    parseV1Packet(0x43, {0x11, 0x5D, 0xE8, 0xB0, 0, 0x24, 0x80}); // 24.040 GHz, outside K box.
    quiet.processInTheBox(0);
    TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
    TEST_ASSERT_TRUE(ble.lastMuteValue);
}

void test_manual_lamp_unmute_survives_matching_outside_row_until_next_encounter() {
    V1InTheBoxSettings box;
    box.bands[2].muteOutside = true;
    quiet.setInTheBoxSettings(box, ble.sessionGeneration());
    setV1KLamps(true, true);
    quiet.processInTheBox(0);
    setV1Alert(false);
    setV1KLamps(true, true); // New lamp-only episode before the policy's next tick.
    pollTouch(1000, true);
    TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
    TEST_ASSERT_FALSE(ble.lastMuteValue);
    setV1KLamps(true, false);
    quiet.processInTheBox(1000);
    const std::vector<uint8_t> outsideK{0x11, 0x5D, 0xE8, 0xB0, 0, 0x24, 0x80};
    parseV1Packet(0x43, outsideK);
    quiet.processInTheBox(1000);
    TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
    setV1Alert(false);
    parseV1Packet(0x43, outsideK); // Same frequency in a newly published encounter.
    quiet.processInTheBox(1000);
    TEST_ASSERT_EQUAL_INT(2, ble.setMuteCalls);
    TEST_ASSERT_TRUE(ble.lastMuteValue);
}

void test_cleared_lamps_cannot_retry_using_a_contradicted_old_row() {
    setV1KLamps(true); // The K display contradicts the setup's retained Ka row.
    TEST_ASSERT_FALSE(parser.canPresentRadarTable());
    ble.nextMuteSendResult = SendResult::NOT_YET;
    pollTouch(1000, true);
    setV1KLamps(false);
    TEST_ASSERT_EQUAL_UINT(1, parser.getAlertCount());
    TEST_ASSERT_FALSE(parser.hasLiveAlertPresentation());
    pollTouch(1025, false);
    TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
    pollTouch(1250, true);
    TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
}

void test_lamp_only_encounter_between_idle_taps_cancels_partial_profile_gesture() {
    setV1Alert(false);
    pollTouch(1000, true);
    pollTouch(1050, false);
    pollTouch(1250, true);
    pollTouch(1300, false);
    setV1KLamps(true);
    setV1KLamps(false);
    pollTouch(1500, true);
    TEST_ASSERT_EQUAL_UINT8(0, settings.get().activeSlot);
    TEST_ASSERT_EQUAL_INT(0, ble.setMuteCalls);
}

void test_confirmed_mute_state_stops_pending_retry() {
    ble.nextMuteSendResult = SendResult::NOT_YET;
    pollTouch(1000, true);
    setV1Display(false, true);
    setV1Display(false, true);
    TEST_ASSERT_TRUE(parser.getDisplayState().muted);
    pollTouch(1025, false);
    TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
}

void test_tap_toggles_audio_mute_when_the_display_indicator_disagrees() {
    for (bool softMuted : {false, true}) {
        setUp();
        setV1Display(false, !softMuted, softMuted);
        setV1Display(false, !softMuted, softMuted);
        TEST_ASSERT_EQUAL(!softMuted, parser.getDisplayState().muted);
        TEST_ASSERT_EQUAL(softMuted, parser.getDisplayState().softMuted);
        pollTouch(1000, true);
        TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
        TEST_ASSERT_EQUAL(!softMuted, ble.lastMuteValue);
    }
}

void test_pending_mute_stops_on_audio_confirmation_before_the_indicator_changes() {
    ble.nextMuteSendResult = SendResult::NOT_YET;
    pollTouch(1000, true);
    setV1Display(false, false, true);
    pollTouch(1025, false);
    TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
}

void test_pending_unmute_waits_for_audio_confirmation_after_the_indicator_clears() {
    setV1Display(false, true, true);
    setV1Display(false, true, true);
    ble.nextMuteSendResult = SendResult::NOT_YET;
    pollTouch(1000, true);
    TEST_ASSERT_FALSE(ble.lastMuteValue);
    setV1Display(false, false, true);
    pollTouch(1025, false);
    TEST_ASSERT_EQUAL_INT(2, ble.setMuteCalls);
    TEST_ASSERT_FALSE(ble.lastMuteValue);
}

void test_partial_idle_taps_cannot_cross_unobserved_alert_or_session_boundary() {
    for (bool sessionReset : {false, true}) {
        setUp();
        setV1Alert(false);
        pollTouch(1000, true);
        pollTouch(1050, false);
        pollTouch(1250, true);
        pollTouch(1300, false);
        if (sessionReset) {
            parser.resetAlertState();
        } else {
            setV1Alert(true);
            setV1Alert(false); // Both publications happen before the next touch poll.
        }
        processInput(1310); // Also exercise cancellation while touch polling is gated.
        pollTouch(1500, true);
        TEST_ASSERT_EQUAL_UINT8(0, settings.get().activeSlot);
    }
}

void test_presentation_suspension_cancels_partial_taps_and_pending_mute() {
    ble.nextMuteSendResult = SendResult::NOT_YET;
    pollTouch(1000, true);
    tap.suspendForPresentationOwner();
    pollTouch(1025, false);
    TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
    setV1Alert(false);
    pollTouch(1250, true);
    pollTouch(1300, false);
    pollTouch(1500, true);
    pollTouch(1550, false);
    tap.suspendForPresentationOwner();
    pollTouch(1750, true);
    TEST_ASSERT_EQUAL_UINT8(0, settings.get().activeSlot);
}

void test_settings_exit_rearms_profile_taps_across_signed_uptime_boundary() {
    for (uint32_t start : {1000U, 0x7FFFF000U, 0x7FFFFF00U, 0x80001000U}) {
        setUp();
        setV1Alert(false);
        // Advance an already-running polling clock into the late-uptime cases.
        if (start > 1000U) pollTouch(0x7FFFE000U, false);
        pollTouch(start - 600U, true);
        pollTouch(start - 550U, false);
        pollTouch(start - 350U, true);
        pollTouch(start - 300U, false);

        processInput(start, true);
        processInput(start + 400U, false); // Enter settings; suspend partial taps.
        TEST_ASSERT_TRUE(touchUi.restorePresentationIfOwned());
        processInput(start + 1100U, true);
        processInput(start + 1500U, false); // Exit, outside the double-press window.
        TEST_ASSERT_FALSE(touchUi.restorePresentationIfOwned());

        const int reads = Wire.requestFromCalls;
        pollTouch(start + 1525U, false); // Clear the exit release gate.
        TEST_ASSERT_EQUAL_INT(reads + 1, Wire.requestFromCalls);
        pollTouch(start + 1650U, true);
        TEST_ASSERT_EQUAL_UINT8(0, settings.get().activeSlot);
        pollTouch(start + 1700U, false);
        pollTouch(start + 1900U, true);
        TEST_ASSERT_EQUAL_UINT8(0, settings.get().activeSlot);
        pollTouch(start + 1950U, false);
        pollTouch(start + 2150U, true);
        TEST_ASSERT_EQUAL_UINT8(1, settings.get().activeSlot);
        TEST_ASSERT_EQUAL_INT(1, profilePresentationCalls);
    }
}

void test_late_uptime_suspension_cancels_mute_retry_and_accepts_fresh_tap() {
    pollTouch(0x7FFFFF00U, false);
    ble.nextMuteSendResult = SendResult::NOT_YET;
    pollTouch(0x80001000U, true);
    TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
    tap.suspendForPresentationOwner();
    touch.requireRelease();
    pollTouch(0x80001025U, true); // The carried contact cannot retry or toggle.
    TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
    pollTouch(0x80001050U, false);
    TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
    pollTouch(0x80001150U, true);
    TEST_ASSERT_EQUAL_INT(2, ble.setMuteCalls);
    TEST_ASSERT_TRUE(ble.lastMuteValue);
}

void test_first_poll_is_immediate_even_at_late_uptime() {
    const int reads = Wire.requestFromCalls;
    pollTouch(0x80001000U, true);
    TEST_ASSERT_EQUAL_INT(reads + 1, Wire.requestFromCalls);
    TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
}

void test_poll_cadence_preserves_zero_deadline_at_clock_wrap() {
    pollTouch(0x7FFFFF00U, false);
    pollTouch(0xBFFFFF00U, false);
    pollTouch(0xFFFFFFE7U, false); // The next 32-bit deadline is exactly zero.
    const int reads = Wire.requestFromCalls;
    processInput(0xFFFFFFE8U);
    processInput(0xFFFFFFFFU);
    TEST_ASSERT_EQUAL_INT(reads, Wire.requestFromCalls);
    processInput(0);
    TEST_ASSERT_EQUAL_INT(reads + 1, Wire.requestFromCalls);
    processInput(24);
    TEST_ASSERT_EQUAL_INT(reads + 1, Wire.requestFromCalls);
    processInput(25);
    TEST_ASSERT_EQUAL_INT(reads + 2, Wire.requestFromCalls);
}


void test_alp_only_context_consumes_contacts_without_cycling_profiles() {
    setV1Alert(false);
    pollTouch(1000, true);
    pollTouch(1050, false);
    pollTouch(1250, true);
    pollTouch(1300, false);
    profileCycleAllowed = false;
    processInput(1310); // Context cancellation is independent of reader polling.
    pollTouch(1500, true);
    pollTouch(1550, false);
    TEST_ASSERT_EQUAL_UINT8(0, settings.get().activeSlot);
    TEST_ASSERT_EQUAL_INT(0, ble.setMuteCalls);
    profileCycleAllowed = true;
    pollTouch(1750, true);
    pollTouch(2000, true); // The held blocked/fresh contact is never another tap.
    TEST_ASSERT_EQUAL_UINT8(0, settings.get().activeSlot);
    pollTouch(2025, false);
    pollTouch(2250, true);
    pollTouch(2300, false);
    pollTouch(2500, true);
    TEST_ASSERT_EQUAL_UINT8(1, settings.get().activeSlot);
}

void test_v1_mute_retry_remains_available_with_alp_overlay() {
    profileCycleAllowed = false;
    ble.nextMuteSendResult = SendResult::NOT_YET;
    pollTouch(1000, true);
    pollTouch(1025, false);
    TEST_ASSERT_EQUAL_INT(2, ble.setMuteCalls);
    TEST_ASSERT_TRUE(ble.lastMuteValue);
    TEST_ASSERT_EQUAL_UINT8(0, settings.get().activeSlot);
}

void test_lifetime_tracks_aggregate_start_end_and_explicit_session_reset() {
    setV1Alert(false);
    const uint32_t idle = parser.alertLifetime();
    setV1Alert(false);
    TEST_ASSERT_EQUAL_UINT32(idle, parser.alertLifetime());
    setV1Display(true);
    const uint32_t laser = parser.alertLifetime();
    TEST_ASSERT_TRUE(laser != idle);
    setV1Alert(true);
    setV1Alert(false);
    TEST_ASSERT_EQUAL_UINT32(laser, parser.alertLifetime());
    setV1Display(false);
    const uint32_t ended = parser.alertLifetime();
    TEST_ASSERT_TRUE(ended != laser);
    parser.resetAlertState();
    TEST_ASSERT_TRUE(ended != parser.alertLifetime());
}


void test_inflight_tap_is_harvested_after_early_audio_feedback() {
    ble.nextMuteSendResult = SendResult::IN_FLIGHT;
    pollTouch(1000, true);
    TEST_ASSERT_TRUE(ble.commandInFlight(V1CommandOwner::TapGesture));
    setV1Display(false, false, true);
    pollTouch(1025, false);
    TEST_ASSERT_EQUAL_INT(2, ble.setMuteCalls);
    TEST_ASSERT_FALSE(ble.commandInFlight(V1CommandOwner::TapGesture));
    pollTouch(1050, false);
    TEST_ASSERT_EQUAL_INT(2, ble.setMuteCalls);
}

void test_inflight_tap_is_cancelled_on_alert_end_and_presentation_suspension() {
    for (bool suspend : {false, true}) {
        setUp();
        ble.nextMuteSendResult = SendResult::IN_FLIGHT;
        pollTouch(1000, true);
        TEST_ASSERT_TRUE(ble.commandInFlight(V1CommandOwner::TapGesture));
        if (suspend) tap.suspendForPresentationOwner();
        else {
            setV1Alert(false);
            pollTouch(1025, false);
        }
        TEST_ASSERT_FALSE(ble.commandInFlight(V1CommandOwner::TapGesture));
        TEST_ASSERT_EQUAL_INT(1, ble.cancelCommandCalls);
        TEST_ASSERT_EQUAL_INT(static_cast<int>(V1CommandOwner::TapGesture),
                              static_cast<int>(ble.lastCancelledCommandOwner));
        TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
    }
}

void test_brief_phone_session_cancels_pending_tap_before_retry() {
    for (auto result : {SendResult::NOT_YET, SendResult::IN_FLIGHT}) {
        setUp();
        ble.nextMuteSendResult = result;
        pollTouch(1000, true);
        ++ble.proxyConnectionEpochForTest;
        processInput(1010); // Ownership changes even before the next poll.
        TEST_ASSERT_FALSE(ble.commandInFlight(V1CommandOwner::TapGesture));
        pollTouch(1025, false);
        TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
        pollTouch(1300, true);
        TEST_ASSERT_EQUAL_INT(2, ble.setMuteCalls);
    }
}

void test_tap_toggles_a_live_alert_while_a_phone_is_connected() {
    ble.setProxyConnected(true);
    ble.activeProxyPhoneSession = true;
    processInput(900); // The phone attached before the driver touched the screen.
    pollTouch(1000, true);
    TEST_ASSERT_EQUAL_INT(1, ble.setMuteCalls);
    TEST_ASSERT_TRUE(ble.lastMuteValue);
    setV1Display(false, true);
    pollTouch(1100, false);
    pollTouch(1400, true);
    TEST_ASSERT_EQUAL_INT(2, ble.setMuteCalls);
    TEST_ASSERT_FALSE(ble.lastMuteValue);
    ble.setProxyConnected(false);
    ble.activeProxyPhoneSession = false;
}

void test_profile_gesture_cannot_span_phone_ownership_or_a_full_clock_cycle() {
    for (bool handoff : {false, true}) {
        setUp();
        setV1Alert(false);
        pollTouch(1000, true);
        pollTouch(1050, false);
        pollTouch(1250, true);
        pollTouch(1300, false);
        if (handoff) {
            ++ble.proxyConnectionEpochForTest;
        } else {
            pollTouch(2000, false);
            pollTouch(0x7FFFFFFFU, false);
            pollTouch(0xFFFFFF00U, false);
        }
        pollTouch(1500, true);
        TEST_ASSERT_EQUAL_UINT8(0, settings.get().activeSlot);
        pollTouch(1550, false);
        pollTouch(1750, true);
        pollTouch(1800, false);
        pollTouch(2000, true);
        TEST_ASSERT_EQUAL_UINT8(1, settings.get().activeSlot);
    }
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_brief_phone_session_cancels_pending_tap_before_retry);
    RUN_TEST(test_tap_toggles_a_live_alert_while_a_phone_is_connected);
    RUN_TEST(test_profile_gesture_cannot_span_phone_ownership_or_a_full_clock_cycle);
    RUN_TEST(test_tap_toggles_lamp_only_k_once_using_detector_audio_state);
    RUN_TEST(test_pending_tap_survives_lamps_to_matching_detail_without_a_clear);
    RUN_TEST(test_lamp_encounter_end_cancels_deferred_and_inflight_taps_before_reappearance);
    RUN_TEST(test_cleared_lamps_cannot_retry_using_a_contradicted_old_row);
    RUN_TEST(test_lamps_authorize_no_frequency_mute_until_a_matching_outside_row_arrives);
    RUN_TEST(test_manual_lamp_unmute_survives_matching_outside_row_until_next_encounter);
    RUN_TEST(test_lamp_only_encounter_between_idle_taps_cancels_partial_profile_gesture);
    RUN_TEST(test_inflight_tap_is_harvested_after_early_audio_feedback);
    RUN_TEST(test_inflight_tap_is_cancelled_on_alert_end_and_presentation_suspension);

    RUN_TEST(test_alp_only_context_consumes_contacts_without_cycling_profiles);
    RUN_TEST(test_v1_mute_retry_remains_available_with_alp_overlay);
    RUN_TEST(test_lifetime_tracks_aggregate_start_end_and_explicit_session_reset);
    RUN_TEST(test_pending_mute_cannot_cross_complete_alert_replacement_between_polls);
    RUN_TEST(test_pending_mute_cannot_cross_session_reset_before_next_poll);
    RUN_TEST(test_pending_mute_survives_ongoing_priority_change);
    RUN_TEST(test_empty_radar_table_does_not_cancel_live_laser_mute);
    RUN_TEST(test_confirmed_mute_state_stops_pending_retry);
    RUN_TEST(test_tap_toggles_audio_mute_when_the_display_indicator_disagrees);
    RUN_TEST(test_pending_mute_stops_on_audio_confirmation_before_the_indicator_changes);
    RUN_TEST(test_pending_unmute_waits_for_audio_confirmation_after_the_indicator_clears);
    RUN_TEST(test_partial_idle_taps_cannot_cross_unobserved_alert_or_session_boundary);
    RUN_TEST(test_presentation_suspension_cancels_partial_taps_and_pending_mute);
    RUN_TEST(test_settings_exit_rearms_profile_taps_across_signed_uptime_boundary);
    RUN_TEST(test_late_uptime_suspension_cancels_mute_retry_and_accepts_fresh_tap);
    RUN_TEST(test_first_poll_is_immediate_even_at_late_uptime);
    RUN_TEST(test_poll_cadence_preserves_zero_deadline_at_clock_wrap);
    RUN_TEST(test_invalid_touch_coordinates_cannot_mute_a_live_alert);
    RUN_TEST(test_active_alert_tap_retries_one_transient_mute_without_resend_after_success);
    RUN_TEST(test_alert_clear_drops_stale_mute_retry);
    RUN_TEST(test_failed_touch_reads_invalidate_level_without_turning_recovery_into_a_tap);
    RUN_TEST(test_screen_holds_cannot_request_maintenance_but_boot_hold_can);
    RUN_TEST(test_three_screen_taps_still_cycle_profile_once);
    RUN_TEST(test_profile_cycle_callback_owns_admission_and_defers_local_presentation);
    return UNITY_END();
}
