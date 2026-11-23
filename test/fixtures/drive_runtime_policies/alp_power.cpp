
#include "test/mocks/Arduino.h"
#include "test/mocks/battery_manager.h"
#include "test/mocks/display.h"
#include "test/mocks/settings.h"
#include "test/mocks/runtime_presentation_source.h"
#include <cstdio>
#include <initializer_list>
#include <unity.h>
SerialClass Serial;
unsigned long mockMillis = 0, mockMicros = 0;
#include "include/main_runtime_state.h"
#include "src/modules/alp/alp_runtime_module.cpp"
#include "src/modules/event_log/product_event.h"
#include "src/modules/power/power_module.cpp"
#include "src/modules/touch/touch_ui_module.cpp"
#include "src/runtime_coordinator.h"
#include "src/touch_handler.cpp"
void audio_set_volume(uint8_t) {}
void play_test_voice() {}
void setUp() {
    mockMillis = 0;
    mockMicros = 0;
}
void tearDown() {}

struct Connection {
    bool connected = false, backpressured = false, overloaded = false,
         requestShowInitialScanning = false;
};
struct Preview {
    bool isRunning() const { return false; }
    void cancel() {}
};
struct Edge {};
class DriveRuntime {
  public:
    BatteryManager battery_;
    V1Display display_;
    SettingsManager settings_;
    RuntimePresentationSource presentation_{settings_};
    PowerModule power_;
    AlpRuntimeModule alp_;
    ProductEventBuilder events_;
    std::vector<ProductEvent> records;

    MainRuntimeState state_;
    Preview preview_;
    bool boot = false;
    uint32_t presentationElapsedMs = 0;
    TouchHandler touch_;
    TouchUiModule touchUi_;
    DriveRuntime() {
        battery_.setOnBattery(true);
        battery_.setBatteryPercent(90);
        settings_.settings.autoPowerOffMinutes = 1;
        power_.begin(&battery_, &display_, &settings_, presentation_);
        alp_.begin(true);
        events_.begin([](const ProductEvent& event, void* context) {
            static_cast<DriveRuntime*>(context)->records.push_back(event);
            return true;
        }, this);
        alp_.setEndObserver([](uint32_t ms, void* context) {
            static_cast<DriveRuntime*>(context)->observeAlpProductState(ms);
        }, this);
        touch_.begin();
        touchUi_.begin(&display_, &touch_, &settings_, {}, presentation_);
    }
    bool active() { return true; }
    DriveLoopTiming beginDriveLoop() {
        return {static_cast<uint32_t>(mockMicros),
                static_cast<uint32_t>(mockMillis)};
    }
    Connection processConnectionRuntime(uint32_t) { return {}; }
    void acceptConnectionSnapshot(const Connection &) {}
    bool powerOwnsPresentation() { return power_.ownsDisplayPresentation(); }
    void showInitialScanningScreen() {}
    void markInitialScanningScreenHandled() {}
    void presentConnectionState(const Connection &) {
        mockMillis = static_cast<uint32_t>(mockMillis + presentationElapsedMs);
    }
    void processPower(uint32_t);
    void processAlp(uint32_t);
    void processAlpPresentationAndPower(uint32_t);
    bool processTouch(uint32_t now) { return touchUi_.process(now, boot); }
    void servicePowerDisplayOwnership(uint32_t) {}
    bool preemptSettingsForLiveAlert() {
        return alp_.ownsLaserDisplay() && alp_.currentEvent().active;
    }
    void openBootReadyGate(uint32_t) {}
    void processBleRuntime() {}
    void processGps(uint32_t) {}
    void processSpeed(uint32_t) {}
    void processSpeedAlert(uint32_t) {}
    void observeAlpProductState(uint32_t);
    void processPeriodicMaintenance(uint32_t, bool, bool, bool, bool) {}
    void finishDriveLoop(bool, uint32_t, bool) {}
    void processTapGesture(uint32_t) {}
    void processBleQueue() {}
    bool bleQueueBackpressured() { return false; }
    void processConnectionCycle(uint32_t, bool) {}
    void processObd(uint32_t, bool) {}
    bool hasLiveAlertPresentation() {
        return alp_.ownsLaserDisplay() && alp_.currentEvent().active;
    }
    void servicePowerAlertPresentation(uint32_t, bool) {}
    bool powerAlertPresentationNeedsRestore() { return false; }
    Edge consumeDisplayEdges() { return {}; }
    bool processParsedPolicies(const Edge &) { return false; }
    void presentDisplay(const Edge &, bool) {}
    DriveLoopDispatch processConnectionDispatch(bool) {
        return {static_cast<uint32_t>(mockMillis), false};
    }
    void tick(uint32_t now, bool heartbeat = false) {
        mockMillis = now;
        mockMicros = now * 1000u;
        if (heartbeat) {
            const uint8_t bytes[] = {0xB0, 0x03, 0, 0x33};
            alp_.testInjectBytes(bytes, sizeof(bytes));
            alp_.testSetLastUartByteMs(now);
        }
        DriveLoopCoordinator::tick(*this);
    }
};
#include "alp_power.inc"

void exercise_alp_presence(bool sliders, uint32_t heartbeatAt, uint32_t phaseElapsedMs = 0) {
    DriveRuntime r;
    r.power_.onV1DataReceived();
    mockMillis = 1000;
    r.power_.onV1ConnectionChange(false);
    if (sliders) {
        r.boot = true;
        r.tick(2000);
        r.boot = false;
        r.tick(2400);
        TEST_ASSERT_EQUAL_INT(1, r.display_.showSettingsSlidersCalls);
    }
    r.tick(heartbeatAt, true);
    TEST_ASSERT_TRUE(r.state_.alpSignalActive);
    TEST_ASSERT_FALSE(r.power_.autoPowerOffTimerRunningForTest());
    TEST_ASSERT_EQUAL_INT(0, r.battery_.powerOffCalls);
    if (sliders)
        TEST_ASSERT_EQUAL_INT(0, r.display_.hideBrightnessSliderCalls);
    const uint32_t silenceAt = heartbeatAt + 4001;
    r.presentationElapsedMs = phaseElapsedMs;
    r.tick(silenceAt);
    r.presentationElapsedMs = 0;
    const uint32_t timerStartedAt = silenceAt + phaseElapsedMs;
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, r.battery_.powerOffCalls,
                                 "ALP loss must start a full interval, even after same-pass work");
    TEST_ASSERT_FALSE(r.state_.alpSignalActive);
    TEST_ASSERT_TRUE(r.power_.autoPowerOffTimerRunningForTest());
    TEST_ASSERT_EQUAL_UINT32(timerStartedAt,
                             r.power_.autoPowerOffTimerStartForTest());
    r.tick(timerStartedAt + 59999);
    TEST_ASSERT_EQUAL_INT(0, r.battery_.powerOffCalls);
    r.tick(timerStartedAt + 60000);
    TEST_ASSERT_EQUAL_INT(1, r.battery_.powerOffCalls);
}
void test_normal_heartbeat_and_silence_reconcile_power() {
    exercise_alp_presence(false, 59000);
}
void test_slider_heartbeat_and_silence_reconcile_power() {
    exercise_alp_presence(true, 59000);
}
void test_normal_heartbeat_at_expiry_cancels_before_shutdown() {
    exercise_alp_presence(false, 61000);
}
void test_slider_heartbeat_at_expiry_cancels_before_shutdown() {
    exercise_alp_presence(true, 61000);
}
void test_normal_alp_loss_after_phase_work_waits_full_interval() {
    exercise_alp_presence(false, 59000, 1);
}
void test_slider_alp_loss_after_phase_work_waits_full_interval() {
    exercise_alp_presence(true, 59000, 1);
}
void test_normal_alp_loss_at_clock_wrap_waits_full_interval() {
    exercise_alp_presence(false, UINT32_MAX - 4001, 1);
}
void test_slider_alp_loss_at_clock_wrap_waits_full_interval() {
    exercise_alp_presence(true, UINT32_MAX - 4001, 1);
}
void exercise_advancing_clock_cancellation(bool sliders) {
    DriveRuntime r;
    if (sliders) {
        r.boot = true;
        r.tick(1000);
        r.boot = false;
        r.tick(1400);
        TEST_ASSERT_EQUAL_INT(1, r.display_.showSettingsSlidersCalls);
    }
    r.tick(10000, true);
    r.presentationElapsedMs = 1;
    r.tick(14001);
    TEST_ASSERT_TRUE(r.power_.autoPowerOffTimerRunningForTest());
    TEST_ASSERT_EQUAL_INT(0, r.battery_.powerOffCalls);
    r.tick(74002, true);
    TEST_ASSERT_TRUE(r.state_.alpSignalActive);
    TEST_ASSERT_FALSE(r.power_.autoPowerOffTimerRunningForTest());
    TEST_ASSERT_EQUAL_INT(0, r.battery_.powerOffCalls);
}
void test_normal_new_heartbeat_cancels_with_advancing_clock() {
    exercise_advancing_clock_cancellation(false);
}
void test_slider_new_heartbeat_cancels_with_advancing_clock() {
    exercise_advancing_clock_cancellation(true);
}
void test_disabled_auto_off_stays_disabled_after_alp_loss() {
    DriveRuntime r;
    r.settings_.settings.autoPowerOffMinutes = 0;
    r.tick(10000, true);
    r.presentationElapsedMs = 1;
    r.tick(14001);
    r.tick(100000);
    TEST_ASSERT_TRUE(r.power_.autoPowerOffArmedForTest());
    TEST_ASSERT_FALSE(r.power_.autoPowerOffTimerRunningForTest());
    TEST_ASSERT_EQUAL_INT(0, r.battery_.powerOffCalls);
}
void test_absent_unarmed_alp_stays_awake_with_advancing_clock() {
    DriveRuntime r;
    r.presentationElapsedMs = 1;
    r.tick(10000);
    r.tick(100000);
    TEST_ASSERT_FALSE(r.power_.autoPowerOffArmedForTest());
    TEST_ASSERT_FALSE(r.power_.autoPowerOffTimerRunningForTest());
    TEST_ASSERT_EQUAL_INT(0, r.battery_.powerOffCalls);
}
static void observeUart(DriveRuntime& runtime, uint32_t ms, std::initializer_list<uint8_t> input) {
    runtime.alp_.testInjectBytes(input.begin(), input.size());
    runtime.alp_.testSetLastUartByteMs(ms);
    runtime.processAlp(ms);
    runtime.observeAlpProductState(ms);
}

void test_valid_alp_frame_cancels_expiring_power_timer_at_rollover() {
    for (uint32_t frameAt : {UINT32_MAX, 1u, 0u}) {
        DriveRuntime runtime;
        mockMillis = frameAt - 60000u;
        runtime.power_.onV1DataReceived();
        runtime.power_.onV1ConnectionChange(false);
        runtime.tick(frameAt - 1u);
        TEST_ASSERT_TRUE(runtime.power_.autoPowerOffTimerRunningForTest());

        runtime.tick(frameAt, true);
        TEST_ASSERT_EQUAL_UINT8(3, runtime.alp_.snapshot().lastHbByte1);
        TEST_ASSERT_EQUAL_INT(0, runtime.battery_.powerOffCalls);
        TEST_ASSERT_TRUE(runtime.state_.alpSignalActive);
        TEST_ASSERT_FALSE(runtime.power_.autoPowerOffTimerRunningForTest());
    }
}

void test_alp_power_and_log_follow_valid_frames_across_rollover() {
    DriveRuntime runtime;
    observeUart(runtime, UINT32_MAX - 2u, {0xB0, 3, 0, 0x33});
    observeUart(runtime, UINT32_MAX - 1u, {0x98, 0, 0xE3, 0x7B, 0xC8, 0, 0xD5, 0x1D});
    TEST_ASSERT_TRUE(runtime.alp_.currentEvent().active);
    runtime.tick(UINT32_MAX, true);
    const auto eventsWhileConnected = runtime.records.size();
    runtime.tick(0, true);
    runtime.tick(1, true);
    TEST_ASSERT_EQUAL_UINT(eventsWhileConnected, runtime.records.size());

    // Raw bytes continue while the active encounter's last valid frame ages.
    const uint32_t deadline = 1u + AlpRuntimeModule::HEARTBEAT_TIMEOUT_MS;
    observeUart(runtime, deadline, {0xB0, 3, 0, 0xFF});
    runtime.tick(deadline);
    TEST_ASSERT_TRUE(runtime.state_.alpSignalActive);
    TEST_ASSERT_EQUAL_UINT(eventsWhileConnected, runtime.records.size());
    runtime.tick(deadline + 1u);
    TEST_ASSERT_FALSE(runtime.state_.alpSignalActive);
    TEST_ASSERT_EQUAL_UINT(eventsWhileConnected + 1, runtime.records.size());
    TEST_ASSERT_EQUAL(ProductEventKind::LINK_LOST, runtime.records.back().kind);

    runtime.tick(deadline + 2u, true);
    TEST_ASSERT_TRUE(runtime.state_.alpSignalActive);
    TEST_ASSERT_EQUAL_UINT(eventsWhileConnected + 2, runtime.records.size());
    TEST_ASSERT_EQUAL(ProductEventKind::LINK_RESTORED, runtime.records.back().kind);
}

void test_alp_noise_at_zero_does_not_arm_portable_power() {
    DriveRuntime runtime;
    observeUart(runtime, 0, {0xB0, 3, 0, 0xFF});
    runtime.tick(0);
    TEST_ASSERT_TRUE(runtime.alp_.snapshot().uartActive);
    TEST_ASSERT_FALSE(runtime.state_.alpSignalActive);
    TEST_ASSERT_FALSE(runtime.power_.autoPowerOffArmedForTest());
}

static std::vector<ProductEvent> encounterEdges(const DriveRuntime& runtime) {
    std::vector<ProductEvent> edges;
    for (const auto& record : runtime.records) {
        if (record.kind == ProductEventKind::BEGIN || record.kind == ProductEventKind::END)
            edges.push_back(record);
    }
    return edges;
}

void test_adjacent_alp_encounters_log_distinct_ids_and_ordered_boundaries() {
    DriveRuntime runtime;
    observeUart(runtime, 100, {0xB0, 3, 0, 0x33});
    observeUart(runtime, 200, {0x98, 0, 0xE3, 0x7B});
    observeUart(runtime, 210, {0xC8, 0, 0xD5, 0x1D});
    observeUart(runtime, 250, {0xD0, 0, 0xFD, 0x4D});
    for (uint32_t ms = 1000; ms <= 5000; ms += 1000)
        observeUart(runtime, ms, {0xB0, 3, 0, 0x33});
    const auto first = runtime.alp_.currentEvent().sessionGeneration;
    observeUart(runtime, 5251, {0x98, 0, 0xE3, 0x7B});
    TEST_ASSERT_NOT_EQUAL(first, runtime.alp_.currentEvent().sessionGeneration);
    const auto edges = encounterEdges(runtime);
    TEST_ASSERT_EQUAL_UINT(3, edges.size());
    TEST_ASSERT_EQUAL(ProductEventKind::BEGIN, edges[0].kind);
    TEST_ASSERT_EQUAL(ProductEventKind::END, edges[1].kind);
    TEST_ASSERT_EQUAL(ProductEventKind::BEGIN, edges[2].kind);
    TEST_ASSERT_EQUAL_UINT32(edges[0].id, edges[1].id);
    TEST_ASSERT_NOT_EQUAL(edges[1].id, edges[2].id);
    TEST_ASSERT_EQUAL_UINT32(5251, edges[1].ms);
    TEST_ASSERT_EQUAL_UINT32(5251, edges[2].ms);
}

void test_two_alp_ends_in_one_drain_both_reach_the_writer() {
    DriveRuntime runtime;
    observeUart(runtime, 100, {0xB0, 3, 0, 0x33});
    observeUart(runtime, 200, {0x98, 0, 0xE3, 0x7B, 0xC8, 0, 0xD5, 0x1D, 0xD0, 0, 0xFD, 0x4D});
    for (uint32_t ms = 1000; ms <= 5000; ms += 1000)
        observeUart(runtime, ms, {0xB0, 3, 0, 0x33});
    const auto first = runtime.alp_.currentEvent().sessionGeneration;
    // Teardown expiry closes the identified first session. These eight bytes
    // then open and close the next eligible session before the poll returns.
    observeUart(runtime, 5251, {0x98, 0, 0xE3, 0x7B, 0xD0, 0, 0xFD, 0x4D});
    TEST_ASSERT_NOT_EQUAL(first, runtime.alp_.endedEvent().sessionGeneration);
    const auto edges = encounterEdges(runtime);
    TEST_ASSERT_EQUAL_UINT(4, edges.size());
    TEST_ASSERT_EQUAL(ProductEventKind::BEGIN, edges[0].kind);
    TEST_ASSERT_EQUAL(ProductEventKind::END, edges[1].kind);
    TEST_ASSERT_EQUAL(ProductEventKind::BEGIN, edges[2].kind);
    TEST_ASSERT_EQUAL(ProductEventKind::END, edges[3].kind);
    TEST_ASSERT_EQUAL_UINT32(edges[0].id, edges[1].id);
    TEST_ASSERT_EQUAL_UINT32(edges[2].id, edges[3].id);
    TEST_ASSERT_NOT_EQUAL(edges[0].id, edges[2].id);
}

void test_short_eligible_alp_event_logs_once_and_warmup_stays_silent() {
    DriveRuntime runtime;
    observeUart(runtime, 100, {0x98, 2, 0, 0x1A, 0xD0, 0, 0xFD, 0x4D});
    TEST_ASSERT_TRUE(runtime.records.empty());
    observeUart(runtime, 9000, {0xB0, 3, 0, 0x33});
    observeUart(runtime, 10000, {0x98, 0, 0xE3, 0x7B, 0xD0, 0, 0xFD, 0x4D});
    TEST_ASSERT_TRUE(runtime.alp_.endedEvent().active);
    const auto edges = encounterEdges(runtime);
    TEST_ASSERT_EQUAL_UINT(2, edges.size());
    TEST_ASSERT_EQUAL(ProductEventKind::BEGIN, edges[0].kind);
    TEST_ASSERT_EQUAL(ProductEventKind::END, edges[1].kind);
    TEST_ASSERT_EQUAL_UINT32(edges[0].id, edges[1].id);
    TEST_ASSERT_EQUAL_UINT32(10000, edges[0].ms);
    TEST_ASSERT_EQUAL_UINT32(10000, edges[1].ms);
    const auto count = runtime.records.size();
    runtime.observeAlpProductState(12000);
    TEST_ASSERT_EQUAL_UINT(count, runtime.records.size());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_valid_alp_frame_cancels_expiring_power_timer_at_rollover);
    RUN_TEST(test_alp_power_and_log_follow_valid_frames_across_rollover);
    RUN_TEST(test_alp_noise_at_zero_does_not_arm_portable_power);
    RUN_TEST(test_adjacent_alp_encounters_log_distinct_ids_and_ordered_boundaries);
    RUN_TEST(test_short_eligible_alp_event_logs_once_and_warmup_stays_silent);
    RUN_TEST(test_two_alp_ends_in_one_drain_both_reach_the_writer);
    RUN_TEST(test_normal_heartbeat_and_silence_reconcile_power);
    RUN_TEST(test_slider_heartbeat_and_silence_reconcile_power);
    RUN_TEST(test_normal_heartbeat_at_expiry_cancels_before_shutdown);
    RUN_TEST(test_slider_heartbeat_at_expiry_cancels_before_shutdown);
    RUN_TEST(test_normal_alp_loss_after_phase_work_waits_full_interval);
    RUN_TEST(test_slider_alp_loss_after_phase_work_waits_full_interval);
    RUN_TEST(test_normal_alp_loss_at_clock_wrap_waits_full_interval);
    RUN_TEST(test_slider_alp_loss_at_clock_wrap_waits_full_interval);
    RUN_TEST(test_normal_new_heartbeat_cancels_with_advancing_clock);
    RUN_TEST(test_slider_new_heartbeat_cancels_with_advancing_clock);
    RUN_TEST(test_disabled_auto_off_stays_disabled_after_alp_loss);
    RUN_TEST(test_absent_unarmed_alp_stays_awake_with_advancing_clock);
    return UNITY_END();
}
