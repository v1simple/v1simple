#pragma once

// Drawing wrappers expect each call site to provide `tft_`.

#include "display_driver.h"

inline uint16_t dimColor(uint16_t c, uint8_t scalePercent = 60) {
    uint8_t r = (c >> 11) & 0x1F;
    uint8_t g = (c >> 5) & 0x3F;
    uint8_t b = c & 0x1F;
    r = (r * scalePercent) / 100;
    g = (g * scalePercent) / 100;
    b = (b * scalePercent) / 100;
    return (r << 11) | (g << 5) | b;
}

#define TFT_CALL(method) tft_->method

#define FILL_RECT(x, y, w, h, color) TFT_CALL(fillRect)((x), (y), (w), (h), (color))
#define DRAW_RECT(x, y, w, h, color) TFT_CALL(drawRect)((x), (y), (w), (h), (color))
#define FILL_ROUND_RECT(x, y, w, h, r, color) TFT_CALL(fillRoundRect)((x), (y), (w), (h), (r), (color))
#define DRAW_ROUND_RECT(x, y, w, h, r, color) TFT_CALL(drawRoundRect)((x), (y), (w), (h), (r), (color))
#define FILL_CIRCLE(x, y, r, color) TFT_CALL(fillCircle)((x), (y), (r), (color))
#define FILL_TRIANGLE(x0, y0, x1, y1, x2, y2, color) \
    TFT_CALL(fillTriangle)((x0), (y0), (x1), (y1), (x2), (y2), (color))
#define DRAW_LINE(x0, y0, x1, y1, color) TFT_CALL(drawLine)((x0), (y0), (x1), (y1), (color))
