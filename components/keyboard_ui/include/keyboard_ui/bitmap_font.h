#ifndef BITMAP_FONT_H
#define BITMAP_FONT_H

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace epaper_font {

struct GlyphBitmap {
    uint32_t codepoint;
    uint32_t bitmap_offset;
    uint16_t bitmap_byte_count;
    uint8_t width;
    uint8_t height;
    int16_t bearing_x;
    int16_t bearing_y;
    uint8_t advance;
};

// Glyph tables are sorted by code point (ASCII first, then Cyrillic), so lookup is a
// binary search and the table can cover non-contiguous ranges such as Latin + Cyrillic.
struct BitmapFont {
    const char* name;
    uint16_t glyph_count;
    uint8_t line_height;
    uint8_t ascent;
    const GlyphBitmap* glyphs;
    const uint8_t* bitmaps;
};

// Decodes one UTF-8 code point at `index` and advances `index` past it. Malformed
// bytes decode as a single replacement code point and consume one byte.
uint32_t DecodeUtf8(std::string_view text, size_t& index);

// Returns the glyph for `codepoint`, or nullptr when the font has no such glyph.
// Callers skip unmapped code points (emoji, rare symbols) instead of drawing '?'.
const GlyphBitmap* FindGlyph(const BitmapFont& font, uint32_t codepoint);
int MeasureText(const BitmapFont& font, std::string_view text, int tracking = 0);

}  // namespace epaper_font

#endif  // BITMAP_FONT_H
