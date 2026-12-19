#include "settings_types.h"

#include "../../display.h"
#include "config.h"
#include "display_layout.h"
#include "display_draw.h"
#include "display_dirty_flags.h"
#include "display_palette.h"
#include "display_text.h"
#include "display_segments.h"
#include "display_flush.h"
#include "display_font_manager.h"
#include "v1simple_logo.h"
#include <cstring>
#include <esp_heap_caps.h>

using namespace DisplaySegments;
using DisplayLayout::PRIMARY_ZONE_HEIGHT;

void V1Display::showDisconnected(const ResolvedPaintStatus& paint) {
    drawBaseFrame(paint);
    drawStatusText("Disconnected", 0xF800); // Red
    drawWiFiIndicator(paint);
    drawBatteryIndicator(paint);
}

void V1Display::showMaintenanceStatus(const char* message) {
    TFT_CALL(fillScreen)(PALETTE_BG);
    GFX_setTextDatum(MC_DATUM);
    TFT_CALL(setTextSize)(3);
    TFT_CALL(setTextColor)(PALETTE_TEXT, PALETTE_BG);
    GFX_drawString(tft_, message, SCREEN_WIDTH / 2, SCREEN_HEIGHT / 2);
    currentScreen_ = ScreenMode::Maintenance;
    DISPLAY_FLUSH();
}

void V1Display::showMaintenanceMode(const ResolvedPaintStatus& paint, const char* ipAddress, bool stationMode) {
    dirty_.multiAlert = true;
    persistedMode_ = false;
    drawnRegion_.reset();

    drawBaseFrame(paint);

    GFX_setTextDatum(MC_DATUM);

    TFT_CALL(setTextSize)(3);
    TFT_CALL(setTextColor)(0x07FF, PALETTE_BG); // Cyan
    GFX_drawString(tft_, "MAINTENANCE MODE", SCREEN_WIDTH / 2, 48);

    const bool hasIp = ipAddress && ipAddress[0] != '\0' && std::strcmp(ipAddress, "0.0.0.0") != 0;

    TFT_CALL(setTextSize)(2);
    TFT_CALL(setTextColor)(PALETTE_TEXT, PALETTE_BG);
    const char* label = !hasIp ? "Waiting for WiFi" : (stationMode ? "Browse to:" : "Join WiFi, then browse to:");
    GFX_drawString(tft_, label, SCREEN_WIDTH / 2, 84);

    if (hasIp) {
        TFT_CALL(setTextSize)(3);
        TFT_CALL(setTextColor)(0x07E0, PALETTE_BG); // Green
        GFX_drawString(tft_, ipAddress, SCREEN_WIDTH / 2, 118);
    }

    // PALETTE_GRAY is too dark on black for the exit hint.
    TFT_CALL(setTextSize)(2);
    TFT_CALL(setTextColor)(0x7BEF, PALETTE_BG); // Mid-grey
    GFX_drawString(tft_, "Hold BOOT 4s to exit", SCREEN_WIDTH / 2, 150);

    drawWiFiIndicator(paint);
    drawBatteryIndicator(paint);

    lastState_ = DisplayState();
    currentScreen_ = ScreenMode::Maintenance;

    DISPLAY_FLUSH();
}

void V1Display::showResting(const ResolvedPaintStatus& paint, bool forceRedraw) {
    dirty_.multiAlert = true;

    // Preserve the connected-mode indicator; image2 is the blink off-phase.
    char savedBogeyChar = lastState_.bogeyCounterChar;
    bool savedBogeyDot = lastState_.bogeyCounterDot;

    bool paletteChanged = (lastRestingPaletteRevision_ != paletteRevision_);
    bool screenChanged = (currentScreen_ != ScreenMode::Resting);

    if (forceRedraw || screenChanged || paletteChanged) {
        drawBaseFrame(paint);

        char topChar = '0';
        bool topDot = true;
        if (paint.context.status.ble.v1Connected && savedBogeyChar != 0) {
            topChar = savedBogeyChar;
            topDot = savedBogeyDot;
        }
        drawTopCounterPair(paint, topChar, false, topDot);

        drawBandIndicators(paint, 0, false);

        drawVerticalSignalBars(paint, 0, 0, BAND_KA, false);

        drawDirectionArrow(paint, DIR_NONE, false);

        drawFrequency(paint, 0, BAND_NONE);

        drawMuteIcon(false);
        drawObdIndicator(paint);
        drawAlpIndicator(paint);

        drawProfileIndicator(paint);

        // Prevent stale live-alert cards from surviving the resting screen.
        AlertData emptyPriority;
        drawSecondaryAlertCards(paint, nullptr, 0, emptyPriority, false);

        lastRestingPaletteRevision_ = paletteRevision_;

        currentScreen_ = ScreenMode::Resting;

        DISPLAY_FLUSH();
    } else if (!elementCaches_.profile.matches(paint)) {
        drawProfileIndicator(paint);
        // Leaf-renderer regions include restored battery pixels that a static
        // profile rectangle can miss when geometry moves.
        if (!drawnRegion_.empty()) {
            flushRegion(drawnRegion_.x(), drawnRegion_.y(), drawnRegion_.w(), drawnRegion_.h());
            drawnRegion_.reset();
        }
    }

    lastState_ = DisplayState();

}

void V1Display::forceNextRedraw() {
    lastState_ = DisplayState();
    currentScreen_ = ScreenMode::Unknown;
    resetChangeTracking();
}

void V1Display::resetChangeTracking() {
    dirty_.resetTracking = true;
}

void V1Display::showScanning(const ResolvedPaintStatus& paint, bool forceRedraw) {
    dirty_.multiAlert = true;

    const V1Settings& s = paint.context.style.settings;

    if (!forceRedraw && currentScreen_ == ScreenMode::Scanning && !dirty_.resetTracking &&
        lastScanningPaletteRevision_ == paletteRevision_) {
        // SCAN keeps the primary area, but its status badges still follow the
        // current sources. Retain pending external draws in the same transfer.
        drawWiFiIndicator(paint);
        drawBatteryIndicator(paint);
        drawBLEProxyIndicator(paint);
        drawObdIndicator(paint);
        drawGpsIndicator(paint);
        drawAlpIndicator(paint);
        drawProfileIndicator(paint);
        if (!drawnRegion_.empty()) {
            // This panel can leave changed pixels stale after partial transfers.
            // Use the same full-frame delivery as changed live/idle screens.
            DISPLAY_FLUSH();
            drawnRegion_.reset();
        }
        return;
    }

    drawBaseFrame(paint);

    drawTopCounter(paint, '0', false, true);
    drawBandIndicators(paint, 0, false);
    drawVerticalSignalBars(paint, 0, 0, BAND_KA, false);
    drawDirectionArrow(paint, DIR_NONE, false);
    drawMuteIcon(false);
    drawWiFiIndicator(paint);
    drawBatteryIndicator(paint);
    drawObdIndicator(paint);
    drawGpsIndicator(paint);
    drawAlpIndicator(paint);
    drawProfileIndicator(paint);

    const char* text = "SCAN";
    if (fontMgr_.segment7Ready) {
        const int fontSize = DisplayLayout::FREQUENCY_OFR_FONT_SIZE;
        const int leftMargin = DisplayLayout::FREQUENCY_OFR_LEFT_MARGIN;
        const int y = DisplayLayout::frequencyOfrY();
        const int maxWidth = DisplayLayout::frequencyOfrMaxWidth();

        FT_BBox bbox = fontMgr_.segment7.calculateBoundingBox(0, 0, fontSize, Align::Left, Layout::Horizontal, text);
        const int glyphXMin = static_cast<int>(bbox.xMin);
        const int glyphXMax = static_cast<int>(bbox.xMax);
        const int textWidth = glyphXMax - glyphXMin;
        int x = leftMargin + (maxWidth - textWidth) / 2;
        if (x < leftMargin)
            x = leftMargin;

        constexpr int kClearPadPx = 12;
        int clearLeft = x + glyphXMin - kClearPadPx;
        if (clearLeft < DisplayLayout::kFrequencyZoneRect.x) {
            clearLeft = DisplayLayout::kFrequencyZoneRect.x;
        }
        int clearRight = x + glyphXMax + kClearPadPx;
        const int clearMaxX = DisplayLayout::kFrequencyZoneRect.x + DisplayLayout::kFrequencyZoneRect.w;
        if (clearRight > clearMaxX)
            clearRight = clearMaxX;
        const int clearY = y - 8;
        int clearH = fontSize + 16;
        if (clearY + clearH > DisplayLayout::CONTENT_BOTTOM_Y) {
            clearH = DisplayLayout::CONTENT_BOTTOM_Y - clearY;
        }
        if (clearRight > clearLeft && clearH > 0) {
            FILL_RECT(clearLeft, clearY, clearRight - clearLeft, clearH, PALETTE_BG);
        }

        const Rgb888 bg = rgb565ToRgb888(PALETTE_BG);
        const Rgb888 fg = rgb565ToRgb888(s.colorBandKa);
        fontMgr_.segment7.setBackgroundColor(bg.r, bg.g, bg.b);
        fontMgr_.segment7.setFontSize(fontSize);
        fontMgr_.segment7.setFontColor(fg.r, fg.g, fg.b);
        fontMgr_.segment7.setCursor(x, y);
        fontMgr_.segment7.printf("%s", text);
    } else {
        const float scale = DisplayLayout::FREQUENCY_FALLBACK_SCALE;
        SegMetrics m = segMetrics(scale);
        const int y = DisplayLayout::frequencyFallbackY(m.digitH);
        const int width = measureSevenSegmentText(text, scale); // Same geometry for 14-seg

        const int leftMargin = DisplayLayout::FREQUENCY_FALLBACK_LEFT_MARGIN;
        const int maxWidth = DisplayLayout::frequencyFallbackMaxWidth();
        int x = leftMargin + (maxWidth - width) / 2;
        if (x < leftMargin)
            x = leftMargin;

        FILL_RECT(x - 4, y - 4, width + 8, m.digitH + 8, PALETTE_BG);
        draw14SegmentText(text, x, y, scale, s.colorBandKa, PALETTE_BG);
    }

    lastState_ = DisplayState();

    DISPLAY_FLUSH();

    drawnRegion_.reset();
    dirty_.resetTracking = false;
    currentScreen_ = ScreenMode::Scanning;
    lastScanningPaletteRevision_ = paletteRevision_;
}

void V1Display::showBootSplash(const ResolvedPaintStatus& paint) {
    const unsigned long splashStartMs = millis();
    drawBaseFrame(paint);

    // RLE rows decode sequentially; one PSRAM-backed blit avoids 172 fixed-cost
    // draw calls. The buffer is freed before backlight enable.
    const unsigned long logoStartMs = millis();
    constexpr size_t kLogoPixelCount =
        static_cast<size_t>(V1SIMPLE_LOGO_WIDTH) * static_cast<size_t>(V1SIMPLE_LOGO_HEIGHT);
    constexpr size_t kLogoBytes = kLogoPixelCount * sizeof(uint16_t);
    uint16_t* logoBuffer = static_cast<uint16_t*>(heap_caps_malloc(kLogoBytes, MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM));
    if (logoBuffer) {
        for (int sy = 0; sy < V1SIMPLE_LOGO_HEIGHT; sy++) {
            decodeV1SimpleLogoRow(static_cast<uint16_t>(sy),
                                  logoBuffer + static_cast<size_t>(sy) * V1SIMPLE_LOGO_WIDTH);
        }
        TFT_CALL(draw16bitRGBBitmap)(0, 0, logoBuffer, V1SIMPLE_LOGO_WIDTH, V1SIMPLE_LOGO_HEIGHT);
        heap_caps_free(logoBuffer);
    } else {
        // Keep the splash functional if PSRAM allocation fails.
        uint16_t rowBuffer[V1SIMPLE_LOGO_WIDTH];
        for (int sy = 0; sy < V1SIMPLE_LOGO_HEIGHT; sy++) {
            decodeV1SimpleLogoRow(static_cast<uint16_t>(sy), rowBuffer);
            TFT_CALL(draw16bitRGBBitmap)(0, sy, rowBuffer, V1SIMPLE_LOGO_WIDTH, 1);
        }
    }
    const unsigned long logoMs = millis() - logoStartMs;

    GFX_setTextDatum(BR_DATUM);
    TFT_CALL(setTextSize)(2);
    TFT_CALL(setTextColor)(0x7BEF, PALETTE_BG); // Gray text (mid-gray RGB565)
    GFX_drawString(tft_, "v" FIRMWARE_VERSION, SCREEN_WIDTH - 8, SCREEN_HEIGHT - 6);

    const unsigned long flushStartMs = millis();
    DISPLAY_FLUSH();
    const unsigned long flushMs = millis() - flushStartMs;

    setBrightness(255);
    Serial.println("Backlight ON (post-splash, inverted)");
    Serial.printf("[BootTiming] splash total=%lu logo=%lu flush=%lu\n", millis() - splashStartMs, logoMs, flushMs);
}

void V1Display::showShutdown(const ResolvedPaintStatus& paint) {
    TFT_CALL(fillScreen)(PALETTE_BG);

    GFX_setTextDatum(MC_DATUM);
    TFT_CALL(setTextSize)(3);
    TFT_CALL(setTextColor)(PALETTE_TEXT, PALETTE_BG);
    GFX_drawString(tft_, "GOODBYE", SCREEN_WIDTH / 2, SCREEN_HEIGHT / 2 - 20);

    TFT_CALL(setTextSize)(2);
    TFT_CALL(setTextColor)(PALETTE_GRAY, PALETTE_BG);
    GFX_drawString(tft_, "Powering off...", SCREEN_WIDTH / 2, SCREEN_HEIGHT / 2 + 20);

    DISPLAY_FLUSH();
}

void V1Display::showLowBattery(const ResolvedPaintStatus& paint) {
    TFT_CALL(fillScreen)(PALETTE_BG);

    const int battW = 120;
    const int battH = 60;
    const int battX = (SCREEN_WIDTH - battW) / 2;
    const int battY = (SCREEN_HEIGHT - battH) / 2 - 20;
    const int capW = 12;
    const int capH = 24;

    uint16_t redColor = 0xF800;
    DRAW_RECT(battX, battY, battW, battH, redColor);
    FILL_RECT(battX + battW, battY + (battH - capH) / 2, capW, capH, redColor);

    const int padding = 8;
    FILL_RECT(battX + padding, battY + padding, 20, battH - 2 * padding, redColor);

    GFX_setTextDatum(MC_DATUM);
    TFT_CALL(setTextSize)(2);
    TFT_CALL(setTextColor)(redColor, PALETTE_BG);
    GFX_drawString(tft_, "LOW BATTERY", SCREEN_WIDTH / 2, battY + battH + 30);

    DISPLAY_FLUSH();
}

void V1Display::showStealth(const ResolvedPaintStatus& paint, float speedMph, bool speedValid) {
    dirty_.multiAlert = true;
    persistedMode_ = false;

    const bool displaySpeedValid = speedValid && speedMph >= 0.0f;
    const int roundedSpeedMph = displaySpeedValid ? static_cast<int>(speedMph + 0.5f) : -1;

    // Pending external draws require a full stealth repaint before cache skipping.
    const bool hadPendingExternalDraws = !drawnRegion_.empty();
    drawnRegion_.reset();

    if (currentScreen_ == ScreenMode::Stealth && !dirty_.resetTracking && !hadPendingExternalDraws &&
        lastStealthPaletteRevision_ == paletteRevision_ && lastStealthSpeedValid_ == displaySpeedValid &&
        lastStealthRoundedMph_ == roundedSpeedMph) {
        return;
    }

    TFT_CALL(fillScreen)(PALETTE_BG);

    char speedText[16];
    if (displaySpeedValid) {
        snprintf(speedText, sizeof(speedText), "%d MPH", roundedSpeedMph);
    } else {
        snprintf(speedText, sizeof(speedText), "-- MPH");
    }

    GFX_setTextDatum(MC_DATUM);
    TFT_CALL(setTextSize)(10);
    TFT_CALL(setTextColor)(0xFFFF, PALETTE_BG);
    GFX_drawString(tft_, speedText, SCREEN_WIDTH / 2, SCREEN_HEIGHT / 2);
    drawObdPairFeedback();

    DISPLAY_FLUSH();

    dirty_.resetTracking = false;
    currentScreen_ = ScreenMode::Stealth;
    lastStealthPaletteRevision_ = paletteRevision_;
    lastStealthSpeedValid_ = displaySpeedValid;
    lastStealthRoundedMph_ = roundedSpeedMph;
}

void V1Display::showDisconnected(const DisplayPaintContext& context) {
    const ResolvedPaintStatus paint = resolvePaintStatus(context, nullptr);
    showDisconnected(paint);
}

void V1Display::showMaintenanceMode(const DisplayPaintContext& context, const char* ipAddress, bool stationMode) {
    const ResolvedPaintStatus paint = resolvePaintStatus(context, nullptr);
    showMaintenanceMode(paint, ipAddress, stationMode);
}

void V1Display::showResting(const DisplayPaintContext& context, bool forceRedraw) {
    const ResolvedPaintStatus paint = resolvePaintStatus(context, nullptr);
    showResting(paint, forceRedraw);
}

void V1Display::showScanning(const DisplayPaintContext& context, bool forceRedraw) {
    // SCAN is the explicit empty-alert presentation, including after ALP expiry.
    setAlpLaserEvent(AlpLaserEvent{});
    const ResolvedPaintStatus paint = resolvePaintStatus(context, nullptr);
    showScanning(paint, forceRedraw);
}

void V1Display::showStealth(const DisplayPaintContext& context, float speedMph, bool speedValid) {
    const ResolvedPaintStatus paint = resolvePaintStatus(context, nullptr);
    showStealth(paint, speedMph, speedValid);
}

void V1Display::showBootSplash(const DisplayPaintContext& context) {
    const ResolvedPaintStatus paint = resolvePaintStatus(context, nullptr);
    showBootSplash(paint);
}

void V1Display::showShutdown(const DisplayPaintContext& context) {
    const ResolvedPaintStatus paint = resolvePaintStatus(context, nullptr);
    showShutdown(paint);
}

void V1Display::showLowBattery(const DisplayPaintContext& context) {
    const ResolvedPaintStatus paint = resolvePaintStatus(context, nullptr);
    showLowBattery(paint);
}
