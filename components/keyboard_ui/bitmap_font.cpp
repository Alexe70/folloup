#include "keyboard_ui/bitmap_font.h"

#include <algorithm>

namespace epaper_font {

uint32_t DecodeUtf8(std::string_view text, size_t& index) {
    if (index >= text.size()) {
        return 0;
    }

    const unsigned char lead = static_cast<unsigned char>(text[index]);
    if (lead < 0x80) {
        ++index;
        return lead;
    }

    size_t length = 1;
    uint32_t codepoint = lead;
    if ((lead & 0xE0) == 0xC0) {
        length = 2;
        codepoint = lead & 0x1FU;
    } else if ((lead & 0xF0) == 0xE0) {
        length = 3;
        codepoint = lead & 0x0FU;
    } else if ((lead & 0xF8) == 0xF0) {
        length = 4;
        codepoint = lead & 0x07U;
    } else {
        // Continuation byte or invalid lead: skip it.
        ++index;
        return 0xFFFD;
    }

    if (index + length > text.size()) {
        ++index;
        return 0xFFFD;
    }
    for (size_t offset = 1; offset < length; ++offset) {
        const unsigned char continuation = static_cast<unsigned char>(text[index + offset]);
        if ((continuation & 0xC0) != 0x80) {
            ++index;
            return 0xFFFD;
        }
        codepoint = (codepoint << 6) | (continuation & 0x3FU);
    }

    index += length;
    return codepoint;
}

const GlyphBitmap* FindGlyph(const BitmapFont& font, uint32_t codepoint) {
    size_t low = 0;
    size_t high = font.glyph_count;
    while (low < high) {
        const size_t mid = low + (high - low) / 2;
        const uint32_t mid_codepoint = font.glyphs[mid].codepoint;
        if (mid_codepoint == codepoint) {
            return &font.glyphs[mid];
        }
        if (mid_codepoint < codepoint) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    return nullptr;
}

int MeasureText(const BitmapFont& font, std::string_view text, int tracking) {
    int width = 0;
    bool first = true;

    size_t index = 0;
    while (index < text.size()) {
        const uint32_t codepoint = DecodeUtf8(text, index);
        if (codepoint == '\r' || codepoint == '\n' || codepoint == 0) {
            break;
        }
        const GlyphBitmap* glyph = FindGlyph(font, codepoint);
        if (glyph == nullptr) {
            continue;
        }
        if (!first) {
            width += std::max(tracking, 0);
        }
        width += glyph->advance;
        first = false;
    }

    return width;
}

}  // namespace epaper_font
