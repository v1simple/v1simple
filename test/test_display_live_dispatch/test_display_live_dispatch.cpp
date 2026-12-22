// Live-frame integration: real frame dispatch, counter, cards, bands, bars and
// arrows. Unchanged frequency/status peripherals are inert test dependencies;
// the physical panel boundary records full versus regional transfer requests.
#define DISPLAY_WAVESHARE_349 1

#include <unity.h>
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>
#include "../mocks/display_driver.h"
#include "../mocks/Arduino.h"
#include "../mocks/settings.h"
#include "../mocks/runtime_presentation_source.h"
#include "../../src/packet_parser.h"
#include "../../src/modules/display/display_pipeline_module.h"
#include "../support/display_pipeline_fixture.h"
#include "../mocks/battery_manager.h"

unsigned long mockMillis = 0;
unsigned long mockMicros = 0;
SerialClass Serial;

// display_update also contains resting-mode code. Keep its disconnected
// peripherals inert without importing the WiFi runtime into this display test.
#define WIFI_MANAGER_H
class WiFiManager {
  public:
    bool isWifiServiceActive() const { return false; }
    bool isConnected() const { return false; }
    bool isReconnectGaveUp() const { return false; }
};
#include "../../src/modules/gps/gps_runtime_module.h"
GpsRuntimeStatus GpsRuntimeModule::snapshot(uint32_t) const { return {}; }

#include "../../src/display.h"

V1Display* g_displayInstance = nullptr;
SettingsManager settings;
std::vector<DisplayLayout::DisplayRect> regionalTransfers;
uint32_t lastFrequencyMHz = 0;
Band lastFrequencyBand = BAND_NONE;
uint8_t lastFrequencyPhotoType = 0;
unsigned frequencyDrawCalls = 0;
unsigned volumeWarningDrawCalls = 0;

class RecordingCanvas : public Arduino_Canvas {
  public:
    RecordingCanvas() : Arduino_Canvas(SCREEN_WIDTH, SCREEN_HEIGHT, nullptr) {}
    struct TextCall { std::string text; uint16_t color; };
    struct BitmapCall {
        int16_t x;
        int16_t y;
        int16_t w;
        int16_t h;
        uint16_t color;
        const uint8_t* bitmap;
    };
    struct FlushSnapshot {
        std::vector<FillRectCall> rectangles;
        std::vector<FillTriangleCall> triangles;
        std::vector<TextCall> text;
        std::vector<BitmapCall> bitmaps;
    };
    std::vector<std::string> printed;
    std::vector<TextCall> textCalls;
    std::vector<BitmapCall> bitmapCalls;
    std::vector<FlushSnapshot> flushSnapshots;
    uint16_t textColor = TFT_WHITE;
    void setTextColor(uint16_t color) override { textColor = color; }
    void setTextColor(uint16_t color, uint16_t) override { textColor = color; }
    void print(const char* text) override {
        printed.emplace_back(text);
        textCalls.push_back({text, textColor});
    }
    void drawBitmap(int16_t x, int16_t y, const uint8_t* bitmap, int16_t w, int16_t h,
                    uint16_t color) override {
        bitmapCalls.push_back({x, y, w, h, color, bitmap});
    }
    void flush() override {
        // These are actual source paint requests at dispatch time. The mock
        // does not rasterize glyphs/triangles or model panel scan and response.
        flushSnapshots.push_back({fillRectCalls, fillTriangleCalls, textCalls, bitmapCalls});
        Arduino_Canvas::flush();
    }
};

V1Display::V1Display() {
    currentPalette_ = ColorThemes::STANDARD();
    currentPalette_.colorMuted = settings.get().colorMuted;
    currentPalette_.colorPersisted = settings.get().colorPersisted;
    g_displayInstance = this;
}
V1Display::~V1Display() = default;
void V1Display::flushRegion(int16_t x, int16_t y, int16_t w, int16_t h) {
    regionalTransfers.push_back({x, y, w, h});
}
void V1Display::drawBaseFrame(const ResolvedPaintStatus& paint) {
    tft_->fillScreen(TFT_BLACK);
    elementCaches_.invalidateAll();
}
void V1Display::drawFrequency(const ResolvedPaintStatus& paint, uint32_t frequency, Band band, bool, uint8_t photoType) {
    ++frequencyDrawCalls;
    lastFrequencyMHz = frequency;
    lastFrequencyBand = band;
    lastFrequencyPhotoType = photoType;
}
void V1Display::drawVolumeZeroWarning(const ResolvedPaintStatus& paint) { ++volumeWarningDrawCalls; }
void V1Display::drawVolumeIndicator(const ResolvedPaintStatus& paint, uint8_t, uint8_t) {}
void V1Display::drawRssiIndicator(const ResolvedPaintStatus& paint, int) {}
void V1Display::drawWiFiIndicator(const ResolvedPaintStatus& paint) {}
void V1Display::drawBatteryIndicator(const ResolvedPaintStatus& paint) {}
void V1Display::drawBLEProxyIndicator(const ResolvedPaintStatus& paint) {}
void V1Display::drawObdIndicator(const ResolvedPaintStatus& paint) {}
void V1Display::drawGpsIndicator(const ResolvedPaintStatus& paint) { dirty_.gpsIndicator = false; }
void V1Display::drawAlpIndicator(const ResolvedPaintStatus& paint) {}
void V1Display::drawProfileIndicator(const ResolvedPaintStatus&) {}
static int stealthDrawCalls = 0;
void V1Display::showStealth(const ResolvedPaintStatus& paint, float, bool) {
    ++stealthDrawCalls;
    currentScreen_ = ScreenMode::Stealth;
}
void V1Display::showScanning(const DisplayPaintContext&, bool) {}
bool V1Display::refreshBleIndicator(const DisplayPaintContext&) { return false; }
void V1Display::setProfileIndicatorSlot(int slot, uint32_t at) {
    if (slot != lastProfileSlot_) { lastProfileSlot_ = slot; profileChangedTime_ = at; }
    currentProfileSlot_ = slot;
}
void V1Display::forceNextRedraw() { dirty_.resetTracking = true; }
const char* V1Display::bandToString(Band band) {
    switch (band) {
    case BAND_KA: return "Ka";
    case BAND_K: return "K";
    case BAND_KU: return "Ku";
    case BAND_X: return "X";
    default: return "";
    }
}
uint16_t V1Display::getBandColor(const ResolvedPaintStatus& paint, Band band) {
    const auto& s = settings.get();
    switch (band) {
    case BAND_KA: return s.colorBandKa;
    case BAND_K: return s.colorBandK;
    case BAND_KU: return s.colorBandK;
    case BAND_X: return s.colorBandX;
    default: return currentPalette_.text;
    }
}
bool DisplayFontManager::getTopCounterBounds(char, bool, int& xMin, int& xMax) {
    xMin = 0;
    xMax = 20;
    return true;
}

#include "../support/presentation_inputs_fixture.h"
#include "../../src/modules/alp/alp_runtime_module.cpp"
#include "../../src/modules/display/display_presentation.cpp"
#include "../../src/modules/display/display_top_counter.cpp"
#include "../../src/modules/display/display_cards.cpp"
#include "../../src/modules/display/display_bands.cpp"
#include "../../src/modules/display/display_arrow.cpp"
#include "../../src/modules/display/display_update.cpp"
#include "../../src/packet_parser.cpp"
#include "../../src/packet_parser_alerts.cpp"
#include "../../include/display_mode.h"
#include "../mocks/ble_client.h"
#include "../../src/modules/alert_persistence/alert_persistence_module.h"
#include "../../src/modules/speed/speed_source_selector.h"
#include "../../src/modules/speed_mute/speed_mute_module.h"
#include "../../src/modules/volume_fade/volume_fade_module.h"
#include "../../src/modules/display/display_preview_module.h"
#include "../../src/modules/display/display_restore_module.h"
#include "../../src/modules/display/render_frame_composer.h"
#define V1_INCLUDE_DISPLAY_PREVIEW_MODULE_IMPL
#include "../../src/modules/display/display_preview_module.cpp"
#include "../../src/modules/display/display_restore_module.cpp"
#include "../../src/modules/display/display_orchestration_module.cpp"
#include "../mocks/modules/power/power_module.h"
#include "../../src/modules/ble/ble_queue_module.cpp"

V1Display display;

namespace {
RecordingCanvas* canvas() { return static_cast<RecordingCanvas*>(display.testCanvas()); }

void clearObservations() {
    canvas()->resetCounters();
    canvas()->printed.clear();
    canvas()->textCalls.clear();
    canvas()->bitmapCalls.clear();
    canvas()->flushSnapshots.clear();
    regionalTransfers.clear();
    display.ut_fontMgr().segment7.resetRecordedCalls();
    lastFrequencyMHz = 0;
    lastFrequencyBand = BAND_NONE;
    lastFrequencyPhotoType = 0;
    frequencyDrawCalls = volumeWarningDrawCalls = 0;
}

DisplayState stateFor(const AlertData& primary, char counter, uint8_t mainBars) {
    DisplayState state;
    state.activeBands = primary.band;
    state.arrows = primary.direction;
    state.priorityArrow = primary.direction;
    state.signalBars = mainBars;
    state.bogeyCounterChar = state.bogeyCounterChar2 = counter;
    state.bogeyCounterByte = state.bogeyCounterByte2 = counter == '1' ? 0x06 : 0x5b;
    return state;
}

void showLive(const AlertData& primary, const AlertData* secondary, uint8_t mainBars) {
    RenderFrame frame;
    frame.primaryKind = RenderFramePrimaryKind::V1_LIVE;
    frame.v1Priority = primary;
    frame.primaryState = stateFor(primary, secondary ? '2' : '1', mainBars);
    if (secondary) {
        frame.cardCount = 1;
        frame.cards[0].v1Alert = *secondary;
    }
    display.renderFrame(frame, testDisplayInputs(settings).context());
}

void showLiveState(const AlertData& priority, const DisplayState& state) {
    RenderFrame frame;
    frame.primaryKind = RenderFramePrimaryKind::V1_LIVE;
    frame.v1Priority = priority;
    frame.primaryState = state;
    display.renderFrame(frame, testDisplayInputs(settings).context());
}
void showPersistedState(const AlertData& priority, const DisplayState& state) {
    RenderFrame frame;
    frame.primaryKind = RenderFramePrimaryKind::V1_PERSISTED;
    frame.v1Priority = priority;
    frame.primaryState = state;
    display.renderFrame(frame, testDisplayInputs(settings).context());
}

AlertData radarAlertFromSpecFields(uint8_t directionBits) {
    // ESP Spec alert row: index/count, frequency MSB/LSB, front/rear RSSI,
    // band+direction, aux0. This is a priority K alert at 24.150 GHz.
    std::vector<uint8_t> packet = {
        0xAA, 0xD8, 0xEA, 0x43, 8, 0x11, 0x5E, 0x56,
        0xA0, 0x00, static_cast<uint8_t>(0x04 | directionBits), 0x80};
    uint8_t checksum = 0;
    for (uint8_t byte : packet) {
        checksum = static_cast<uint8_t>(checksum + byte);
    }
    packet.push_back(checksum);
    packet.push_back(0xAB);

    PacketParser parser;
    TEST_ASSERT_TRUE(parser.parse(packet.data(), packet.size(), mockMillis));
    TEST_ASSERT_EQUAL_UINT(1, parser.getAlertCount());
    return parser.getPriorityAlert();
}

void assertXPaintAndSafeDispatch(const AlertData& primary, uint8_t mainBars) {
    const AlertData x = AlertData::create(BAND_X, DIR_REAR, 0, 2, 10525, true, false);
    clearObservations();
    mockMillis += 333;
    showLive(primary, &x, mainBars);

    // Establish the literal paint request before asserting panel dispatch.
    TEST_ASSERT_EQUAL_STRING("2", display.ut_elementCaches().topCounter.lastText);
    TEST_ASSERT_EQUAL_STRING("2", display.ut_fontMgr().segment7.lastPrinted);
    TEST_ASSERT_EQUAL_INT(1, display.ut_fontMgr().segment7.printfCount);
    TEST_ASSERT_EQUAL_INT(BAND_X, display.ut_elementCaches().cards.lastDrawnPositions[0].band);
    TEST_ASSERT_EQUAL_UINT32(10525, display.ut_elementCaches().cards.lastDrawnPositions[0].frequency);
    TEST_ASSERT_FALSE(display.ut_elementCaches().cards.lastDrawnPositions[0].isGraced);
    TEST_ASSERT_TRUE(std::find(canvas()->printed.begin(), canvas()->printed.end(), "X") != canvas()->printed.end());
    TEST_ASSERT_TRUE(std::find(canvas()->printed.begin(), canvas()->printed.end(), "10.525") != canvas()->printed.end());
    TEST_ASSERT_EQUAL_UINT(1, canvas()->fillRoundRectCalls.size());
    const int changedFullTransfers = canvas()->getFlushCount();
    const auto changedRegions = regionalTransfers;

    clearObservations();
    mockMillis += 333;
    showLive(primary, &x, mainBars);
    TEST_ASSERT_EQUAL_INT(0, canvas()->getFlushCount());
    TEST_ASSERT_TRUE(regionalTransfers.empty());
    TEST_ASSERT_EQUAL_INT(0, display.ut_fontMgr().segment7.printfCount);
    TEST_ASSERT_TRUE(canvas()->fillRoundRectCalls.empty());
    TEST_ASSERT_EQUAL_INT_MESSAGE(1, changedFullTransfers,
        "new live counter/card pixels must use the full-canvas panel transfer");
    TEST_ASSERT_TRUE(changedRegions.empty());
}

void assertPriorityArrowPresentation(bool priorityOnly, Direction transmittedArrows,
                                     Direction priorityArrow, Direction expectedArrows) {
    // Select a nondefault slot with an opposing inactive-slot policy. The main
    // display must follow the user's active slot while retaining the rear X card.
    settings.mutableSettings().activeSlot = 1;
    settings.mutableSettings().slot0PriorityArrow = !priorityOnly;
    settings.mutableSettings().slot1PriorityArrow = priorityOnly;
    RenderFrame frame;
    frame.primaryKind = RenderFramePrimaryKind::V1_LIVE;
    frame.v1Priority = AlertData::create(BAND_K, DIR_FRONT, 4, 0, 24150, true, true);
    frame.primaryState = stateFor(frame.v1Priority, '2', 4);
    frame.primaryState.arrows = transmittedArrows;
    frame.primaryState.priorityArrow = priorityArrow;
    frame.cardCount = 1;
    frame.cards[0].v1Alert = AlertData::create(BAND_X, DIR_REAR, 0, 2, 10525, true, false);
    display.renderFrame(frame, testDisplayInputs(settings).context());

    TEST_ASSERT_EQUAL_UINT(1, canvas()->flushSnapshots.size());
    TEST_ASSERT_TRUE(regionalTransfers.empty());
    const auto& sent = canvas()->flushSnapshots.front();
    // The main cluster is painted before the card's own direction symbol.
    TEST_ASSERT_TRUE(sent.triangles.size() >= 4);
    TEST_ASSERT_TRUE(sent.triangles[0].y0 < sent.triangles[0].y1);
    TEST_ASSERT_TRUE(sent.triangles[1].x0 < sent.triangles[1].x1);
    TEST_ASSERT_TRUE(sent.triangles[2].x0 > sent.triangles[2].x1);
    TEST_ASSERT_TRUE(sent.triangles[3].y0 > sent.triangles[3].y1);
    TEST_ASSERT_EQUAL_HEX16((expectedArrows & DIR_FRONT) ? settings.get().colorArrowFront : TFT_DARKGREY,
                           sent.triangles[0].color);
    TEST_ASSERT_EQUAL_HEX16((expectedArrows & DIR_SIDE) ? settings.get().colorArrowSide : TFT_DARKGREY,
                           sent.triangles[1].color);
    TEST_ASSERT_EQUAL_HEX16((expectedArrows & DIR_SIDE) ? settings.get().colorArrowSide : TFT_DARKGREY,
                           sent.triangles[2].color);
    TEST_ASSERT_EQUAL_HEX16((expectedArrows & DIR_REAR) ? settings.get().colorArrowRear : TFT_DARKGREY,
                           sent.triangles[3].color);
    TEST_ASSERT_EQUAL_INT(1, display.ut_elementCaches().cards.lastDrawnCount);
    const auto& card = display.ut_elementCaches().cards.lastDrawnPositions[0];
    TEST_ASSERT_EQUAL_INT(BAND_X, card.band);
    TEST_ASSERT_EQUAL_UINT32(10525, card.frequency);
    TEST_ASSERT_EQUAL_INT(DIR_REAR, card.direction);
    TEST_ASSERT_FALSE(card.isGraced);
    TEST_ASSERT_TRUE(std::find(canvas()->printed.begin(), canvas()->printed.end(), "10.525") != canvas()->printed.end());
}
} // namespace

void setUp() {
    mockMillis = mockMicros = 1000;
    settings = SettingsManager{};
    stealthDrawCalls = 0;
    settings.mutableSettings().slot0AlertPersist = 2;
    display.~V1Display();
    new (&display) V1Display();
    display.setTestCanvas(new RecordingCanvas());
    display.ut_fontMgr().segment7Ready = true;
    clearObservations();
}
void tearDown() {}

void test_event0007_new_x_with_unchanged_ka_primary_paints_and_full_flushes() {
    const auto ka = AlertData::create(BAND_KA, DIR_SIDE, 6, 0, 34700, true, true);
    showLive(ka, nullptr, 6);
    TEST_ASSERT_EQUAL_INT(1, canvas()->getFlushCount());
    assertXPaintAndSafeDispatch(ka, 6);
}

void test_event0010_new_x_with_unchanged_k_primary_paints_and_full_flushes() {
    const auto ka = AlertData::create(BAND_KA, DIR_SIDE, 6, 0, 34700, true, true);
    const auto k = AlertData::create(BAND_K, DIR_FRONT, 4, 0, 24150, true, true);
    mockMillis = 43000;
    showLive(ka, nullptr, 6);
    mockMillis += 333;
    showLive(k, nullptr, 4);
    TEST_ASSERT_EQUAL_INT(BAND_KA, display.ut_elementCaches().cards.lastDrawnPositions[0].band);
    TEST_ASSERT_TRUE(display.ut_elementCaches().cards.lastDrawnPositions[0].isGraced);

    // The previous Ka must leave the framebuffer after the configured two
    // seconds while K remains live. Its absent cache state alone cannot prove
    // that the physical panel received the removal.
    clearObservations();
    mockMillis += 2333;
    showLive(k, nullptr, 4);
    TEST_ASSERT_EQUAL_INT(BAND_NONE, display.ut_elementCaches().cards.lastDrawnPositions[0].band);
    TEST_ASSERT_EQUAL_INT(0, display.ut_elementCaches().cards.lastDrawnCount);
    TEST_ASSERT_FALSE(canvas()->fillRectCalls.empty());
    TEST_ASSERT_EQUAL_INT(1, canvas()->getFlushCount());
    TEST_ASSERT_TRUE(regionalTransfers.empty());
    mockMillis = 51000;
    assertXPaintAndSafeDispatch(k, 4);
}

void test_live_counter_only_change_full_flushes_then_cache_hit_skips() {
    const auto ka = AlertData::create(BAND_KA, DIR_SIDE, 6, 0, 34700, true, true);
    showLiveState(ka, stateFor(ka, '1', 6));
    clearObservations();
    showLiveState(ka, stateFor(ka, '2', 6));
    TEST_ASSERT_EQUAL_STRING("2", display.ut_fontMgr().segment7.lastPrinted);
    TEST_ASSERT_EQUAL_INT(1, canvas()->getFlushCount());
    TEST_ASSERT_TRUE(regionalTransfers.empty());
    clearObservations();
    showLiveState(ka, stateFor(ka, '2', 6));
    TEST_ASSERT_EQUAL_INT(0, canvas()->getFlushCount());
    TEST_ASSERT_TRUE(regionalTransfers.empty());
}

void test_live_pending_draw_full_flushes_even_when_frame_itself_is_unchanged() {
    const auto ka = AlertData::create(BAND_KA, DIR_SIDE, 6, 0, 34700, true, true);
    showLiveState(ka, stateFor(ka, '1', 6));
    clearObservations();
    display.ut_drawTopCounterPair(testDisplayInputs(settings).context(), '2', false, false);
    TEST_ASSERT_FALSE(display.ut_drawnRegionEmpty());
    showLiveState(ka, stateFor(ka, '2', 6));
    TEST_ASSERT_EQUAL_INT(1, canvas()->getFlushCount());
    TEST_ASSERT_TRUE(regionalTransfers.empty());
    TEST_ASSERT_TRUE(display.ut_drawnRegionEmpty());
}

void test_live_alp_owns_primary_direction_while_v1_radar_keeps_card_direction_geometry() {
    const AlertData radar = radarAlertFromSpecFields(0x80); // ESP Spec rear direction bit.
    TEST_ASSERT_EQUAL_INT(BAND_K, radar.band);
    TEST_ASSERT_EQUAL_INT(DIR_REAR, radar.direction);

    V1Snapshot v1;
    v1.state = stateFor(radar, '1', 4);
    v1.alerts = &radar;
    v1.alertCount = 1;
    v1.priority = radar;
    v1.hasRenderablePriority = true;

    AlpSnapshot alp;
    alp.ownsLaserDisplay = true;
    alp.event.active = true;
    alp.event.direction = AlpLaserDirection::FRONT;

    const RenderFrame frame = RenderFrameComposer{}.compose(v1, alp);
    TEST_ASSERT_EQUAL(RenderFramePrimaryKind::ALP_LIVE, frame.primaryKind);
    TEST_ASSERT_EQUAL_INT(DIR_FRONT, frame.primaryState.arrows);
    TEST_ASSERT_EQUAL_INT(1, frame.cardCount);
    TEST_ASSERT_EQUAL_INT(DIR_REAR, frame.cards[0].v1Alert.direction);

    display.renderFrame(frame, testDisplayInputs(settings).context());

    TEST_ASSERT_EQUAL_UINT(1, canvas()->flushSnapshots.size());
    const auto& sent = canvas()->flushSnapshots.front();
    TEST_ASSERT_GREATER_OR_EQUAL_UINT(5, sent.triangles.size());

    // The primary arrow cluster is drawn first. Its active direction is ALP front.
    TEST_ASSERT_TRUE(display.ut_elementCaches().arrow.showFront);
    TEST_ASSERT_FALSE(display.ut_elementCaches().arrow.showSide);
    TEST_ASSERT_FALSE(display.ut_elementCaches().arrow.showRear);
    TEST_ASSERT_TRUE(sent.triangles[0].y0 < sent.triangles[0].y1);

    // The V1 radar alert remains visible in card 0 with its own rear geometry.
    const DisplayLayout::DisplayRect card = DisplayLayout::cardRect(0);
    const int16_t arrowX = static_cast<int16_t>(card.x + 18);
    const int16_t arrowCenterY = static_cast<int16_t>(card.y + 18);
    const auto& cardArrow = sent.triangles[4];
    TEST_ASSERT_EQUAL_INT16(arrowX, cardArrow.x0);
    TEST_ASSERT_EQUAL_INT16(arrowCenterY + 7, cardArrow.y0);
    TEST_ASSERT_EQUAL_INT16(arrowX - 6, cardArrow.x1);
    TEST_ASSERT_EQUAL_INT16(arrowCenterY - 5, cardArrow.y1);
    TEST_ASSERT_EQUAL_INT16(arrowX + 6, cardArrow.x2);
    TEST_ASSERT_EQUAL_INT16(arrowCenterY - 5, cardArrow.y2);
    TEST_ASSERT_EQUAL_INT(1, display.ut_elementCaches().cards.lastDrawnCount);
    TEST_ASSERT_EQUAL_INT(DIR_REAR, display.ut_elementCaches().cards.lastDrawnPositions[0].direction);
}

// Ordinary replay transitions that briefly showed FRONT+SIDE and Ka+X in
// recorded acquisition images. They have no configured alert persistence.
// The claim here stops at the complete source paint/flush boundary; it does
// not attribute mixed optical observations to firmware, panel or camera.
void test_front_to_side_replaces_outgoing_active_paint_before_full_flush() {
    settings.mutableSettings().slot0AlertPersist = 0;
    const auto front = AlertData::create(BAND_K, DIR_FRONT, 3, 0, 24150, true, true);
    const auto side = AlertData::create(BAND_K, DIR_SIDE, 3, 0, 24150, true, true);
    showLive(front, nullptr, 4);
    clearObservations();
    showLive(side, nullptr, 4);

    TEST_ASSERT_EQUAL_UINT(1, canvas()->flushSnapshots.size());
    TEST_ASSERT_EQUAL_INT(1, canvas()->getFlushCount());
    TEST_ASSERT_TRUE(regionalTransfers.empty());
    const auto& sent = canvas()->flushSnapshots.front();
    // Front triangle, left/right side heads, rear triangle. Assert geometry as
    // well as order so a missing or extra direction cannot satisfy the colors.
    TEST_ASSERT_EQUAL_UINT(4, sent.triangles.size());
    const auto& frontPaint = sent.triangles[0];
    const auto& leftPaint = sent.triangles[1];
    const auto& rightPaint = sent.triangles[2];
    const auto& rearPaint = sent.triangles[3];
    TEST_ASSERT_TRUE(frontPaint.y0 < frontPaint.y1 && frontPaint.y1 == frontPaint.y2);
    TEST_ASSERT_TRUE(leftPaint.x0 < leftPaint.x1 && leftPaint.x1 == leftPaint.x2);
    TEST_ASSERT_TRUE(rightPaint.x0 > rightPaint.x1 && rightPaint.x1 == rightPaint.x2);
    TEST_ASSERT_TRUE(rearPaint.y0 > rearPaint.y1 && rearPaint.y1 == rearPaint.y2);
    TEST_ASSERT_EQUAL_HEX16(TFT_DARKGREY, frontPaint.color);
    TEST_ASSERT_EQUAL_HEX16(settings.get().colorArrowSide, leftPaint.color);
    TEST_ASSERT_EQUAL_HEX16(settings.get().colorArrowSide, rightPaint.color);
    TEST_ASSERT_EQUAL_HEX16(TFT_DARKGREY, rearPaint.color);
    const bool fullClusterCleared = std::any_of(sent.rectangles.begin(), sent.rectangles.end(),
        [&](const Arduino_Canvas::FillRectCall& r) {
            return r.color == TFT_BLACK &&
                   r.x <= frontPaint.x1 && r.x + r.w > frontPaint.x2 &&
                   r.y <= frontPaint.y0 && r.y + r.h > rearPaint.y0;
        });
    TEST_ASSERT_TRUE_MESSAGE(fullClusterCleared, "the prior active cluster must be cleared before dispatch");
    TEST_ASSERT_FALSE(display.ut_elementCaches().arrow.showFront);
    TEST_ASSERT_TRUE(display.ut_elementCaches().arrow.showSide);
    TEST_ASSERT_FALSE(display.ut_elementCaches().arrow.showRear);

    clearObservations();
    showLive(side, nullptr, 4);
    TEST_ASSERT_TRUE(canvas()->fillTriangleCalls.empty());
    TEST_ASSERT_TRUE(canvas()->flushSnapshots.empty());
    TEST_ASSERT_TRUE(regionalTransfers.empty());
}

void test_ka_to_x_replaces_outgoing_active_band_before_full_flush() {
    settings.mutableSettings().slot0AlertPersist = 0;
    const auto ka = AlertData::create(BAND_KA, DIR_SIDE, 4, 0, 34700, true, true);
    const auto x = AlertData::create(BAND_X, DIR_FRONT, 2, 0, 10525, true, true);
    showLive(ka, nullptr, 5);
    clearObservations();
    showLive(x, nullptr, 2);

    TEST_ASSERT_EQUAL_UINT(1, canvas()->flushSnapshots.size());
    TEST_ASSERT_EQUAL_INT(1, canvas()->getFlushCount());
    TEST_ASSERT_TRUE(regionalTransfers.empty());
    const auto& sent = canvas()->flushSnapshots.front();
    unsigned kaPaints = 0;
    unsigned xPaints = 0;
    for (const auto& call : sent.text) {
        if (call.text == "Ka") {
            ++kaPaints;
            TEST_ASSERT_EQUAL_HEX16(TFT_DARKGREY, call.color);
        }
        if (call.text == "X") {
            ++xPaints;
            TEST_ASSERT_EQUAL_HEX16(settings.get().colorBandX, call.color);
        }
    }
    TEST_ASSERT_EQUAL_UINT(1, kaPaints);
    TEST_ASSERT_EQUAL_UINT(1, xPaints);
    TEST_ASSERT_EQUAL_INT(BAND_X, display.ut_elementCaches().bands.lastMask);
    TEST_ASSERT_EQUAL_INT(0, display.ut_elementCaches().cards.lastDrawnCount);

    clearObservations();
    showLive(x, nullptr, 2);
    TEST_ASSERT_TRUE(canvas()->textCalls.empty());
    TEST_ASSERT_TRUE(canvas()->flushSnapshots.empty());
    TEST_ASSERT_TRUE(regionalTransfers.empty());
}

void test_k_primary_keeps_k_label_with_ka_and_ku_cards() {
    RenderFrame frame;
    frame.primaryKind = RenderFramePrimaryKind::V1_LIVE;
    frame.v1Priority = AlertData::create(BAND_K, DIR_FRONT, 4, 0, 24150, true, true);
    frame.primaryState = stateFor(frame.v1Priority, '3', 4);
    frame.primaryState.activeBands = static_cast<uint8_t>(BAND_K | BAND_KA);
    frame.primaryState.hasKuAlert = true;
    frame.cardCount = 2;
    frame.cards[0].v1Alert = AlertData::create(BAND_KA, DIR_SIDE, 5, 0, 34700, true, false);
    frame.cards[1].v1Alert = AlertData::create(BAND_KU, DIR_REAR, 6, 0, 13450, true, false);

    display.renderFrame(frame, testDisplayInputs(settings).context());

    TEST_ASSERT_EQUAL_UINT8_MESSAGE(static_cast<uint8_t>(BAND_K | BAND_KA),
                                    display.ut_elementCaches().bands.lastMask,
                                    "a secondary Ku must not relabel the K primary cell");
    TEST_ASSERT_EQUAL_INT(BAND_KA, display.ut_elementCaches().cards.lastDrawnPositions[0].band);
    TEST_ASSERT_EQUAL_INT(BAND_KU, display.ut_elementCaches().cards.lastDrawnPositions[1].band);
}

void test_ka_primary_keeps_ka_and_k_labels_with_secondary_ku_card() {
    RenderFrame frame;
    frame.primaryKind = RenderFramePrimaryKind::V1_LIVE;
    frame.v1Priority = AlertData::create(BAND_KA, DIR_FRONT, 5, 0, 34700, true, true);
    frame.primaryState = stateFor(frame.v1Priority, '3', 5);
    frame.primaryState.activeBands = static_cast<uint8_t>(BAND_KA | BAND_K);
    frame.primaryState.hasKuAlert = true;
    frame.cardCount = 2;
    frame.cards[0].v1Alert = AlertData::create(BAND_K, DIR_SIDE, 4, 0, 24150, true, false);
    frame.cards[1].v1Alert = AlertData::create(BAND_KU, DIR_REAR, 6, 0, 13450, true, false);

    display.renderFrame(frame, testDisplayInputs(settings).context());

    TEST_ASSERT_EQUAL_UINT8_MESSAGE(static_cast<uint8_t>(BAND_KA | BAND_K),
                                    display.ut_elementCaches().bands.lastMask,
                                    "a secondary Ku must stay in its card when Ka is primary");
    TEST_ASSERT_EQUAL_INT(BAND_K, display.ut_elementCaches().cards.lastDrawnPositions[0].band);
    TEST_ASSERT_EQUAL_INT(BAND_KU, display.ut_elementCaches().cards.lastDrawnPositions[1].band);
}

void test_ku_primary_relabels_shared_k_cell_with_k_and_ka_cards() {
    RenderFrame frame;
    frame.primaryKind = RenderFramePrimaryKind::V1_LIVE;
    frame.v1Priority = AlertData::create(BAND_KU, DIR_FRONT, 6, 0, 13450, true, true);
    frame.primaryState = stateFor(frame.v1Priority, '3', 6);
    // InfDisplayData has only the V1's physical K bit; the alert row identifies Ku.
    frame.primaryState.activeBands = static_cast<uint8_t>(BAND_K | BAND_KA);
    frame.primaryState.hasKuAlert = true;
    frame.cardCount = 2;
    frame.cards[0].v1Alert = AlertData::create(BAND_K, DIR_SIDE, 4, 0, 24150, true, false);
    frame.cards[1].v1Alert = AlertData::create(BAND_KA, DIR_REAR, 5, 0, 34700, true, false);

    display.renderFrame(frame, testDisplayInputs(settings).context());

    TEST_ASSERT_EQUAL_UINT8_MESSAGE(static_cast<uint8_t>(BAND_KA | BAND_K | BAND_KU),
                                    display.ut_elementCaches().bands.lastMask,
                                    "the shared K cell must read Ku when Ku owns the primary alert");
    TEST_ASSERT_EQUAL_INT(BAND_K, display.ut_elementCaches().cards.lastDrawnPositions[0].band);
    TEST_ASSERT_EQUAL_INT(BAND_KA, display.ut_elementCaches().cards.lastDrawnPositions[1].band);
}

void test_secondary_photo_stays_in_its_card_without_recoloring_ka_primary() {
    RenderFrame frame;
    frame.primaryKind = RenderFramePrimaryKind::V1_LIVE;
    frame.v1Priority = AlertData::create(BAND_KA, DIR_FRONT, 5, 0, 34700, true, true);
    frame.primaryState = stateFor(frame.v1Priority, 'P', 5);
    frame.primaryState.activeBands = static_cast<uint8_t>(BAND_KA | BAND_K);
    frame.primaryState.hasPhotoAlert = true;
    frame.cardCount = 1;
    frame.cards[0].v1Alert = AlertData::create(BAND_K, DIR_SIDE, 6, 0, 24125, true, false);
    frame.cards[0].v1Alert.photoType = 1;

    display.renderFrame(frame, testDisplayInputs(settings).context());

    TEST_ASSERT_EQUAL_UINT32(34700, lastFrequencyMHz);
    TEST_ASSERT_EQUAL_INT(BAND_KA, lastFrequencyBand);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, lastFrequencyPhotoType,
                                    "a secondary Photo row must not reclassify the Ka primary frequency");
    const auto& card = display.ut_elementCaches().cards.lastDrawnPositions[0];
    TEST_ASSERT_EQUAL_INT(BAND_K, card.band);
    TEST_ASSERT_EQUAL_UINT8(1, card.photoType);
    bool sawPhotoLabel = false;
    for (const auto& call : canvas()->textCalls) {
        if (call.text == "MRCT" && call.color == settings.get().colorBandPhoto) {
            sawPhotoLabel = true;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(sawPhotoLabel, "the secondary Photo row must own a purple MRCT card");
}

void test_secondary_photo_does_not_reclassify_ordinary_k_priority_from_shared_p_counter() {
    RenderFrame frame;
    frame.primaryKind = RenderFramePrimaryKind::V1_LIVE;
    frame.v1Priority = AlertData::create(BAND_K, DIR_FRONT, 5, 0, 24150, true, true);
    frame.primaryState = stateFor(frame.v1Priority, 'P', 5);
    frame.primaryState.activeBands = BAND_K;
    frame.primaryState.hasPhotoAlert = true;
    frame.cardCount = 1;
    frame.cards[0].v1Alert = AlertData::create(BAND_K, DIR_SIDE, 6, 0, 24125, true, false);
    frame.cards[0].v1Alert.photoType = 1;

    // During connection settling, the pipeline temporarily defers every card.
    display.renderFrame(frame, testDisplayInputs(settings).context(), 0);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, lastFrequencyPhotoType,
                                    "deferring the Photo card must leave the ordinary K priority unchanged");
    display.renderFrame(frame, testDisplayInputs(settings).context());

    TEST_ASSERT_EQUAL_UINT32(24150, lastFrequencyMHz);
    TEST_ASSERT_EQUAL_INT(BAND_K, lastFrequencyBand);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, lastFrequencyPhotoType,
                                    "the shared P counter must not reclassify an ordinary K priority row");
    const auto& card = display.ut_elementCaches().cards.lastDrawnPositions[0];
    TEST_ASSERT_EQUAL_INT(BAND_K, card.band);
    TEST_ASSERT_EQUAL_UINT8(1, card.photoType);
    bool sawPhotoLabel = false;
    for (const auto& call : canvas()->textCalls) {
        if (call.text == "MRCT" && call.color == settings.get().colorBandPhoto) {
            sawPhotoLabel = true;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(sawPhotoLabel, "the secondary Photo row must remain identifiable in its card");

    frame.cardCount = 0;
    frame.primaryState.hasPhotoAlert = false;
    display.renderFrame(frame, testDisplayInputs(settings).context());
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(DisplayVisualContract::PHOTO_TYPE_UNSPECIFIED, lastFrequencyPhotoType,
                                    "a lone K priority still supports the P-counter fallback");
}

void test_photo_priority_owns_primary_color_while_ordinary_alerts_stay_in_cards() {
    RenderFrame frame;
    frame.primaryKind = RenderFramePrimaryKind::V1_LIVE;
    frame.v1Priority = AlertData::create(BAND_K, DIR_FRONT, 6, 0, 24125, true, true);
    frame.v1Priority.photoType = 1;
    frame.primaryState = stateFor(frame.v1Priority, 'P', 6);
    frame.primaryState.activeBands = static_cast<uint8_t>(BAND_K | BAND_KA);
    frame.primaryState.hasPhotoAlert = true;
    frame.cardCount = 2;
    frame.cards[0].v1Alert = AlertData::create(BAND_K, DIR_SIDE, 4, 0, 24150, true, false);
    frame.cards[1].v1Alert = AlertData::create(BAND_KA, DIR_REAR, 5, 0, 34700, true, false);

    display.renderFrame(frame, testDisplayInputs(settings).context());

    TEST_ASSERT_EQUAL_UINT32(24125, lastFrequencyMHz);
    TEST_ASSERT_EQUAL_INT(BAND_K, lastFrequencyBand);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, lastFrequencyPhotoType,
                                    "the priority Photo row must select its subtype presentation");
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(BAND_K | BAND_KA),
                            display.ut_elementCaches().bands.lastMask);
    TEST_ASSERT_EQUAL_UINT8(0, display.ut_elementCaches().cards.lastDrawnPositions[0].photoType);
    TEST_ASSERT_EQUAL_INT(BAND_KA, display.ut_elementCaches().cards.lastDrawnPositions[1].band);
}

void test_non_k_priority_ignores_photo_metadata_in_live_and_persisted_frames() {
    RenderFrame frame;
    frame.v1Priority = AlertData::create(BAND_KA, DIR_FRONT, 5, 0, 34700, true, true);
    frame.v1Priority.photoType = 1;
    frame.primaryState = stateFor(frame.v1Priority, 'P', 5);
    frame.primaryState.hasPhotoAlert = true;

    for (auto kind : {RenderFramePrimaryKind::V1_LIVE, RenderFramePrimaryKind::V1_PERSISTED}) {
        clearObservations();
        frame.primaryKind = kind;
        display.renderFrame(frame, testDisplayInputs(settings).context());
        TEST_ASSERT_EQUAL_UINT32(34700, lastFrequencyMHz);
        TEST_ASSERT_EQUAL_INT(BAND_KA, lastFrequencyBand);
        TEST_ASSERT_EQUAL_UINT8(0, lastFrequencyPhotoType);
    }
}

void test_persisted_photo_color_follows_the_saved_row_not_the_shared_p_counter() {
    AlertData ordinaryK = AlertData::create(BAND_K, DIR_FRONT, 4, 0, 24150, true, true);
    DisplayState state = stateFor(ordinaryK, 'P', 4);
    state.hasPhotoAlert = true;

    clearObservations();
    showPersistedState(ordinaryK, state);
    TEST_ASSERT_EQUAL_UINT32(24150, lastFrequencyMHz);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(0, lastFrequencyPhotoType,
                                    "a P counter from another row must not reclassify saved ordinary K");

    AlertData photo = AlertData::create(BAND_K, DIR_FRONT, 6, 0, 24125, true, true);
    photo.photoType = 1;
    clearObservations();
    showPersistedState(photo, state);
    TEST_ASSERT_EQUAL_UINT32(24125, lastFrequencyMHz);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, lastFrequencyPhotoType,
                                    "a saved Photo row must retain its Photo presentation");
}

void test_priority_arrow_disabled_keeps_all_transmitted_directions() {
    const auto allDirections = static_cast<Direction>(DIR_FRONT | DIR_SIDE | DIR_REAR);
    assertPriorityArrowPresentation(false, allDirections, DIR_FRONT, allDirections);
}

void test_priority_arrow_enabled_filters_main_directions_but_keeps_secondary() {
    assertPriorityArrowPresentation(true, static_cast<Direction>(DIR_FRONT | DIR_SIDE | DIR_REAR),
                                    DIR_FRONT, DIR_FRONT);
}

void test_priority_arrow_enabled_does_not_invent_untransmitted_priority_direction() {
    assertPriorityArrowPresentation(true, static_cast<Direction>(DIR_SIDE | DIR_REAR),
                                    DIR_FRONT, DIR_NONE);
}

void test_priority_arrow_enabled_with_no_priority_direction_keeps_main_arrows_inactive() {
    assertPriorityArrowPresentation(true, static_cast<Direction>(DIR_FRONT | DIR_SIDE | DIR_REAR),
                                    DIR_NONE, DIR_NONE);
}

namespace {
struct CounterBlinkRuntime {
    RuntimePresentationSource presentation{settings};
    PacketParser parser;
    V1BLEClient ble;
    AlertPersistenceModule persistence;
    AlpRuntimeModule alp;
    SpeedSourceSelector speed;
    DisplayMode mode = DisplayMode::IDLE;
    DisplayPipelineModule pipeline;
    DisplayPreviewModule preview;
    DisplayRestoreModule restore;
    DisplayOrchestrationModule orchestration;

    CounterBlinkRuntime() {
        settings.mutableSettings().slot0AlertPersist = 0;
        DisplayPipelineDependencies dependencies;
        dependencies.displayMode = &mode;
        dependencies.display = &display;
        dependencies.presentation = &presentation;
        dependencies.parser = &parser;
        dependencies.settings = &settings;
        dependencies.ble = &ble;
        dependencies.alertPersistence = &persistence;
        dependencies.alp = &alp;
        dependencies.speedSelector = &speed;
        pipeline.begin(dependencies);
        preview.begin(&display, presentation);
        restore.begin(preview, pipeline);
        orchestration.begin(&display, &ble, &preview, &restore, &parser, nullptr, nullptr, nullptr, presentation);
    }

    static std::vector<uint8_t> packetFor(uint8_t id, std::initializer_list<uint8_t> payload, uint8_t destination = 0xD8) {
        std::vector<uint8_t> packet{0xAA, destination, 0xEA, id, static_cast<uint8_t>(payload.size() + 1)};
        packet.insert(packet.end(), payload);
        uint8_t checksum = 0;
        for (uint8_t value : packet) checksum = static_cast<uint8_t>(checksum + value);
        packet.push_back(checksum);
        packet.push_back(0xAB);
        return packet;
    }

    void feed(uint8_t id, std::initializer_list<uint8_t> payload, uint32_t nowMs = 10000, uint8_t destination = 0xD8) {
        auto packet = packetFor(id, payload, destination);
        mockMillis = nowMs;
        TEST_ASSERT_TRUE(parser.parse(packet.data(), packet.size(), nowMs));
    }

    void displayFrame(uint8_t on, uint8_t off, uint8_t barBitmap,
                      uint8_t image1, uint8_t image2, uint32_t nowMs = 10000) {
        // Complete InfDisplayData packet; aux0 keeps system-status/display-on
        // set, and aux2 supplies the known main/mute volume pair 6/2.
        feed(PACKET_ID_DISPLAY_DATA, {on, off, barBitmap, image1, image2, 0x0C, 0, 0x62}, nowMs);
        presentParsedFrame(pipeline, static_cast<uint32_t>(mockMillis));
    }

    void counter(uint8_t on, uint8_t off, uint8_t bandArrows = 0) {
        displayFrame(on, off, 0, bandArrows, bandArrows);
    }

    void zeroVolumeIdle(uint32_t nowMs) {
        processEarly(nowMs);
        feed(PACKET_ID_RESP_ALL_VOLUME, {0, 0, 0, 0}, nowMs, 0xD6);
        feed(PACKET_ID_DISPLAY_DATA, {0x38, 0x38, 0, 0, 0, 0x0C, 0x0C, 0}, nowMs);
        presentParsedFrame(pipeline, nowMs);
        TEST_ASSERT_TRUE(parser.getDisplayState().hasVolumeData);
        TEST_ASSERT_EQUAL_UINT8(0, parser.getDisplayState().mainVolume);
    }

    bool refresh(uint32_t nowMs, DisplayOrchestrationRefreshContext context = {}) {
        mockMillis = nowMs;
        context.nowMs = nowMs;
        context.v1PresentationRefreshDue = pipeline.v1PresentationRefreshDue(nowMs);
        const bool requested = orchestration.processLightweightRefresh(context);
        if (requested) pipeline.refreshBlinkTick(nowMs);
        return requested;
    }

    void processEarly(uint32_t nowMs, bool bootSplashHoldActive = false, bool overloadThisLoop = false) {
        mockMillis = nowMs;
        DisplayOrchestrationEarlyContext context;
        context.bootSplashHoldActive = bootSplashHoldActive;
        context.overloadThisLoop = overloadThisLoop;
        context.bleContext.v1Connected = ble.isConnected();
        context.bleContext.proxyConnected = ble.isProxyClientConnected();
        orchestration.processEarly(context);
    }
};

void test_zero_volume_warning_advances_after_terminal_idle_without_packets() {
    CounterBlinkRuntime runtime;
    runtime.zeroVolumeIdle(1000);
    runtime.feed(PACKET_ID_ALERT_DATA, {0x11, 0x5E, 0x56, 0xA0, 0, 0x24, 0x80}, 8000);
    runtime.feed(PACKET_ID_DISPLAY_DATA, {0x06, 0x06, 0x3F, 0x24, 0x24, 0x0C, 0x0C, 0}, 8000);
    presentParsedFrame(runtime.pipeline, 8000);
    runtime.feed(PACKET_ID_ALERT_DATA, {0, 0, 0, 0, 0, 0, 0}, 17000);
    runtime.zeroVolumeIdle(17000);
    TEST_ASSERT_EQUAL_UINT(1, volumeWarningDrawCalls);
    clearObservations();

    // BLE remains connected and sampled, but the last accepted packet is idle.
    runtime.processEarly(17249);
    TEST_ASSERT_FALSE(runtime.refresh(17249));
    runtime.processEarly(17250);
    TEST_ASSERT_TRUE_MESSAGE(runtime.refresh(17250), "quiet connected idle must advance the warning after 250 ms");
    TEST_ASSERT_EQUAL_UINT(1, volumeWarningDrawCalls);
    TEST_ASSERT_EQUAL_UINT(0, frequencyDrawCalls);
    clearObservations();
    runtime.processEarly(27000);
    TEST_ASSERT_TRUE_MESSAGE(runtime.refresh(27000), "the warning must restore ordinary idle after ten seconds");
    TEST_ASSERT_EQUAL_UINT(0, volumeWarningDrawCalls);
    TEST_ASSERT_EQUAL_UINT(1, frequencyDrawCalls);
    runtime.processEarly(27250);
    TEST_ASSERT_FALSE(runtime.refresh(27250));
}

void test_zero_volume_warning_starts_without_another_packet() {
    CounterBlinkRuntime runtime;
    runtime.zeroVolumeIdle(1000);
    clearObservations();
    runtime.processEarly(15999);
    TEST_ASSERT_FALSE(runtime.refresh(15999));
    runtime.processEarly(16000);
    TEST_ASSERT_TRUE_MESSAGE(runtime.refresh(16000), "zero-volume delay must expire without a parsed edge");
    TEST_ASSERT_EQUAL_UINT(1, volumeWarningDrawCalls);
}

void test_zero_volume_warning_keeps_presentation_gates_and_live_priority() {
    CounterBlinkRuntime runtime;
    runtime.zeroVolumeIdle(1000);
    runtime.processEarly(16000);
    DisplayOrchestrationRefreshContext suppressed;
    suppressed.bootSplashHoldActive = true;
    TEST_ASSERT_FALSE(runtime.refresh(16000, suppressed));
    suppressed = {};
    suppressed.overloadLateThisLoop = true;
    TEST_ASSERT_FALSE(runtime.refresh(16000, suppressed));
    suppressed = {};
    suppressed.pipelineRanThisLoop = true;
    TEST_ASSERT_FALSE(runtime.refresh(16000, suppressed));
    runtime.preview.requestHold(1000);
    TEST_ASSERT_FALSE(runtime.refresh(16000));
    runtime.preview.cancel();
    TEST_ASSERT_TRUE(runtime.refresh(16000));
    TEST_ASSERT_EQUAL_UINT(1, volumeWarningDrawCalls);
    runtime.processEarly(16000); // Consume the cancelled preview's ordinary restore edge.

    runtime.feed(PACKET_ID_ALERT_DATA, {0x11, 0x5E, 0x56, 0xA0, 0, 0x24, 0x80}, 16100);
    runtime.feed(PACKET_ID_DISPLAY_DATA, {0x06, 0x06, 0x3F, 0x24, 0x24, 0x0C, 0x0C, 0}, 16100);
    presentParsedFrame(runtime.pipeline, 16100);
    clearObservations();
    runtime.processEarly(16250);
    TEST_ASSERT_FALSE(runtime.refresh(16250));
    TEST_ASSERT_EQUAL_UINT(0, volumeWarningDrawCalls);
    TEST_ASSERT_EQUAL_UINT(0, frequencyDrawCalls);
    TEST_ASSERT_EQUAL_INT(DisplayMode::LIVE, runtime.mode);
}

void test_zero_volume_warning_exclusions_cancel_pending_refresh() {
    for (unsigned exclusion = 0; exclusion < 4; ++exclusion) {
        setUp();
        CounterBlinkRuntime runtime;
        runtime.zeroVolumeIdle(1000);
        runtime.processEarly(16000);
        TEST_ASSERT_TRUE(runtime.refresh(16000));
        if (exclusion == 0) runtime.feed(PACKET_ID_RESP_ALL_VOLUME, {4, 2, 4, 2}, 16100, 0xD6);
        if (exclusion == 1) runtime.ble.setProxyConnected(true);
        if (exclusion == 2) runtime.presentation.status.speedVolZeroActive = true;
        if (exclusion == 3) runtime.parser.resetVolumeState();
        runtime.processEarly(16100);
        presentParsedFrame(runtime.pipeline, 16100);
        clearObservations();
        runtime.processEarly(17000);
        TEST_ASSERT_FALSE(runtime.refresh(17000));
        TEST_ASSERT_EQUAL_UINT(0, volumeWarningDrawCalls);
        TEST_ASSERT_EQUAL_UINT(0, frequencyDrawCalls);
    }
}

void test_zero_volume_warning_delay_and_active_expiry_cross_clock_wrap() {
    for (const uint32_t first : {UINT32_MAX - 14000u, UINT32_MAX - 20000u}) {
        setUp();
        CounterBlinkRuntime runtime;
        runtime.zeroVolumeIdle(first);
        clearObservations();
        const uint32_t start = first + 15000u;
        runtime.processEarly(start - 1);
        TEST_ASSERT_FALSE(runtime.refresh(start - 1));
        runtime.processEarly(start);
        TEST_ASSERT_TRUE(runtime.refresh(start));
        TEST_ASSERT_EQUAL_UINT(1, volumeWarningDrawCalls);
        runtime.processEarly(start + 250u);
        TEST_ASSERT_TRUE(runtime.refresh(start + 250u));
        TEST_ASSERT_EQUAL_UINT(2, volumeWarningDrawCalls);
        clearObservations();
        runtime.processEarly(start + 10000u);
        TEST_ASSERT_TRUE(runtime.refresh(start + 10000u));
        TEST_ASSERT_EQUAL_UINT(1, frequencyDrawCalls);
        TEST_ASSERT_EQUAL_UINT(0, volumeWarningDrawCalls);
        TEST_ASSERT_FALSE(runtime.refresh(start + 10250u));
    }
}

void assertCounterBlinkCycle(CounterBlinkRuntime& runtime, const char* on) {
    TEST_ASSERT_EQUAL_STRING(on, display.ut_elementCaches().topCounter.lastText);
    TEST_ASSERT_EQUAL_STRING(on, display.ut_fontMgr().segment7.lastPrinted);
    TEST_ASSERT_EQUAL_INT(1, canvas()->getFlushCount());
    clearObservations();
    TEST_ASSERT_FALSE(runtime.refresh(10095));
    TEST_ASSERT_TRUE(canvas()->flushSnapshots.empty());
    TEST_ASSERT_TRUE(runtime.refresh(10096));
    TEST_ASSERT_EQUAL_STRING(" ", display.ut_elementCaches().topCounter.lastText);
    TEST_ASSERT_EQUAL_STRING(" ", display.ut_fontMgr().segment7.lastPrinted);
    TEST_ASSERT_EQUAL_UINT(1, canvas()->flushSnapshots.size());
    TEST_ASSERT_FALSE(canvas()->flushSnapshots[0].rectangles.empty());
    TEST_ASSERT_TRUE(regionalTransfers.empty());
    clearObservations();
    TEST_ASSERT_FALSE(runtime.refresh(10096));
    TEST_ASSERT_TRUE(canvas()->flushSnapshots.empty());
    TEST_ASSERT_TRUE(runtime.refresh(10192));
    TEST_ASSERT_EQUAL_STRING(on, display.ut_fontMgr().segment7.lastPrinted);
    TEST_ASSERT_EQUAL_UINT(1, canvas()->flushSnapshots.size());
}

void test_v1_persisted_alert_expires_without_another_detector_packet() {
    CounterBlinkRuntime runtime;
    settings.mutableSettings().slot0AlertPersist = 3;
    runtime.displayFrame(0x38, 0x38, 0, 0, 0, 9000);
    runtime.feed(PACKET_ID_ALERT_DATA, {0x11, 0x5E, 0x56, 0xA0, 0x00, 0x24, 0x80}, 10000);
    runtime.displayFrame(0x06, 0x06, 0, 0x24, 0x24, 10000);
    TEST_ASSERT_EQUAL_INT(BAND_K, display.ut_elementCaches().bands.lastMask);

    runtime.feed(PACKET_ID_ALERT_DATA, {0, 0, 0, 0, 0, 0, 0}, 11000);
    runtime.displayFrame(0x38, 0x38, 0, 0, 0, 11000);
    TEST_ASSERT_TRUE(runtime.persistence.getPersistedAlert().isValid);
    TEST_ASSERT_EQUAL_INT(BAND_K, display.ut_elementCaches().bands.lastMask);
    clearObservations();

    TEST_ASSERT_FALSE(runtime.refresh(13999));
    TEST_ASSERT_EQUAL_UINT(0, canvas()->flushSnapshots.size());
    DisplayOrchestrationRefreshContext suppressed;
    suppressed.bootSplashHoldActive = true;
    TEST_ASSERT_FALSE(runtime.refresh(14000, suppressed));
    TEST_ASSERT_TRUE(runtime.refresh(14001));
    TEST_ASSERT_FALSE(runtime.persistence.getPersistedAlert().isValid);
    TEST_ASSERT_EQUAL_INT(BAND_NONE, display.ut_elementCaches().bands.lastMask);
    TEST_ASSERT_EQUAL_UINT(1, canvas()->flushSnapshots.size());
    TEST_ASSERT_FALSE(runtime.refresh(14001));
}

void test_v1_persisted_alert_expiry_restores_stealth_owner() {
    CounterBlinkRuntime runtime;
    settings.mutableSettings().slot0AlertPersist = 3;
    settings.mutableSettings().stealthEnabled = true;
    runtime.displayFrame(0x38, 0x38, 0, 0, 0, 9000);
    TEST_ASSERT_TRUE(display.isStealthScreen());
    runtime.feed(PACKET_ID_ALERT_DATA, {0x11, 0x5E, 0x56, 0xA0, 0x00, 0x24, 0x80}, 10000);
    runtime.displayFrame(0x06, 0x06, 0, 0x24, 0x24, 10000);
    runtime.feed(PACKET_ID_ALERT_DATA, {0, 0, 0, 0, 0, 0, 0}, 11000);
    runtime.displayFrame(0x38, 0x38, 0, 0, 0, 11000);
    TEST_ASSERT_FALSE(display.isStealthScreen());
    TEST_ASSERT_TRUE(runtime.persistence.getPersistedAlert().isValid);

    TEST_ASSERT_FALSE(runtime.refresh(13999));
    TEST_ASSERT_TRUE(runtime.refresh(14000));
    TEST_ASSERT_FALSE(runtime.persistence.getPersistedAlert().isValid);
    TEST_ASSERT_TRUE(display.isStealthScreen());
}

void showSecondaryThenHold(CounterBlinkRuntime& runtime, uint32_t lastSeen = 10000) {
    runtime.feed(PACKET_ID_ALERT_DATA, {0x12, 0x87, 0x8C, 0xAC, 0x00, 0x22, 0x80}, lastSeen);
    runtime.feed(PACKET_ID_ALERT_DATA, {0x22, 0x5E, 0x56, 0x00, 0xB8, 0x84, 0x00}, lastSeen);
    runtime.displayFrame(0x5B, 0x5B, 0, 0xA6, 0xA6, lastSeen);
    TEST_ASSERT_EQUAL_INT(1, display.ut_elementCaches().cards.lastDrawnCount);
    runtime.feed(PACKET_ID_ALERT_DATA, {0x11, 0x87, 0x8C, 0xAC, 0x00, 0x22, 0x80}, lastSeen + 100);
    runtime.displayFrame(0x06, 0x06, 0, 0x22, 0x22, lastSeen + 100);
}

void test_secondary_card_expires_without_packets_while_primary_stays_steady() {
    CounterBlinkRuntime runtime;
    settings.mutableSettings().slot0AlertPersist = 2;
    showSecondaryThenHold(runtime);
    TEST_ASSERT_TRUE(display.ut_elementCaches().cards.lastDrawnPositions[0].isGraced);
    clearObservations();

    // The existing card contract includes the last millisecond of its hold.
    TEST_ASSERT_FALSE(runtime.refresh(11999));
    TEST_ASSERT_FALSE(runtime.refresh(12000));
    TEST_ASSERT_TRUE(canvas()->flushSnapshots.empty());
    TEST_ASSERT_TRUE(runtime.refresh(12001));
    TEST_ASSERT_EQUAL_INT(0, display.ut_elementCaches().cards.lastDrawnCount);
    TEST_ASSERT_EQUAL_UINT(1, canvas()->flushSnapshots.size());
    const auto cardRect = DisplayLayout::cardRect(0);
    const auto& rectangles = canvas()->flushSnapshots[0].rectangles;
    TEST_ASSERT_TRUE(std::any_of(rectangles.begin(), rectangles.end(), [&](const auto& rect) {
        return rect.x == cardRect.x && rect.y == cardRect.y &&
               rect.w == cardRect.w && rect.h == cardRect.h && rect.color == TFT_BLACK;
    }));
    TEST_ASSERT_EQUAL_UINT32(34700, lastFrequencyMHz);
    TEST_ASSERT_EQUAL_INT(BAND_KA, display.ut_elementCaches().bands.lastMask);
    TEST_ASSERT_TRUE(display.ut_elementCaches().arrow.showFront);
    TEST_ASSERT_EQUAL_STRING("1", display.ut_elementCaches().topCounter.lastText);
    TEST_ASSERT_TRUE(regionalTransfers.empty());
    clearObservations();
    TEST_ASSERT_FALSE(runtime.refresh(12001));
    TEST_ASSERT_FALSE(runtime.refresh(15000));
    TEST_ASSERT_TRUE(canvas()->flushSnapshots.empty());
}

void test_secondary_card_expiry_waits_for_existing_presentation_gates() {
    CounterBlinkRuntime runtime;
    settings.mutableSettings().slot0AlertPersist = 2;
    showSecondaryThenHold(runtime);
    clearObservations();
    DisplayOrchestrationRefreshContext context;
    context.bootSplashHoldActive = true;
    TEST_ASSERT_FALSE(runtime.refresh(12001, context));
    context = {};
    context.pipelineRanThisLoop = true;
    TEST_ASSERT_FALSE(runtime.refresh(12002, context));
    context = {};
    context.overloadLateThisLoop = true;
    TEST_ASSERT_FALSE(runtime.refresh(12003, context));
    runtime.preview.requestHold(1000);
    TEST_ASSERT_FALSE(runtime.refresh(12004));
    runtime.preview.cancel();
    TEST_ASSERT_TRUE(canvas()->flushSnapshots.empty());
    TEST_ASSERT_EQUAL_INT(1, display.ut_elementCaches().cards.lastDrawnCount);

    TEST_ASSERT_TRUE(runtime.refresh(12006));
    TEST_ASSERT_EQUAL_INT(0, display.ut_elementCaches().cards.lastDrawnCount);
    TEST_ASSERT_EQUAL_UINT(1, canvas()->flushSnapshots.size());
    TEST_ASSERT_FALSE(runtime.refresh(12007));
}

void test_zero_secondary_hold_does_not_schedule_an_expiry_refresh() {
    CounterBlinkRuntime runtime;
    showSecondaryThenHold(runtime);
    TEST_ASSERT_EQUAL_INT(0, display.ut_elementCaches().cards.lastDrawnCount);
    clearObservations();
    TEST_ASSERT_FALSE(runtime.refresh(10101));
    TEST_ASSERT_FALSE(runtime.refresh(15000));
    TEST_ASSERT_TRUE(canvas()->flushSnapshots.empty());
}

void test_secondary_card_expiry_handles_wrapped_and_zero_deadlines() {
    for (uint32_t lastSeen : {UINT32_MAX - 2000, UINT32_MAX - 1000}) {
        setUp();
        CounterBlinkRuntime runtime;
        settings.mutableSettings().slot0AlertPersist = 2;
        showSecondaryThenHold(runtime, lastSeen);
        TEST_ASSERT_TRUE(display.ut_elementCaches().cards.lastDrawnPositions[0].isGraced);
        const uint32_t deadline = lastSeen + 2001;
        clearObservations();
        TEST_ASSERT_FALSE(runtime.refresh(deadline - 1));
        TEST_ASSERT_TRUE(runtime.refresh(deadline));
        TEST_ASSERT_EQUAL_INT(0, display.ut_elementCaches().cards.lastDrawnCount);
        TEST_ASSERT_EQUAL_UINT(1, canvas()->flushSnapshots.size());
        TEST_ASSERT_FALSE(runtime.refresh(deadline + 1));
    }
}

void test_stealth_transition_cancels_expiry_of_an_alp_owned_v1_card() {
    CounterBlinkRuntime runtime;
    settings.mutableSettings().slot0AlertPersist = 2;
    settings.mutableSettings().stealthEnabled = true;
    runtime.alp.testSetEnabled(true);
    runtime.alp.testSetState(AlpState::ALERT_ACTIVE);
    runtime.alp.testOpenSession(AlpGunType::MARKSMAN_ULTRALYTE, false, AlpLaserDirection::FRONT);
    runtime.feed(PACKET_ID_ALERT_DATA, {0x11, 0x5E, 0x56, 0xA0, 0x00, 0x24, 0x80}, 10000);
    runtime.displayFrame(0x06, 0x06, 0, 0x24, 0x24, 10000);
    TEST_ASSERT_EQUAL_INT(1, display.ut_elementCaches().cards.lastDrawnCount);

    runtime.feed(PACKET_ID_ALERT_DATA, {0, 0, 0, 0, 0, 0, 0}, 10100);
    runtime.displayFrame(0x38, 0x38, 0, 0, 0, 10100);
    TEST_ASSERT_TRUE(display.ut_elementCaches().cards.lastDrawnPositions[0].isGraced);
    TEST_ASSERT_TRUE(display.secondaryCardRefreshDue(12001));
    // V1 retains its own hold while ALP owns the primary. After ALP ends,
    // that hold must expire before stealth takes the screen.
    TEST_ASSERT_TRUE(runtime.persistence.getPersistedAlert().isValid);
    runtime.alp.testSetState(AlpState::TEARDOWN, 10200);
    runtime.alp.testCloseSession(10200);
    runtime.displayFrame(0x38, 0x38, 0, 0, 0, 10200);
    TEST_ASSERT_FALSE(display.isStealthScreen());
    TEST_ASSERT_EQUAL_UINT32(24150, lastFrequencyMHz);
    clearObservations();

    TEST_ASSERT_FALSE(runtime.refresh(12099));
    TEST_ASSERT_TRUE(runtime.refresh(12100));
    TEST_ASSERT_TRUE(display.isStealthScreen());
    TEST_ASSERT_FALSE(runtime.refresh(12101));
    TEST_ASSERT_FALSE(runtime.refresh(15000));
    TEST_ASSERT_FALSE(display.secondaryCardRefreshDue(15000));
    TEST_ASSERT_EQUAL_INT(0, display.ut_elementCaches().cards.lastDrawnCount);
    TEST_ASSERT_TRUE(canvas()->flushSnapshots.empty());
    TEST_ASSERT_EQUAL_INT(1, stealthDrawCalls);

    runtime.feed(PACKET_ID_ALERT_DATA, {0x12, 0x87, 0x8C, 0xAC, 0x00, 0x22, 0x80}, 16000);
    runtime.feed(PACKET_ID_ALERT_DATA, {0x22, 0x5E, 0xEC, 0x00, 0xB8, 0x84, 0x00}, 16000);
    runtime.displayFrame(0x5B, 0x5B, 0, 0xA6, 0xA6, 16000);
    TEST_ASSERT_FALSE(display.isStealthScreen());
    TEST_ASSERT_EQUAL_UINT32(34700, lastFrequencyMHz);
    TEST_ASSERT_EQUAL_INT(1, display.ut_elementCaches().cards.lastDrawnCount);
    TEST_ASSERT_EQUAL_UINT32(24300, display.ut_elementCaches().cards.lastDrawnPositions[0].frequency);
    TEST_ASSERT_FALSE(display.ut_elementCaches().cards.lastDrawnPositions[0].isGraced);
    TEST_ASSERT_FALSE(display.secondaryCardRefreshDue(19000));
    TEST_ASSERT_EQUAL_UINT(1, canvas()->flushSnapshots.size());
}
} // namespace

void test_idle_junk_counter_blinks_through_parser_pipeline_and_transfer() {
    CounterBlinkRuntime runtime;
    runtime.counter(0x1E, 0); // J / blank; no radar rows exist.
    TEST_ASSERT_FALSE(runtime.parser.hasAlerts());
    assertCounterBlinkCycle(runtime, "J");
}

void test_idle_steady_counter_does_not_request_extra_transfers() {
    CounterBlinkRuntime runtime;
    runtime.counter(0x06, 0x06); // Steady 1, both images agree.
    clearObservations();
    TEST_ASSERT_FALSE(runtime.refresh(10096));
    TEST_ASSERT_FALSE(runtime.refresh(10192));
    TEST_ASSERT_EQUAL_STRING("1", display.ut_elementCaches().topCounter.lastText);
    TEST_ASSERT_TRUE(canvas()->flushSnapshots.empty());
}

void test_live_counter_paints_raw_symbol_and_dot_through_blink_cycle() {
    CounterBlinkRuntime runtime;
    runtime.feed(PACKET_ID_ALERT_DATA, {0x11, 0x87, 0x8C, 0xAC, 0, 0x22, 0x80});
    runtime.counter(0x9E, 0, 0x22); // J with dot, then a blank blink plane.
    TEST_ASSERT_EQUAL_UINT(1, runtime.parser.getAlertCount());
    TEST_ASSERT_EQUAL_INT(DisplayMode::LIVE, runtime.mode);
    assertCounterBlinkCycle(runtime, "J.");
}

void test_two_spec_alert_rows_reach_primary_and_secondary_direction_geometry() {
    CounterBlinkRuntime runtime;
    settings.mutableSettings().slot0PriorityArrow = true;

    // ESP Spec alert rows, one-based index/count: priority Ka/front at
    // 34.700 GHz, followed by K/rear at 24.150 GHz.
    runtime.feed(PACKET_ID_ALERT_DATA, {0x12, 0x87, 0x8C, 0xAC, 0x00, 0x22, 0x80});
    runtime.feed(PACKET_ID_ALERT_DATA, {0x22, 0x5E, 0x56, 0x00, 0xB8, 0x84, 0x00});
    TEST_ASSERT_EQUAL_UINT(2, runtime.parser.getAlertCount());
    const AlertData priority = runtime.parser.getPriorityAlert();
    TEST_ASSERT_EQUAL_INT(BAND_KA, priority.band);
    TEST_ASSERT_EQUAL_UINT32(34700, priority.frequency);
    TEST_ASSERT_EQUAL_INT(DIR_FRONT, priority.direction);

    // Stable Image1/Image2 reports both bands and both directions. Priority-
    // only mode must use the row priority for the large arrow while retaining
    // the secondary row's own direction in its card.
    runtime.displayFrame(0x5B, 0x5B, 0x00, 0xA6, 0xA6);

    TEST_ASSERT_EQUAL_UINT(1, canvas()->flushSnapshots.size());
    TEST_ASSERT_EQUAL_STRING("2", display.ut_elementCaches().topCounter.lastText);
    TEST_ASSERT_EQUAL_INT(static_cast<uint8_t>(BAND_KA | BAND_K),
                          display.ut_elementCaches().bands.lastMask);
    TEST_ASSERT_TRUE(display.ut_elementCaches().arrow.showFront);
    TEST_ASSERT_FALSE(display.ut_elementCaches().arrow.showSide);
    TEST_ASSERT_FALSE(display.ut_elementCaches().arrow.showRear);
    TEST_ASSERT_EQUAL_INT(1, display.ut_elementCaches().cards.lastDrawnCount);
    const auto& cardCache = display.ut_elementCaches().cards.lastDrawnPositions[0];
    TEST_ASSERT_EQUAL_INT(BAND_K, cardCache.band);
    TEST_ASSERT_EQUAL_UINT32(24150, cardCache.frequency);
    TEST_ASSERT_EQUAL_INT(DIR_REAR, cardCache.direction);
    TEST_ASSERT_TRUE(std::find(canvas()->printed.begin(), canvas()->printed.end(), "24.150") !=
                     canvas()->printed.end());

    const auto& triangles = canvas()->flushSnapshots.front().triangles;
    TEST_ASSERT_GREATER_OR_EQUAL_UINT(5, triangles.size());
    const DisplayLayout::DisplayRect card = DisplayLayout::cardRect(0);
    const int16_t arrowX = static_cast<int16_t>(card.x + 18);
    const int16_t arrowCenterY = static_cast<int16_t>(card.y + 18);
    const auto& cardArrow = triangles[4];
    TEST_ASSERT_EQUAL_INT16(arrowX, cardArrow.x0);
    TEST_ASSERT_EQUAL_INT16(arrowCenterY + 7, cardArrow.y0);
    TEST_ASSERT_EQUAL_INT16(arrowX - 6, cardArrow.x1);
    TEST_ASSERT_EQUAL_INT16(arrowCenterY - 5, cardArrow.y1);
    TEST_ASSERT_EQUAL_INT16(arrowX + 6, cardArrow.x2);
    TEST_ASSERT_EQUAL_INT16(arrowCenterY - 5, cardArrow.y2);
}

void test_changed_spec_priority_swaps_primary_and_card_without_stale_geometry() {
    CounterBlinkRuntime runtime;
    settings.mutableSettings().slot0PriorityArrow = true;
    runtime.feed(PACKET_ID_ALERT_DATA, {0x12, 0x87, 0x8C, 0xAC, 0x00, 0x22, 0x80});
    runtime.feed(PACKET_ID_ALERT_DATA, {0x22, 0x5E, 0x56, 0x00, 0xB8, 0x84, 0x00});
    runtime.displayFrame(0x5B, 0x5B, 0x00, 0xA6, 0xA6);
    clearObservations();

    // The same two rows arrive again with the priority bit moved to K/rear.
    runtime.feed(PACKET_ID_ALERT_DATA, {0x12, 0x87, 0x8C, 0xAC, 0x00, 0x22, 0x00}, 10100);
    runtime.feed(PACKET_ID_ALERT_DATA, {0x22, 0x5E, 0x56, 0x00, 0xB8, 0x84, 0x80}, 10100);
    const AlertData priority = runtime.parser.getPriorityAlert();
    TEST_ASSERT_EQUAL_INT(BAND_K, priority.band);
    TEST_ASSERT_EQUAL_UINT32(24150, priority.frequency);
    TEST_ASSERT_EQUAL_INT(DIR_REAR, priority.direction);
    runtime.displayFrame(0x5B, 0x5B, 0x00, 0xA6, 0xA6, 10100);

    TEST_ASSERT_EQUAL_UINT(1, canvas()->flushSnapshots.size());
    TEST_ASSERT_FALSE(display.ut_elementCaches().arrow.showFront);
    TEST_ASSERT_FALSE(display.ut_elementCaches().arrow.showSide);
    TEST_ASSERT_TRUE(display.ut_elementCaches().arrow.showRear);
    TEST_ASSERT_EQUAL_INT(1, display.ut_elementCaches().cards.lastDrawnCount);
    const auto& cardCache = display.ut_elementCaches().cards.lastDrawnPositions[0];
    TEST_ASSERT_EQUAL_INT(BAND_KA, cardCache.band);
    TEST_ASSERT_EQUAL_UINT32(34700, cardCache.frequency);
    TEST_ASSERT_EQUAL_INT(DIR_FRONT, cardCache.direction);
    TEST_ASSERT_TRUE(std::find(canvas()->printed.begin(), canvas()->printed.end(), "34.700") !=
                     canvas()->printed.end());
    TEST_ASSERT_TRUE(std::find(canvas()->printed.begin(), canvas()->printed.end(), "24.150") ==
                     canvas()->printed.end());

    const auto& triangles = canvas()->flushSnapshots.front().triangles;
    TEST_ASSERT_GREATER_OR_EQUAL_UINT(5, triangles.size());
    const DisplayLayout::DisplayRect card = DisplayLayout::cardRect(0);
    const int16_t arrowX = static_cast<int16_t>(card.x + 18);
    const int16_t arrowCenterY = static_cast<int16_t>(card.y + 18);
    const auto& cardArrow = triangles[4];
    TEST_ASSERT_EQUAL_INT16(arrowX, cardArrow.x0);
    TEST_ASSERT_EQUAL_INT16(arrowCenterY - 7, cardArrow.y0);
    TEST_ASSERT_EQUAL_INT16(arrowX - 6, cardArrow.x1);
    TEST_ASSERT_EQUAL_INT16(arrowCenterY + 5, cardArrow.y1);
    TEST_ASSERT_EQUAL_INT16(arrowX + 6, cardArrow.x2);
    TEST_ASSERT_EQUAL_INT16(arrowCenterY + 5, cardArrow.y2);
}

void test_ble_lamp_clear_and_gapped_table_reach_live_indicators() {
    CounterBlinkRuntime runtime;
    BleQueueModule queue;
    const uint32_t session = runtime.ble.sessionGeneration();
    TEST_ASSERT_TRUE(queue.begin(&runtime.ble, &runtime.parser, &runtime.preview, nullptr));
    queue.openSession(session);
    const auto enqueue = [&](uint32_t sequence, uint8_t id, std::initializer_list<uint8_t> payload) {
        const auto packet = runtime.packetFor(id, payload);
        mockMillis = 10000 + sequence * 100;
        TEST_ASSERT_TRUE(queue.tryOnNotify(packet.data(), packet.size(), 0xB2CE, session, mockMillis, sequence));
    };
    const auto paint = [&]() {
        queue.process();
        presentParsedFrame(runtime.pipeline, mockMillis);
    };
    const auto& indicators = display.ut_elementCaches();
    enqueue(1, PACKET_ID_DISPLAY_DATA, {0x06, 0x06, 7, 0x84, 0x84, 0x0C, 4, 0x62});
    paint();
    TEST_ASSERT_EQUAL(DisplayMode::LIVE, runtime.mode);
    TEST_ASSERT_EQUAL(BAND_K, indicators.bands.lastMask);
    TEST_ASSERT_TRUE(indicators.arrow.showRear);
    TEST_ASSERT_GREATER_THAN_UINT(0, frequencyDrawCalls);
    TEST_ASSERT_EQUAL_UINT32(0, lastFrequencyMHz);

    enqueue(2, PACKET_ID_DISPLAY_DATA, {0x77, 0x77, 0, 0, 0, 0x0C, 4, 0x62});
    paint();
    TEST_ASSERT_EQUAL(DisplayMode::IDLE, runtime.mode);
    enqueue(3, PACKET_ID_DISPLAY_DATA, {0x06, 0x06, 7, 0x22, 0x22, 0x0C, 4, 0x62});
    paint();
    enqueue(4, PACKET_ID_ALERT_DATA, {0x12, 0x84, 0x08, 0xAC, 0, 0x22, 0x80});
    paint();
    // The lost sequence separates a plausible 33.800 GHz Ka priority from row two.
    enqueue(6, PACKET_ID_ALERT_DATA, {0x22, 0x8A, 0xAC, 0x90, 0, 0x22, 0});
    paint();
    TEST_ASSERT_EQUAL(BAND_KA, indicators.bands.lastMask);
    TEST_ASSERT_TRUE(indicators.arrow.showFront);
    TEST_ASSERT_FALSE(indicators.arrow.showRear);
    TEST_ASSERT_EQUAL_UINT32(0, lastFrequencyMHz);
    TEST_ASSERT_EQUAL_INT(0, indicators.cards.lastDrawnCount);

    settings.mutableSettings().slot0AlertPersist = 3;
    enqueue(7, PACKET_ID_ALERT_DATA, {0x11, 0x87, 0x8C, 0xAC, 0, 0x22, 0x80});
    paint();
    TEST_ASSERT_EQUAL(DisplayMode::LIVE, runtime.mode);
    TEST_ASSERT_EQUAL(BAND_KA, indicators.bands.lastMask);
    TEST_ASSERT_TRUE(indicators.arrow.showFront);
    TEST_ASSERT_FALSE(indicators.arrow.showRear);
    TEST_ASSERT_EQUAL_UINT32(34700, lastFrequencyMHz);
    // The old Ka clears and new K/rear arrives before either drain or paint.
    enqueue(8, PACKET_ID_ALERT_DATA, {0, 0, 0, 0, 0, 0, 0});
    enqueue(9, PACKET_ID_DISPLAY_DATA, {0x06, 0x06, 7, 0x84, 0x84, 0x0C, 4, 0x62});
    enqueue(10, PACKET_ID_ALERT_DATA, {0x11, 0x5E, 0x56, 0, 0xB8, 0x84, 0x80});
    paint();
    TEST_ASSERT_EQUAL(DisplayMode::LIVE, runtime.mode);
    TEST_ASSERT_EQUAL(BAND_K, indicators.bands.lastMask);
    TEST_ASSERT_TRUE(indicators.arrow.showRear);
    TEST_ASSERT_FALSE(indicators.arrow.showFront);
    TEST_ASSERT_EQUAL_UINT32(24150, lastFrequencyMHz);
    queue.end();
}

void test_display_radar_without_detail_paints_in_both_screen_modes_and_restores_frequency() {
    for (bool quietScreen : {false, true}) {
        setUp();
        CounterBlinkRuntime runtime;
        settings.settings.stealthEnabled = quietScreen;
        settings.mutableSettings().slot0PriorityArrow = true;
        runtime.displayFrame(0x77, 0x77, 0, 0, 0, 9900);
        TEST_ASSERT_EQUAL(quietScreen, display.isStealthScreen());

        // The startup lamp pattern has no searching status.
        runtime.feed(PACKET_ID_DISPLAY_DATA, {0x7F, 0x7F, 0xFF, 0xEF, 0xEF, 0x08, 0, 0x62}, 9950);
        presentParsedFrame(runtime.pipeline, 9950);
        TEST_ASSERT_EQUAL(DisplayMode::IDLE, runtime.mode);

        runtime.displayFrame(0x06, 0x06, 0x07, 0x22, 0x22);
        TEST_ASSERT_EQUAL(DisplayMode::LIVE, runtime.mode);
        TEST_ASSERT_FALSE(display.isStealthScreen());
        TEST_ASSERT_EQUAL_INT(BAND_KA, display.ut_elementCaches().bands.lastMask);
        TEST_ASSERT_TRUE(display.ut_elementCaches().arrow.showFront);
        TEST_ASSERT_EQUAL_UINT8(3, display.ut_elementCaches().bars.lastStrength);
        TEST_ASSERT_EQUAL_UINT32(0, lastFrequencyMHz);
        TEST_ASSERT_EQUAL_UINT8(0, lastFrequencyPhotoType);
        TEST_ASSERT_EQUAL_INT(0, display.ut_elementCaches().cards.lastDrawnCount);
        TEST_ASSERT_FALSE(runtime.parser.hasAlerts());

        // Multiple lamps give no row identity. Preserve both, including the
        // detector's flash phase, even with no packets on the next blink tick.
        runtime.displayFrame(0x5B, 0x5B, 0x07, 0xA6, 0x82, 10100);
        TEST_ASSERT_TRUE(display.ut_elementCaches().arrow.showRear);
        TEST_ASSERT_TRUE(display.ut_elementCaches().arrow.showFront);
        const bool frontWasOff = display.ut_elementCaches().arrow.blinkOffFront;
        TEST_ASSERT_TRUE(runtime.refresh(10200));
        TEST_ASSERT_EQUAL(!frontWasOff, display.ut_elementCaches().arrow.blinkOffFront);
        TEST_ASSERT_EQUAL_INT(BAND_KA | (frontWasOff ? BAND_K : BAND_NONE),
                              display.ut_elementCaches().bands.lastMask);
        TEST_ASSERT_FALSE(display.ut_elementCaches().arrow.blinkOffRear);

        runtime.feed(PACKET_ID_ALERT_DATA, {0x11, 0x87, 0x8C, 0xAC, 0, 0x22, 0x80}, 10300);
        presentParsedFrame(runtime.pipeline, 10300);
        TEST_ASSERT_EQUAL_UINT32(34700, lastFrequencyMHz);
        runtime.feed(PACKET_ID_ALERT_DATA, {0, 0, 0, 0, 0, 0, 0}, 10400);
        presentParsedFrame(runtime.pipeline, 10400);
        TEST_ASSERT_EQUAL(DisplayMode::IDLE, runtime.mode);
        TEST_ASSERT_EQUAL(quietScreen, display.isStealthScreen());
    }
}

void test_spec_image_pair_blinks_k_band_and_front_arrow_through_full_pipeline() {
    CounterBlinkRuntime runtime;
    runtime.feed(PACKET_ID_ALERT_DATA, {0x11, 0x5E, 0x56, 0xA0, 0x00, 0x24, 0x80});

    // Image1 lights K/front; Image2 clears those same bits. The parser owns
    // the XOR-like Image1 & ~Image2 interpretation, and both renderers share
    // the resulting 96 ms phase.
    runtime.displayFrame(0x06, 0x06, 0x00, 0x24, 0x00);
    const DisplayState initial = runtime.parser.getDisplayState();
    TEST_ASSERT_EQUAL_HEX8(0x20, initial.flashBits);
    TEST_ASSERT_EQUAL_HEX8(0x04, initial.bandFlashBits);
    TEST_ASSERT_EQUAL_INT(BAND_K, display.ut_elementCaches().bands.lastMask);
    TEST_ASSERT_TRUE(display.ut_elementCaches().arrow.showFront);
    TEST_ASSERT_FALSE(display.ut_elementCaches().arrow.blinkOffFront);

    clearObservations();
    TEST_ASSERT_TRUE(runtime.refresh(10096));
    TEST_ASSERT_EQUAL_UINT(1, canvas()->flushSnapshots.size());
    TEST_ASSERT_EQUAL_INT(BAND_NONE, display.ut_elementCaches().bands.lastMask);
    TEST_ASSERT_TRUE(display.ut_elementCaches().arrow.showFront);
    TEST_ASSERT_TRUE(display.ut_elementCaches().arrow.blinkOffFront);
    const auto& sent = canvas()->flushSnapshots.front();
    TEST_ASSERT_GREATER_OR_EQUAL_UINT(4, sent.triangles.size());
    TEST_ASSERT_EQUAL_HEX16(TFT_BLACK, sent.triangles[0].color);
    const auto kOffPaint = std::find_if(sent.text.begin(), sent.text.end(), [](const RecordingCanvas::TextCall& call) {
        return call.text == "K" && call.color == TFT_DARKGREY;
    });
    TEST_ASSERT_TRUE(kOffPaint != sent.text.end());
}

void test_ku_primary_uses_physical_k_flash_cadence_through_full_pipeline() {
    CounterBlinkRuntime runtime;
    // Priority Ku/front at 13.450 GHz plus secondary Ka/rear at 34.700 GHz.
    // InfDisplayData uses the V1's physical K bit for Ku: K/front flash while
    // the separate Ka/rear secondary remains steadily displayed.
    runtime.feed(PACKET_ID_ALERT_DATA, {0x12, 0x34, 0x8A, 0xB3, 0x00, 0x30, 0x80});
    runtime.feed(PACKET_ID_ALERT_DATA, {0x22, 0x87, 0x8C, 0x00, 0xA8, 0x82, 0x00});
    runtime.displayFrame(0x5B, 0x5B, 0x00, 0xA6, 0x82);

    TEST_ASSERT_EQUAL_INT(BAND_KU, runtime.parser.getPriorityAlert().band);
    TEST_ASSERT_EQUAL_HEX8(BAND_K, runtime.parser.getDisplayState().bandFlashBits);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(BAND_KA | BAND_K | BAND_KU),
                            display.ut_elementCaches().bands.lastMask);
    TEST_ASSERT_EQUAL_INT(BAND_KA, display.ut_elementCaches().cards.lastDrawnPositions[0].band);

    clearObservations();
    TEST_ASSERT_TRUE(runtime.refresh(10096));
    TEST_ASSERT_EQUAL_UINT(1, canvas()->flushSnapshots.size());
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(BAND_KA | BAND_KU),
                            display.ut_elementCaches().bands.lastMask);
    const auto& sent = canvas()->flushSnapshots.front();
    const auto kuKOffPaint = std::find_if(sent.text.begin(), sent.text.end(),
                                          [](const RecordingCanvas::TextCall& call) {
                                              return call.text == "K" && call.color == TFT_DARKGREY;
                                          });
    TEST_ASSERT_TRUE(kuKOffPaint != sent.text.end());
    const auto kuSuffixOffPaint = std::find_if(sent.bitmaps.begin(), sent.bitmaps.end(),
                                               [](const RecordingCanvas::BitmapCall& call) {
                                                   return call.x == kKuSuffixX &&
                                                          call.w == kKuSuffixVisualW &&
                                                          call.h == kKuSuffixVisualH &&
                                                          call.color == TFT_DARKGREY &&
                                                          call.bitmap == kKuSuffixBitmap;
                                               });
    TEST_ASSERT_TRUE(kuSuffixOffPaint != sent.bitmaps.end());
    const auto kaSteadyPaint = std::find_if(sent.text.begin(), sent.text.end(),
                                            [](const RecordingCanvas::TextCall& call) {
                                                return call.text == "Ka" &&
                                                       call.color == settings.get().colorBandKa;
                                            });
    TEST_ASSERT_TRUE(kaSteadyPaint != sent.text.end());
    TEST_ASSERT_EQUAL_INT(BAND_KA, display.ut_elementCaches().cards.lastDrawnPositions[0].band);
}

void test_idle_counter_blink_respects_splash_preview_and_runtime_gates() {
    CounterBlinkRuntime runtime;
    runtime.counter(0x1E, 0);
    clearObservations();
    DisplayOrchestrationRefreshContext context;
    context.bootSplashHoldActive = true;
    TEST_ASSERT_FALSE(runtime.refresh(10096, context));
    context = {};
    context.pipelineRanThisLoop = true;
    TEST_ASSERT_FALSE(runtime.refresh(10096, context));
    context = {};
    context.overloadLateThisLoop = true;
    TEST_ASSERT_FALSE(runtime.refresh(10096, context));
    runtime.preview.requestHold(1000);
    TEST_ASSERT_FALSE(runtime.refresh(10096));
    runtime.preview.cancel();
    TEST_ASSERT_TRUE(canvas()->flushSnapshots.empty());
    TEST_ASSERT_EQUAL_STRING("J", display.ut_elementCaches().topCounter.lastText);
    TEST_ASSERT_TRUE(runtime.refresh(10096));
    TEST_ASSERT_EQUAL_STRING(" ", display.ut_elementCaches().topCounter.lastText);
    TEST_ASSERT_EQUAL_UINT(1, canvas()->flushSnapshots.size());
}

void test_disconnected_status_refresh_admission_keeps_presentation_gates_and_cadence() {
    CounterBlinkRuntime runtime;
    runtime.ble.setConnected(false);
    DisplayOrchestrationRefreshContext context;
    context.nowMs = 10000;
    context.bootSplashHoldActive = true;
    TEST_ASSERT_FALSE(runtime.orchestration.processLightweightRefresh(context));
    context.bootSplashHoldActive = false;
    context.pipelineRanThisLoop = true;
    TEST_ASSERT_FALSE(runtime.orchestration.processLightweightRefresh(context));
    context.pipelineRanThisLoop = false;
    context.overloadLateThisLoop = true;
    TEST_ASSERT_FALSE(runtime.orchestration.processLightweightRefresh(context));
    context.overloadLateThisLoop = false;
    runtime.preview.requestHold(1000);
    TEST_ASSERT_FALSE(runtime.orchestration.processLightweightRefresh(context));
    runtime.preview.cancel();

    // Disconnection now admits a bounded status refresh. This fixture stubs
    // SCAN, so check admission here; display_scheduler_lifecycle follows the
    // admitted request through the real disconnected owner and painters.
    TEST_ASSERT_TRUE(runtime.orchestration.processLightweightRefresh(context));
    context.nowMs = 10249;
    TEST_ASSERT_FALSE(runtime.orchestration.processLightweightRefresh(context));
    context.nowMs = 10250;
    TEST_ASSERT_TRUE(runtime.orchestration.processLightweightRefresh(context));
    TEST_ASSERT_FALSE(runtime.orchestration.processLightweightRefresh(context));
}

void test_timed_preview_expiry_restores_once_on_the_next_unsuppressed_loop() {
    CounterBlinkRuntime runtime;
    mockMillis = 2000;
    runtime.preview.requestHold(10);
    clearObservations();

    runtime.processEarly(2010);
    TEST_ASSERT_FALSE(runtime.preview.isRunning());
    TEST_ASSERT_TRUE_MESSAGE(runtime.preview.ownsPresentation(),
                             "expiry must retain presentation ownership until restore consumes the edge");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, canvas()->getFlushCount(),
                                   "the expiry loop must not restore in the same loop");

    runtime.processEarly(2011);
    TEST_ASSERT_FALSE_MESSAGE(runtime.preview.ownsPresentation(),
                              "the next unsuppressed loop must consume preview ownership");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, canvas()->getFlushCount(),
                                   "the authoritative display owner must be restored exactly once");

    clearObservations();
    runtime.processEarly(2012);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, canvas()->getFlushCount(),
                                   "a consumed preview edge must not restore again");
}

void test_cancelled_preview_waits_through_suppression_then_restores_once() {
    CounterBlinkRuntime runtime;
    mockMillis = 3000;
    runtime.preview.requestHold(1000);
    runtime.preview.cancel();
    clearObservations();

    runtime.processEarly(3001, true, false);
    runtime.processEarly(3002, false, true);
    TEST_ASSERT_TRUE_MESSAGE(runtime.preview.ownsPresentation(),
                             "suppressed loops must preserve the pending restore edge");
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, canvas()->getFlushCount(),
                                   "suppressed loops must not restore the display");

    runtime.processEarly(3003);
    TEST_ASSERT_FALSE(runtime.preview.ownsPresentation());
    TEST_ASSERT_EQUAL_UINT_MESSAGE(1u, canvas()->getFlushCount(),
                                   "the first unsuppressed loop must restore exactly once");

    clearObservations();
    runtime.processEarly(3004);
    TEST_ASSERT_EQUAL_UINT_MESSAGE(0u, canvas()->getFlushCount(),
                                   "a cancelled preview edge must be consumed only once");
}

void test_idle_blink_refresh_does_not_replace_stealth_owner() {
    CounterBlinkRuntime runtime;
    settings.mutableSettings().stealthEnabled = true;
    runtime.counter(0x1E, 0);
    TEST_ASSERT_EQUAL_INT(1, stealthDrawCalls);
    clearObservations();
    TEST_ASSERT_FALSE(runtime.refresh(10096));
    TEST_ASSERT_FALSE(runtime.refresh(10097));
    TEST_ASSERT_FALSE(runtime.refresh(10192));
    runtime.pipeline.refreshBlinkTick(10192); // Defensive direct entry also preserves ownership.
    TEST_ASSERT_EQUAL_INT(1, stealthDrawCalls);
    TEST_ASSERT_TRUE(canvas()->flushSnapshots.empty());
    TEST_ASSERT_EQUAL_STRING("", display.ut_elementCaches().topCounter.lastText);
}

void test_live_v1_counter_blinks_after_taking_stealth_screen() {
    CounterBlinkRuntime runtime;
    settings.mutableSettings().stealthEnabled = true;
    runtime.counter(0x1E, 0);
    TEST_ASSERT_TRUE(display.isStealthScreen());
    runtime.feed(PACKET_ID_ALERT_DATA, {0x11, 0x87, 0x8C, 0xAC, 0, 0x22, 0x80});
    runtime.counter(0x06, 0, 0x22);
    TEST_ASSERT_FALSE(display.isStealthScreen());
    assertCounterBlinkCycle(runtime, "1");
}

void test_live_alp_counter_blinks_after_taking_stealth_screen() {
    CounterBlinkRuntime runtime;
    settings.mutableSettings().stealthEnabled = true;
    runtime.counter(0x1E, 0);
    TEST_ASSERT_TRUE(display.isStealthScreen());
    runtime.alp.testSetEnabled(true);
    runtime.alp.testSetState(AlpState::ALERT_ACTIVE);
    runtime.alp.testOpenSession(AlpGunType::MARKSMAN_ULTRALYTE, false, AlpLaserDirection::FRONT);
    runtime.counter(0x1E, 0);
    TEST_ASSERT_FALSE(runtime.parser.hasAlerts());
    TEST_ASSERT_FALSE(display.isStealthScreen());
    assertCounterBlinkCycle(runtime, "J");
}

void test_connect_settle_suppression_evolves_actual_cards_then_reveals_and_clears() {
    CounterBlinkRuntime runtime;
    runtime.ble.setConnected(true);
    runtime.ble.setConnectBurstSettling(true);
    runtime.feed(PACKET_ID_ALERT_DATA, {0x12, 0x87, 0x8C, 0xAC, 0x00, 0x22, 0x80});
    runtime.feed(PACKET_ID_ALERT_DATA, {0x22, 0x5E, 0x56, 0x00, 0xB8, 0x84, 0x00});
    RenderFrame prepared;
    TEST_ASSERT_TRUE(runtime.pipeline.prepareParsed(10000, prepared));
    TEST_ASSERT_EQUAL_UINT8(1, prepared.cardCount);
    runtime.pipeline.presentPrepared(prepared);
    TEST_ASSERT_EQUAL_INT(0, display.ut_elementCaches().cards.lastDrawnCount);
    TEST_ASSERT_EQUAL_UINT8_MESSAGE(1, prepared.cardCount, "painting does not mutate the frame admitted to voice");
    runtime.ble.setConnectBurstSettling(false);
    mockMillis = 10100;
    runtime.pipeline.presentPrepared(prepared);
    TEST_ASSERT_EQUAL_INT(1, display.ut_elementCaches().cards.lastDrawnCount);
    TEST_ASSERT_EQUAL_UINT32(24150, display.ut_elementCaches().cards.lastDrawnPositions[0].frequency);
    clearObservations();
    runtime.feed(PACKET_ID_ALERT_DATA, {0x11, 0x87, 0x8C, 0xAC, 0x00, 0x22, 0x80}, 10200);
    presentParsedFrame(runtime.pipeline, 10200);
    TEST_ASSERT_EQUAL_INT(0, display.ut_elementCaches().cards.lastDrawnCount);
    TEST_ASSERT_EQUAL_INT(1, canvas()->getFlushCount());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_ble_lamp_clear_and_gapped_table_reach_live_indicators);
    RUN_TEST(test_display_radar_without_detail_paints_in_both_screen_modes_and_restores_frequency);
    RUN_TEST(test_connect_settle_suppression_evolves_actual_cards_then_reveals_and_clears);
    RUN_TEST(test_event0007_new_x_with_unchanged_ka_primary_paints_and_full_flushes);
    RUN_TEST(test_event0010_new_x_with_unchanged_k_primary_paints_and_full_flushes);
    RUN_TEST(test_live_counter_only_change_full_flushes_then_cache_hit_skips);
    RUN_TEST(test_live_pending_draw_full_flushes_even_when_frame_itself_is_unchanged);
    RUN_TEST(test_live_alp_owns_primary_direction_while_v1_radar_keeps_card_direction_geometry);
    RUN_TEST(test_front_to_side_replaces_outgoing_active_paint_before_full_flush);
    RUN_TEST(test_ka_to_x_replaces_outgoing_active_band_before_full_flush);
    RUN_TEST(test_k_primary_keeps_k_label_with_ka_and_ku_cards);
    RUN_TEST(test_ka_primary_keeps_ka_and_k_labels_with_secondary_ku_card);
    RUN_TEST(test_ku_primary_relabels_shared_k_cell_with_k_and_ka_cards);
    RUN_TEST(test_secondary_photo_stays_in_its_card_without_recoloring_ka_primary);
    RUN_TEST(test_secondary_photo_does_not_reclassify_ordinary_k_priority_from_shared_p_counter);
    RUN_TEST(test_photo_priority_owns_primary_color_while_ordinary_alerts_stay_in_cards);
    RUN_TEST(test_non_k_priority_ignores_photo_metadata_in_live_and_persisted_frames);
    RUN_TEST(test_persisted_photo_color_follows_the_saved_row_not_the_shared_p_counter);
    RUN_TEST(test_priority_arrow_disabled_keeps_all_transmitted_directions);
    RUN_TEST(test_priority_arrow_enabled_filters_main_directions_but_keeps_secondary);
    RUN_TEST(test_priority_arrow_enabled_does_not_invent_untransmitted_priority_direction);
    RUN_TEST(test_priority_arrow_enabled_with_no_priority_direction_keeps_main_arrows_inactive);
    RUN_TEST(test_idle_junk_counter_blinks_through_parser_pipeline_and_transfer);
    RUN_TEST(test_idle_steady_counter_does_not_request_extra_transfers);
    RUN_TEST(test_v1_persisted_alert_expires_without_another_detector_packet);
    RUN_TEST(test_zero_volume_warning_advances_after_terminal_idle_without_packets);
    RUN_TEST(test_zero_volume_warning_starts_without_another_packet);
    RUN_TEST(test_zero_volume_warning_keeps_presentation_gates_and_live_priority);
    RUN_TEST(test_zero_volume_warning_exclusions_cancel_pending_refresh);
    RUN_TEST(test_zero_volume_warning_delay_and_active_expiry_cross_clock_wrap);
    RUN_TEST(test_v1_persisted_alert_expiry_restores_stealth_owner);
    RUN_TEST(test_secondary_card_expires_without_packets_while_primary_stays_steady);
    RUN_TEST(test_secondary_card_expiry_waits_for_existing_presentation_gates);
    RUN_TEST(test_zero_secondary_hold_does_not_schedule_an_expiry_refresh);
    RUN_TEST(test_secondary_card_expiry_handles_wrapped_and_zero_deadlines);
    RUN_TEST(test_stealth_transition_cancels_expiry_of_an_alp_owned_v1_card);
    RUN_TEST(test_live_counter_paints_raw_symbol_and_dot_through_blink_cycle);
    RUN_TEST(test_two_spec_alert_rows_reach_primary_and_secondary_direction_geometry);
    RUN_TEST(test_changed_spec_priority_swaps_primary_and_card_without_stale_geometry);
    RUN_TEST(test_spec_image_pair_blinks_k_band_and_front_arrow_through_full_pipeline);
    RUN_TEST(test_ku_primary_uses_physical_k_flash_cadence_through_full_pipeline);
    RUN_TEST(test_idle_counter_blink_respects_splash_preview_and_runtime_gates);
    RUN_TEST(test_disconnected_status_refresh_admission_keeps_presentation_gates_and_cadence);
    RUN_TEST(test_timed_preview_expiry_restores_once_on_the_next_unsuppressed_loop);
    RUN_TEST(test_cancelled_preview_waits_through_suppression_then_restores_once);
    RUN_TEST(test_idle_blink_refresh_does_not_replace_stealth_owner);
    RUN_TEST(test_live_v1_counter_blinks_after_taking_stealth_screen);
    RUN_TEST(test_live_alp_counter_blinks_after_taking_stealth_screen);
    return UNITY_END();
}
