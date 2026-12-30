/**
 * Call-recording tests for the primary frequency renderer.
 *
 * The radar input is built from the ESP alert-row field layout and decoded by
 * the real PacketParser. Assertions stop at the renderer command boundary;
 * the native font mock does not claim glyph or panel fidelity.
 */

#ifndef DISPLAY_WAVESHARE_349
#define DISPLAY_WAVESHARE_349 1
#endif

#include <unity.h>

#include <algorithm>
#include <cstring>
#include <vector>

// Mocks first so production display headers bind to the recording driver.
#include "../mocks/display_driver.h"
#include "../mocks/Arduino.h"
#include "../mocks/settings.h"

#ifndef ARDUINO
unsigned long mockMillis = 0;
unsigned long mockMicros = 0;
SerialClass Serial;
#endif

// Exercise mute and ALP presentation without adding firmware test hooks.
#define private public
#include "../../src/display.h"
#undef private
#include "../../src/packet_parser.h"

#include "../support/presentation_leaf_fixture.h"

V1Display* g_displayInstance = nullptr;
SettingsManager settings;

V1Display::V1Display() {
    currentPalette_ = ColorThemes::STANDARD();
    currentPalette_.colorMuted = settings.get().colorMuted;
    currentPalette_.colorPersisted = settings.get().colorPersisted;
    g_displayInstance = this;
}
V1Display::~V1Display() = default;

#include "../../src/modules/display/display_frequency.cpp"
#include "../../src/modules/display/display_top_counter.cpp"
#include "../../src/modules/display/display_frequency_digit_atlas.cpp"
#include "../../src/modules/display/display_frequency_raster_cache.cpp"
#include "../../src/packet_parser.cpp"
#include "../../src/packet_parser_alerts.cpp"

// Top-counter font priming is outside this frequency suite.
bool DisplayFontManager::getTopCounterBounds(char, bool, int&, int&) { return false; }

V1Display display;

namespace {

Arduino_Canvas* canvas() {
    return display.testCanvas();
}

OpenFontRender& frequencyFont() {
    return display.ut_fontMgr().segment7;
}

void resetRecordedOutput() {
    canvas()->resetCounters();
    frequencyFont().resetRecordedCalls();
}

AlertData radarAlertFromSpecFields(uint16_t frequencyMHz, uint8_t bandBits, uint8_t directionBits,
                                   uint8_t photoType = 0) {
    // ESP Spec alert row: index/count, frequency MSB/LSB, front/rear RSSI,
    // band+direction, aux0. 0xA0 is a valid K-band strength stimulus.
    std::vector<uint8_t> packet = {
        0xAA, 0xD8, 0xEA, 0x43, 8, 0x11,
        static_cast<uint8_t>(frequencyMHz >> 8), static_cast<uint8_t>(frequencyMHz),
        0xA0, 0x00, static_cast<uint8_t>(bandBits | directionBits), static_cast<uint8_t>(0x80 | photoType)};
    uint8_t checksum = 0;
    for (uint8_t byte : packet) {
        checksum = static_cast<uint8_t>(checksum + byte);
    }
    packet.push_back(checksum);
    packet.push_back(0xAB);

    PacketParser parser;
    TEST_ASSERT_TRUE(parser.parse(packet.data(), packet.size(), 1000));
    TEST_ASSERT_EQUAL_UINT(1, parser.getAlertCount());
    return parser.getPriorityAlert();
}

void assertFrequencyText(const char* expected) {
    TEST_ASSERT_EQUAL_INT(1, frequencyFont().printfCount);
    TEST_ASSERT_EQUAL_STRING(expected, frequencyFont().lastPrinted);
    TEST_ASSERT_GREATER_THAN_UINT_MESSAGE(0u, canvas()->fillRectCalls.size(),
                                          "a changed frequency must clear its previous drawing area");
}

} // namespace

void setUp() {
    settings.mutableSettings() = V1Settings{};
    display.~V1Display();
    new (&display) V1Display();
    display.setTestCanvas(new Arduino_Canvas(SCREEN_WIDTH, SCREEN_HEIGHT, nullptr));
    display.ut_elementCaches() = DisplayElementCaches{};
    display.ut_fontMgr().segment7Ready = true;
    mockMillis = 1000;
    mockMicros = 1000;
    resetRecordedOutput();
}

void tearDown() {}

void test_parsed_k_frequency_is_handed_to_renderer_in_ghz_text() {
    const AlertData alert = radarAlertFromSpecFields(24150, 0x04, 0x20);
    TEST_ASSERT_EQUAL_INT(BAND_K, alert.band);
    TEST_ASSERT_EQUAL_INT(DIR_FRONT, alert.direction);
    TEST_ASSERT_EQUAL_UINT32(24150, alert.frequency);

    display.ut_drawFrequency(testDisplayInputs(settings).context(), alert.frequency, alert.band);

    assertFrequencyText("24.150");
    // The recording font measures the six characters as 246 px.
    TEST_ASSERT_EQUAL_INT(164, frequencyFont().lastCursorX);
    TEST_ASSERT_EQUAL_INT(47, frequencyFont().lastCursorY);
    const auto& clear = canvas()->fillRectCalls.front();
    TEST_ASSERT_EQUAL_INT(39, clear.y);
    TEST_ASSERT_EQUAL_INT(118, clear.y + clear.h); // First row of the cards.
}

void test_laser_zero_and_alp_presentations_are_distinct() {
    display.ut_drawFrequency(testDisplayInputs(settings).context(), 0, BAND_LASER);
    assertFrequencyText("LASER");

    display.ut_elementCaches().frequency.invalidate();
    resetRecordedOutput();
    display.ut_drawFrequency(testDisplayInputs(settings).context(), 0, BAND_NONE);
    assertFrequencyText("--.---");

    display.ut_elementCaches().frequency.invalidate();
    resetRecordedOutput();
    display.ut_drawFrequency(testDisplayInputs(settings).context(), 0, BAND_LASER, "LTI");
    assertFrequencyText("LTI");
}

void test_priority_photo_type_replaces_numeric_frequency_with_its_compact_identity() {
    static constexpr const char* kExpectedLabels[] = {
        "MRCT", "3D", "3DHD", "HALO", "NK7", "EKIN", "RT4",
    };

    for (uint8_t photoType = 1; photoType <= 7; ++photoType) {
        const AlertData alert = radarAlertFromSpecFields(24125, 0x04, 0x20, photoType);
        TEST_ASSERT_EQUAL_UINT8(photoType, alert.photoType);
        display.ut_elementCaches().frequency.invalidate();
        resetRecordedOutput();

        display.ut_drawFrequency(testDisplayInputs(settings).context(), alert.frequency, alert.band, nullptr, alert.photoType);

        assertFrequencyText(kExpectedLabels[photoType - 1]);
    }
}

void test_photo_identity_uses_photo_color_independent_of_numeric_frequency_policy() {
    V1Settings& mutableSettings = settings.mutableSettings();
    const bool originalUseBandColor = mutableSettings.freqUseBandColor;
    const uint16_t originalFrequencyColor = mutableSettings.colorFrequency;
    const uint16_t originalPhotoColor = mutableSettings.colorBandPhoto;
    mutableSettings.freqUseBandColor = false;
    mutableSettings.colorFrequency = 0x1234;
    mutableSettings.colorBandPhoto = 0x780F;

    const AlertData photo = radarAlertFromSpecFields(24125, 0x04, 0x20, 1);
    display.ut_drawFrequency(testDisplayInputs(settings).context(), photo.frequency, photo.band, nullptr, photo.photoType);
    assertFrequencyText("MRCT");
    TEST_ASSERT_EQUAL_HEX16(mutableSettings.colorBandPhoto, display.ut_elementCaches().frequency.lastColor);

    display.ut_elementCaches().frequency.invalidate();
    resetRecordedOutput();
    const AlertData ordinaryK = radarAlertFromSpecFields(24150, 0x04, 0x20);
    display.ut_drawFrequency(testDisplayInputs(settings).context(), ordinaryK.frequency, ordinaryK.band);
    assertFrequencyText("24.150");
    TEST_ASSERT_EQUAL_HEX16(mutableSettings.colorFrequency, display.ut_elementCaches().frequency.lastColor);

    mutableSettings.freqUseBandColor = originalUseBandColor;
    mutableSettings.colorFrequency = originalFrequencyColor;
    mutableSettings.colorBandPhoto = originalPhotoColor;
}

void test_frequency_uses_the_supplied_band_color_after_live_settings_change() {
    settings.mutableSettings().freqUseBandColor = true;
    settings.mutableSettings().colorBandK = 0x07E0;
    // The style view borrows its settings. Keep a separate copy for this paint.
    const SettingsManager captured = settings;
    const auto inputs = testDisplayInputs(captured);
    settings.mutableSettings().colorBandK = 0xF800;

    display.ut_drawFrequency(inputs.context(), 24150, BAND_K);
    TEST_ASSERT_EQUAL_HEX16(0x07E0, display.ut_elementCaches().frequency.lastColor);

    display.ut_drawFrequency(testDisplayInputs(settings).context(), 24150, BAND_K);
    TEST_ASSERT_EQUAL_HEX16(0xF800, display.ut_elementCaches().frequency.lastColor);
}

void test_color_precedence_is_preserved_in_both_font_paths() {
    V1Settings& s = settings.mutableSettings();
    s.colorBandK = 0x07E0;
    s.colorBandL = 0x001F;
    s.colorBandPhoto = 0xFD20;
    s.colorFrequency = 0xF800;
    s.colorAlpDli = 0x780F;
    s.colorAlpLidActive = 0x07FF;
    display.currentPalette_.colorMuted = 0x8410;
    display.currentPalette_.colorPersisted = 0x4208;
    display.currentPalette_.colorGray = 0xC618;

    for (bool useOfr : {true, false}) {
        display.ut_fontMgr().segment7Ready = useOfr;
        display.alpFreqOverride_ = false;
        display.persistedMode_ = false;
        s.freqUseBandColor = true;

        const auto assertColor = [&](uint32_t frequency, Band band, bool muted, uint8_t photoType,
                                     uint16_t expected, const char* reason) {
            display.ut_elementCaches().frequency.invalidate();
            resetRecordedOutput();
            display.drawFrequency(display.ut_resolvePaintStatus(testDisplayInputs(settings).context()), frequency, band, muted, photoType);
            TEST_ASSERT_EQUAL_HEX16_MESSAGE(expected, display.ut_elementCaches().frequency.lastColor, reason);
            TEST_ASSERT_EQUAL_MESSAGE(useOfr, display.ut_elementCaches().frequency.lastUsedOfr, reason);
            TEST_ASSERT_EQUAL_INT_MESSAGE(useOfr ? 1 : 0, frequencyFont().printfCount, reason);
            if (!useOfr) {
                const bool paintedColor = std::any_of(
                    canvas()->fillRoundRectCalls.begin(), canvas()->fillRoundRectCalls.end(),
                    [expected](const auto& call) { return call.color == expected; }) ||
                    std::any_of(canvas()->drawLineCalls.begin(), canvas()->drawLineCalls.end(),
                    [expected](const auto& call) { return call.color == expected; });
                TEST_ASSERT_TRUE_MESSAGE(paintedColor, reason);
            }
        };

        assertColor(24150, BAND_K, false, 0, 0x07E0, "numeric frequency uses band color");
        assertColor(24150, BAND_NONE, false, 0, 0xF800, "missing band uses frequency color");
        assertColor(0, BAND_LASER, false, 0, 0x001F, "laser precedes missing frequency");
        assertColor(0, BAND_LASER, true, 0, 0x8410, "muted laser uses mute color");
        assertColor(0, BAND_NONE, true, 0, 0x8410, "mute precedes missing frequency");
        assertColor(0, BAND_K, false, 1, 0xC618, "missing frequency precedes Photo color");
        assertColor(24125, BAND_K, false, 1, 0xFD20, "Photo precedes band color");
        assertColor(24125, BAND_K, true, 1, 0x8410, "mute precedes Photo color");
        s.freqUseBandColor = false;
        assertColor(24150, BAND_K, false, 0, 0xF800, "numeric frequency uses custom color");
        assertColor(24125, BAND_K, false, 1, 0xFD20, "Photo precedes custom frequency color");

        display.alpFreqOverride_ = true;
        std::strcpy(display.alpFreqText_, "LTI");
        display.alpLidActive_ = true;
        assertColor(0, BAND_LASER, false, 0, 0x07FF, "ALP LID precedes laser and missing frequency");
        display.alpLidActive_ = false;
        assertColor(0, BAND_LASER, false, 0, 0x780F, "ALP DLI precedes laser and missing frequency");
        assertColor(0, BAND_LASER, true, 0, 0x8410, "muted ALP uses mute color");
        display.persistedMode_ = true;
        assertColor(0, BAND_LASER, true, 0, 0x4208, "persisted ALP uses persisted color");
        display.alpFreqOverride_ = false;
        assertColor(24150, BAND_K, true, 0, 0x4208, "persisted radar uses persisted color");
    }
}

void test_unknown_photo_type_stays_visible_without_inventing_a_named_identity() {
    const AlertData alert = radarAlertFromSpecFields(24125, 0x04, 0x20, 15);

    display.ut_drawFrequency(testDisplayInputs(settings).context(), alert.frequency, alert.band, nullptr, alert.photoType);

    assertFrequencyText("P15");

    display.ut_elementCaches().frequency.invalidate();
    resetRecordedOutput();
    display.ut_drawFrequency(testDisplayInputs(settings).context(), 24125, BAND_K, nullptr, DisplayVisualContract::PHOTO_TYPE_UNSPECIFIED);
    assertFrequencyText("PHOTO");
}

void test_photo_metadata_cannot_replace_a_ka_priority_frequency() {
    const AlertData alert = radarAlertFromSpecFields(34700, 0x02, 0x20, 1);
    TEST_ASSERT_EQUAL_INT(BAND_KA, alert.band);

    display.ut_drawFrequency(testDisplayInputs(settings).context(), alert.frequency, alert.band, nullptr, alert.photoType);

    assertFrequencyText("34.700");
}

void test_same_frequency_repaints_when_photo_identity_changes_or_clears() {
    display.ut_drawFrequency(testDisplayInputs(settings).context(), 24125, BAND_K, nullptr, 1);
    assertFrequencyText("MRCT");

    resetRecordedOutput();
    display.ut_drawFrequency(testDisplayInputs(settings).context(), 24125, BAND_K, nullptr, 2);
    assertFrequencyText("3D");

    resetRecordedOutput();
    display.ut_drawFrequency(testDisplayInputs(settings).context(), 24125, BAND_K);
    assertFrequencyText("24.125");
}

void test_atlas_partial_restore_repaints_whole_intersecting_digits_only() {
    DisplayFrequencyDigitAtlas atlas;
    TEST_ASSERT_TRUE(atlas.begin(2, 1));
    // Each glyph spans two logical columns on a one-row rotated canvas.
    uint16_t pixels[12];
    std::fill_n(pixels, 12, 0xFFFF);
    for (uint8_t pos = 0; pos < atlas.kTextPositions; ++pos) {
        for (char digit = '0'; digit <= '9'; ++digit) {
            const char symbol = pos == 2 ? '.' : digit;
            TEST_ASSERT_TRUE(atlas.storeCell(pos, symbol, pos * 2, 0, 2, 1, pixels, 1, 0));
            if (symbol == '.') break;
        }
    }
    TEST_ASSERT_TRUE(atlas.restoreText("24.151", 0x07E0, 0, pixels, 1));
    TEST_ASSERT_TRUE(atlas.restoreTextInRect("24.161", 0xF800, 0, pixels, 1, 9, 0, 1, 1));
    TEST_ASSERT_FALSE(atlas.restoreTextInRect("24.161", 0, 0, pixels, 1, 12, 0, 1, 1));
    atlas.release();
    for (int x = 0; x < 12; ++x) {
        TEST_ASSERT_EQUAL_HEX16(x == 8 || x == 9 ? 0xF800 : 0x07E0, pixels[x]);
    }
}

void test_changed_frequency_clears_and_draws_the_new_digits() {
    const AlertData first = radarAlertFromSpecFields(24150, 0x04, 0x20);
    const AlertData changed = radarAlertFromSpecFields(24151, 0x04, 0x20);
    display.ut_drawFrequency(testDisplayInputs(settings).context(), first.frequency, first.band);
    resetRecordedOutput();

    display.ut_drawFrequency(testDisplayInputs(settings).context(), changed.frequency, changed.band);

    assertFrequencyText("24.151");
}

void test_unchanged_frequency_produces_no_paint_commands() {
    const AlertData alert = radarAlertFromSpecFields(24150, 0x04, 0x20);
    display.ut_drawFrequency(testDisplayInputs(settings).context(), alert.frequency, alert.band);
    resetRecordedOutput();

    display.ut_drawFrequency(testDisplayInputs(settings).context(), alert.frequency, alert.band);

    TEST_ASSERT_EQUAL_INT(0, frequencyFont().printfCount);
    TEST_ASSERT_EQUAL_UINT(0u, canvas()->fillRectCalls.size());
}

void test_font_failure_paints_every_alp_and_photo_label_character() {
    display.ut_fontMgr().segment7Ready = false;
    // Production ALP/Photo abbreviations, including lowercase normalization.
    for (const char* label : {"PL3", "drgEYE", "truSPd", "PL2", "ULtrLt", "StLr", "LALLY", "StLtH",
                              "LASER", "MRCT", "3D", "3DHD", "HALO", "NK7", "EKIN", "RT4",
                              "P8", "P9", "P10", "P11", "P12", "P13", "P14", "P15", "PHOTO", "SCAN"}) {
        for (const char* ch = label; *ch; ++ch) {
            display.ut_elementCaches().frequency.invalidate();
            resetRecordedOutput();
            const char glyph[] = {*ch, 0};
            display.ut_drawFrequency(testDisplayInputs(settings).context(), 0, BAND_LASER, glyph);
            const size_t strokes = canvas()->fillRoundRectCalls.size() + canvas()->drawLineCalls.size() +
                                   canvas()->fillCircleCalls.size();
            TEST_ASSERT_GREATER_THAN_UINT_MESSAGE(0, strokes, glyph);
            TEST_ASSERT_EQUAL_STRING(glyph, display.ut_elementCaches().frequency.lastText);
            TEST_ASSERT_EQUAL_INT(0, frequencyFont().printfCount);
        }
    }
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_font_failure_paints_every_alp_and_photo_label_character);
    RUN_TEST(test_parsed_k_frequency_is_handed_to_renderer_in_ghz_text);
    RUN_TEST(test_laser_zero_and_alp_presentations_are_distinct);
    RUN_TEST(test_priority_photo_type_replaces_numeric_frequency_with_its_compact_identity);
    RUN_TEST(test_photo_identity_uses_photo_color_independent_of_numeric_frequency_policy);
    RUN_TEST(test_frequency_uses_the_supplied_band_color_after_live_settings_change);
    RUN_TEST(test_color_precedence_is_preserved_in_both_font_paths);
    RUN_TEST(test_unknown_photo_type_stays_visible_without_inventing_a_named_identity);
    RUN_TEST(test_photo_metadata_cannot_replace_a_ka_priority_frequency);
    RUN_TEST(test_same_frequency_repaints_when_photo_identity_changes_or_clears);
    RUN_TEST(test_atlas_partial_restore_repaints_whole_intersecting_digits_only);
    RUN_TEST(test_changed_frequency_clears_and_draws_the_new_digits);
    RUN_TEST(test_unchanged_frequency_produces_no_paint_commands);
    return UNITY_END();
}
