#include "font.h"
#include "font8x16.h"

_Static_assert(FONT8X16_HEIGHT == FONT_H, "font8x16.h is not 16 rows high: run get-deps.sh again");

const uint8_t *font_glyph(char c) {
    uint8_t i = (uint8_t)c;
    return font8x16[i < 128 ? i : '?'];
}
