// Real BLE queue -> parser -> display persistence owner.
// Completed/coalesced episodes retain the same timestamps and presentation.
#include <unity.h>

#include <initializer_list>
#include <vector>

#include "../mocks/Arduino.h"
#include "../mocks/ble_client.h"
#include "../mocks/settings.h"
#include "../mocks/modules/power/power_module.h"

SerialClass Serial;
unsigned long mockMillis = 0;
unsigned long mockMicros = 0;

// Include the real parser before any module can select its test double.
#include "../../src/packet_parser.h"
#include "../../src/packet_parser.cpp"
#include "../../src/packet_parser_alerts.cpp"
#include "../mocks/display.h"
#include "../mocks/runtime_presentation_source.h"
#include "../../src/modules/alert_persistence/alert_persistence_module.cpp"
#include "../../src/modules/alp/alp_event_latch.cpp"
#include "../../src/modules/display/render_frame_composer.cpp"
#include "../../src/modules/display/display_pipeline_module.cpp"
#include "../support/display_pipeline_fixture.h"
void QuietCoordinatorModule::syncCommittedState() { TEST_FAIL_MESSAGE("unexpected quiet owner"); }

class DisplayPreviewModule {
  public:
    bool isRunning() const { return false; }
    void cancel() {}
};
#include "../../src/modules/ble/ble_queue_module.cpp"

namespace {
struct DisplayRuntime {
    BleQueueModule queue;
    PacketParser parser;
    V1BLEClient ble;
    DisplayPreviewModule preview;
    PowerModule power;
    SettingsManager settings;
    RuntimePresentationSource presentation{settings};
    V1Display display;
    AlertPersistenceModule persistence;
    DisplayMode mode = DisplayMode::IDLE;
    DisplayPipelineModule pipeline;
    uint32_t ingressSequence = 0;
    uint32_t generation = 9;

    DisplayRuntime() {
        DisplayPipelineDependencies dependencies;
        dependencies.displayMode = &mode;
        dependencies.display = &display;
        dependencies.parser = &parser;
        dependencies.settings = &settings;
        dependencies.presentation = &presentation;
        dependencies.ble = &ble;
        dependencies.alertPersistence = &persistence;
        pipeline.begin(dependencies);
        TEST_ASSERT_TRUE(queue.begin(&ble, &parser, &preview, &power));
        queue.openSession(generation);
        enqueue(PACKET_ID_RESP_ALL_VOLUME, {6, 2, 6, 2}, 9000);
        present(9000);
    }

    ~DisplayRuntime() { queue.end(); }

    void enqueue(uint8_t id, std::initializer_list<uint8_t> payload, uint32_t nowMs) {
        const uint8_t destination = (id == PACKET_ID_ALERT_DATA || id == PACKET_ID_DISPLAY_DATA) ? 0xD8 : 0xD6;
        std::vector<uint8_t> frame{0xAA, destination, 0xEA, id, static_cast<uint8_t>(payload.size() + 1)};
        frame.insert(frame.end(), payload);
        uint8_t checksum = 0;
        for (uint8_t value : frame) checksum = static_cast<uint8_t>(checksum + value);
        frame.push_back(checksum);
        frame.push_back(0xAB);
        TEST_ASSERT_TRUE(queue.tryOnNotify(frame.data(), frame.size(), 0xB2CE, generation, nowMs, ++ingressSequence));
    }

    void alert(uint32_t nowMs, uint16_t frequency = 34700, bool secondary = false) {
        enqueue(PACKET_ID_ALERT_DATA,
                {static_cast<uint8_t>(secondary ? 0x12 : 0x11), static_cast<uint8_t>(frequency >> 8),
                 static_cast<uint8_t>(frequency), 0xAC, 0, 0x22, 0x80}, nowMs);
        if (secondary) {
            enqueue(PACKET_ID_ALERT_DATA, {0x22, 0x5E, 0x56, 0x90, 0, 0x24, 0}, nowMs);
        }
    }

    void clear(uint32_t nowMs) { enqueue(PACKET_ID_ALERT_DATA, {0, 0, 0, 0, 0, 0, 0}, nowMs); }

    void admit(uint32_t nowMs) {
        presentParsedFrame(pipeline, nowMs);
    }

    void present(uint32_t nowMs) {
        mockMillis = nowMs;
        queue.process();
        TEST_ASSERT_TRUE(queue.consumeParsedFlag());
        admit(nowMs);
        TEST_ASSERT_EQUAL_UINT32(0, HealthCounters::inputDrops());
    }
};
} // namespace

void setUp() {
    mockMillis = mockMicros = 0;
    HealthCounters::reset();
}
void tearDown() {}

void test_batched_completed_encounter_retains_priority_until_original_expiry() {
    DisplayRuntime runtime;
    runtime.settings.mutableSettings().slot0AlertPersist = 3;
    runtime.alert(10000, 34700, true);
    runtime.clear(10100);
    runtime.present(11500);
    TEST_ASSERT_EQUAL(RenderFramePrimaryKind::V1_PERSISTED, runtime.display.lastRenderFrame.primaryKind);
    TEST_ASSERT_EQUAL_UINT32(34700, runtime.display.lastRenderFrame.v1Priority.frequency);
    runtime.pipeline.refreshBlinkTick(13099);
    TEST_ASSERT_EQUAL(RenderFramePrimaryKind::V1_PERSISTED, runtime.display.lastRenderFrame.primaryKind);
    TEST_ASSERT_TRUE(runtime.pipeline.v1PresentationRefreshDue(13100));
    runtime.pipeline.refreshBlinkTick(13100);
    TEST_ASSERT_EQUAL(RenderFramePrimaryKind::IDLE, runtime.display.lastRenderFrame.primaryKind);
    runtime.admit(13200);
    TEST_ASSERT_EQUAL(RenderFramePrimaryKind::IDLE, runtime.display.lastRenderFrame.primaryKind);
}

void test_delayed_completed_encounter_cannot_renew_expired_persistence() {
    DisplayRuntime runtime;
    runtime.settings.mutableSettings().slot0AlertPersist = 3;
    runtime.alert(10000);
    runtime.clear(10100);
    runtime.present(13100);
    TEST_ASSERT_EQUAL(RenderFramePrimaryKind::IDLE, runtime.display.lastRenderFrame.primaryKind);
    TEST_ASSERT_FALSE(runtime.persistence.getPersistedAlert().isValid);
}

void test_completed_encounter_timestamp_wrap_and_zero_keep_original_expiry() {
    for (uint32_t clearedAt : {uint32_t{0}, UINT32_MAX - 999u}) {
        DisplayRuntime runtime;
        runtime.settings.mutableSettings().slot0AlertPersist = 3;
        runtime.alert(clearedAt - 100u);
        runtime.clear(clearedAt);
        runtime.present(clearedAt + 2000u);
        TEST_ASSERT_EQUAL(RenderFramePrimaryKind::V1_PERSISTED, runtime.display.lastRenderFrame.primaryKind);
        runtime.pipeline.refreshBlinkTick(clearedAt + 2999u);
        TEST_ASSERT_EQUAL(RenderFramePrimaryKind::V1_PERSISTED, runtime.display.lastRenderFrame.primaryKind);
        runtime.pipeline.refreshBlinkTick(clearedAt + 3000u);
        TEST_ASSERT_EQUAL(RenderFramePrimaryKind::IDLE, runtime.display.lastRenderFrame.primaryKind);
    }
}

void test_completed_encounter_does_not_replace_new_live_or_survive_session_reset() {
    DisplayRuntime runtime;
    runtime.settings.mutableSettings().slot0AlertPersist = 3;
    runtime.alert(10000);
    runtime.clear(10100);
    runtime.alert(10200, 35500);
    runtime.present(10200);
    TEST_ASSERT_EQUAL(RenderFramePrimaryKind::V1_LIVE, runtime.display.lastRenderFrame.primaryKind);
    TEST_ASSERT_EQUAL_UINT32(35500, runtime.display.lastRenderFrame.v1Priority.frequency);
    runtime.clear(10300);
    runtime.present(10300);
    TEST_ASSERT_EQUAL(RenderFramePrimaryKind::V1_PERSISTED, runtime.display.lastRenderFrame.primaryKind);
    runtime.queue.openSession(10);
    runtime.parser.resetAlertState(); // Connection owner resets parser session state.
    runtime.admit(10400);
    TEST_ASSERT_EQUAL(RenderFramePrimaryKind::IDLE, runtime.display.lastRenderFrame.primaryKind);
}

void test_slot_switch_cannot_resurrect_unpresented_or_expired_encounter() {
    DisplayRuntime runtime;
    runtime.settings.mutableSettings().slot0AlertPersist = 0;
    runtime.settings.mutableSettings().slot1AlertPersist = 3;
    runtime.alert(10000);
    runtime.clear(10100);
    runtime.present(10100);
    TEST_ASSERT_EQUAL(RenderFramePrimaryKind::IDLE, runtime.display.lastRenderFrame.primaryKind);
    runtime.settings.settings.activeSlot = 1;
    runtime.admit(10200);
    TEST_ASSERT_EQUAL(RenderFramePrimaryKind::IDLE, runtime.display.lastRenderFrame.primaryKind);
}

void test_batched_display_laser_clear_retains_laser_without_radar_rows() {
    DisplayRuntime runtime;
    runtime.settings.mutableSettings().slot0AlertPersist = 3;
    runtime.enqueue(PACKET_ID_DISPLAY_DATA, {0x49, 0, 0xFF, 0x21, 0, 0x0C, 0, 0x62}, 10000);
    runtime.enqueue(PACKET_ID_DISPLAY_DATA, {0x3F, 0, 0, 0, 0, 0x0C, 0, 0x62}, 10100);
    runtime.present(10100);
    TEST_ASSERT_EQUAL(RenderFramePrimaryKind::V1_PERSISTED, runtime.display.lastRenderFrame.primaryKind);
    TEST_ASSERT_EQUAL(BAND_LASER, runtime.display.lastRenderFrame.v1Priority.band);
}

void test_conflicting_display_clears_both_rows_and_hold_but_later_laser_can_persist() {
    DisplayRuntime runtime;
    runtime.settings.mutableSettings().slot0AlertPersist = 3;
    runtime.alert(10000, 34700, true);
    runtime.present(10000);
    const auto& frame = runtime.display.lastRenderFrame;
    TEST_ASSERT_EQUAL_INT(1, frame.cardCount);
    // The K lamp is compatible with the old secondary, but it does not
    // establish that row's identity as the new primary.
    runtime.enqueue(PACKET_ID_DISPLAY_DATA, {0x06, 0x06, 7, 0x84, 0x84, 0x0C, 4, 0x62}, 12000);
    runtime.present(12000);
    TEST_ASSERT_EQUAL(RenderFramePrimaryKind::V1_DISPLAY_RADAR, frame.primaryKind);
    TEST_ASSERT_EQUAL_INT(0, frame.cardCount);
    TEST_ASSERT_FALSE(frame.v1Priority.isValid);
    TEST_ASSERT_EQUAL_INT(2, runtime.parser.getAlertCount());
    runtime.enqueue(PACKET_ID_DISPLAY_DATA, {0x77, 0x77, 0, 0, 0, 0x0C, 4, 0x62}, 12100);
    runtime.present(12100);
    TEST_ASSERT_EQUAL(RenderFramePrimaryKind::IDLE, frame.primaryKind);
    runtime.enqueue(PACKET_ID_DISPLAY_DATA, {0x06, 0x06, 7, 0x81, 0x81, 0x0C, 4, 0x62}, 12200);
    runtime.present(12200);
    TEST_ASSERT_EQUAL(RenderFramePrimaryKind::V1_LIVE, frame.primaryKind);
    TEST_ASSERT_EQUAL(BAND_LASER, frame.v1Priority.band);
    TEST_ASSERT_EQUAL_INT(0, frame.cardCount);
    runtime.enqueue(PACKET_ID_DISPLAY_DATA, {0x77, 0x77, 0, 0, 0, 0x0C, 4, 0x62}, 12300);
    runtime.present(12300);
    TEST_ASSERT_EQUAL(RenderFramePrimaryKind::V1_PERSISTED, frame.primaryKind);
    TEST_ASSERT_EQUAL(BAND_LASER, frame.v1Priority.band);
    runtime.admit(15300);
    TEST_ASSERT_EQUAL(RenderFramePrimaryKind::IDLE, frame.primaryKind);
}

void test_coalesced_disjoint_display_and_table_clear_discard_old_hold() {
    DisplayRuntime runtime;
    runtime.settings.mutableSettings().slot0AlertPersist = 3;
    runtime.alert(10000);
    runtime.present(10000);
    runtime.enqueue(PACKET_ID_DISPLAY_DATA, {0x06, 0x06, 7, 0x84, 0x84, 0x0C, 4, 0x62}, 12000);
    runtime.clear(12100);
    runtime.present(12200);
    TEST_ASSERT_EQUAL(RenderFramePrimaryKind::IDLE, runtime.display.lastRenderFrame.primaryKind);
    TEST_ASSERT_FALSE(runtime.persistence.getPersistedAlert().isValid);
}

void test_same_slot_hold_duration_change_reschedules_from_original_clear() {
    for (uint8_t seconds : {1, 5}) {
        DisplayRuntime runtime;
        runtime.settings.mutableSettings().slot0AlertPersist = 3;
        runtime.alert(10000);
        runtime.clear(10100);
        runtime.present(10100);
        runtime.settings.mutableSettings().slot0AlertPersist = seconds;
        runtime.admit(10500);
        const uint32_t expiry = 10100u + seconds * 1000u;
        TEST_ASSERT_FALSE(runtime.pipeline.v1PresentationRefreshDue(expiry - 1));
        TEST_ASSERT_TRUE(runtime.pipeline.v1PresentationRefreshDue(expiry));
        runtime.pipeline.refreshBlinkTick(expiry);
        TEST_ASSERT_EQUAL(RenderFramePrimaryKind::IDLE, runtime.display.lastRenderFrame.primaryKind);
        TEST_ASSERT_FALSE(runtime.pipeline.v1PresentationRefreshDue(expiry + 1));
    }
}

// Place the rear lamp update before, during or after a split alert table.
// The first fragment owns its order, including at the same millisecond.
enum class LampOrder { BeforeHead, BetweenFragments, AfterTail };

static void checkLampOrder(bool clear, LampOrder order, uint8_t lampBand, uint32_t offsetMs,
                           bool seedAlert = true, bool wrap = false) {
    DisplayRuntime r;
    r.settings.mutableSettings().slot0AlertPersist = 0;
    const auto& frame = r.display.lastRenderFrame;
    if (wrap) r.ingressSequence = UINT32_MAX - (seedAlert ? 2 : 1);
    if (seedAlert) {
        r.alert(9900);
        r.present(9900);
        TEST_ASSERT_EQUAL(RenderFramePrimaryKind::V1_LIVE, frame.primaryKind);
    }
    const auto priorLifetime = r.parser.manualMuteLifetime();
    auto rearLamp = [&](uint32_t now) {
        if (r.ingressSequence == UINT32_MAX) r.ingressSequence = 0;
        const uint8_t image = 0x80 | lampBand;
        r.enqueue(PACKET_ID_DISPLAY_DATA, {0x06, 0x06, 7, image, image, 0x0C, 4, 0x62}, now);
        r.present(now);
        TEST_ASSERT_TRUE(r.parser.hasDisplayRadar());
        TEST_ASSERT_TRUE(r.parser.hasManualMuteTarget());
    };

    std::vector<uint8_t> table{0xAA, 0xD8, 0xEA, PACKET_ID_ALERT_DATA, 8};
    std::vector<uint8_t> detail{0x11, 0x87, 0x8C, 0xAC, 0, 0x22, 0x80}; // Ka 34.700
    if (clear) detail.assign(7, 0);
    table.insert(table.end(), detail.begin(), detail.end());
    uint8_t sum = 0;
    for (uint8_t b : table) sum += b;
    table.push_back(sum);
    table.push_back(0xAB);
    auto chunk = [&](uint8_t id, size_t start, uint32_t now) {
        std::vector<uint8_t> data{id};
        data.insert(data.end(), table.begin() + start, table.begin() + start + 7);
        TEST_ASSERT_TRUE(r.queue.tryOnNotify(data.data(), data.size(), 0xB4E0, r.generation,
                                             now, ++r.ingressSequence));
        mockMillis = now;
        r.queue.process();
    };

    if (order == LampOrder::BeforeHead) rearLamp(10000);
    chunk(0x12, 0, 10000);
    TEST_ASSERT_FALSE(r.queue.consumeParsedFlag());
    if (order == LampOrder::BetweenFragments) rearLamp(10000 + offsetMs);
    const auto beforeTailLifetime = r.parser.manualMuteLifetime();
    chunk(0x22, 7, 10005);
    TEST_ASSERT_TRUE(r.queue.consumeParsedFlag());
    r.admit(10005);
    if (order == LampOrder::AfterTail) rearLamp(10006);
    TEST_ASSERT_EQUAL_UINT32(0, HealthCounters::inputDrops());
    TEST_ASSERT_EQUAL_UINT32(clear ? 0 : 1, r.parser.getAlertCount());

    if (order == LampOrder::BeforeHead && clear) {
        TEST_ASSERT_EQUAL(RenderFramePrimaryKind::IDLE, frame.primaryKind);
        TEST_ASSERT_FALSE(r.parser.hasManualMuteTarget());
        TEST_ASSERT_FALSE(r.parser.hasDisplayRadar());
        return;
    }
    TEST_ASSERT_TRUE(r.parser.hasManualMuteTarget());
    TEST_ASSERT_EQUAL(DIR_REAR, frame.primaryState.arrows);
    if (!clear && (order == LampOrder::BeforeHead || lampBand == BAND_KA)) {
        TEST_ASSERT_EQUAL(RenderFramePrimaryKind::V1_LIVE, frame.primaryKind);
        TEST_ASSERT_EQUAL_UINT32(34700, frame.v1Priority.frequency);
    } else {
        TEST_ASSERT_EQUAL(RenderFramePrimaryKind::V1_DISPLAY_RADAR, frame.primaryKind);
        TEST_ASSERT_FALSE(frame.v1Priority.isValid);
    }
    if (clear && seedAlert) TEST_ASSERT_NOT_EQUAL(priorLifetime, r.parser.manualMuteLifetime());
    if (clear && !seedAlert && order == LampOrder::BetweenFragments)
        TEST_ASSERT_EQUAL_UINT32(beforeTailLifetime, r.parser.manualMuteLifetime());
}

void test_split_clear_preserves_a_newer_radar_lamp_and_retires_the_old_tap() {
    for (uint8_t band : {BAND_K, BAND_KA}) {
        checkLampOrder(true, LampOrder::BetweenFragments, band, 1);
        checkLampOrder(true, LampOrder::BetweenFragments, band, 0);
        checkLampOrder(true, LampOrder::BetweenFragments, band, 0, true, true);
        checkLampOrder(true, LampOrder::AfterTail, band, 0);
    }
}

void test_split_clear_keeps_a_target_first_acquired_after_the_clear() {
    checkLampOrder(true, LampOrder::BetweenFragments, BAND_K, 1, false);
}

void test_split_ka_respects_newer_disjoint_lamp_even_with_equal_timestamps() {
    checkLampOrder(false, LampOrder::BetweenFragments, BAND_K, 1, false);
    checkLampOrder(false, LampOrder::BetweenFragments, BAND_K, 0, false);
    checkLampOrder(false, LampOrder::BetweenFragments, BAND_K, 0, false, true);
    checkLampOrder(false, LampOrder::BetweenFragments, BAND_KA, 0, false);
    checkLampOrder(false, LampOrder::AfterTail, BAND_K, 0, false);
}

void test_newer_clear_or_detail_still_supersedes_older_lamp_at_equal_timestamps() {
    for (uint8_t band : {BAND_K, BAND_KA}) {
        checkLampOrder(true, LampOrder::BeforeHead, band, 0);
        checkLampOrder(false, LampOrder::BeforeHead, band, 0, false);
    }
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_split_clear_preserves_a_newer_radar_lamp_and_retires_the_old_tap);
    RUN_TEST(test_split_clear_keeps_a_target_first_acquired_after_the_clear);
    RUN_TEST(test_split_ka_respects_newer_disjoint_lamp_even_with_equal_timestamps);
    RUN_TEST(test_newer_clear_or_detail_still_supersedes_older_lamp_at_equal_timestamps);
    RUN_TEST(test_same_slot_hold_duration_change_reschedules_from_original_clear);
    RUN_TEST(test_conflicting_display_clears_both_rows_and_hold_but_later_laser_can_persist);
    RUN_TEST(test_coalesced_disjoint_display_and_table_clear_discard_old_hold);
    RUN_TEST(test_batched_completed_encounter_retains_priority_until_original_expiry);
    RUN_TEST(test_delayed_completed_encounter_cannot_renew_expired_persistence);
    RUN_TEST(test_completed_encounter_timestamp_wrap_and_zero_keep_original_expiry);
    RUN_TEST(test_completed_encounter_does_not_replace_new_live_or_survive_session_reset);
    RUN_TEST(test_slot_switch_cannot_resurrect_unpresented_or_expired_encounter);
    RUN_TEST(test_batched_display_laser_clear_retains_laser_without_radar_rows);
    return UNITY_END();
}
