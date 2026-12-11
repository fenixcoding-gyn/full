// SPDX-License-Identifier: GPL-3.0-or-later
/* Standalone host bench shim for waze_nav_vision.cpp. */
#ifndef WOC_CARD_FONT_H
#define WOC_CARD_FONT_H

#include <stddef.h>
#include <stdint.h>

namespace woc {

struct CardGlyph {
    uint16_t cp;
    int16_t adv16;
    int8_t x, y;
    uint8_t w, h;
    uint32_t off;
};

struct CardFont {
    int px, ascent, descent;
    const CardGlyph *glyphs;
    size_t count;
    const uint8_t *bits;
};

const CardFont &card_font_distance();
const CardFont &card_font_road();
const CardGlyph *card_glyph(const CardFont &f, uint32_t cp);
uint8_t card_glyph_px(const CardFont &f, const CardGlyph &g, int x, int y);

}  // namespace woc

#endif
