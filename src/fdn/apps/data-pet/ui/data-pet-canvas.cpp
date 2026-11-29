#include "apps/data-pet/ui/data-pet-canvas.hpp"
#include "apps/data-pet/ui/data-pet-font.hpp"

#include <cstring>

namespace {

constexpr int GLYPH_ADVANCE = DataPetFont::GLYPH_WIDTH + 1;

char normalise(char c) {
    if (c >= 'a' && c <= 'z') {
        return static_cast<char>(c - 'a' + 'A');
    }
    if (c < DataPetFont::FIRST || c > DataPetFont::LAST) {
        return '?';
    }
    return c;
}

}  // namespace

void DataPetCanvas::clear() {
    std::memset(bits, 0, sizeof(bits));
}

void DataPetCanvas::setPixel(int x, int y, bool on) {
    if (x < 0 || y < 0 || x >= WIDTH || y >= HEIGHT) {
        return;
    }
    uint8_t& byte = bits[y * ROW_BYTES + x / 8];
    const uint8_t mask = static_cast<uint8_t>(1u << (x % 8));
    byte = on ? static_cast<uint8_t>(byte | mask) : static_cast<uint8_t>(byte & ~mask);
}

bool DataPetCanvas::getPixel(int x, int y) const {
    if (x < 0 || y < 0 || x >= WIDTH || y >= HEIGHT) {
        return false;
    }
    return (bits[y * ROW_BYTES + x / 8] >> (x % 8)) & 1u;
}

void DataPetCanvas::hline(int x, int y, int w, bool on) {
    for (int i = 0; i < w; ++i) {
        setPixel(x + i, y, on);
    }
}

void DataPetCanvas::vline(int x, int y, int h, bool on) {
    for (int i = 0; i < h; ++i) {
        setPixel(x, y + i, on);
    }
}

void DataPetCanvas::fillRect(int x, int y, int w, int h, bool on) {
    for (int row = 0; row < h; ++row) {
        hline(x, y + row, w, on);
    }
}

void DataPetCanvas::drawRect(int x, int y, int w, int h, bool on) {
    if (w <= 0 || h <= 0) {
        return;
    }
    hline(x, y, w, on);
    hline(x, y + h - 1, w, on);
    vline(x, y, h, on);
    vline(x + w - 1, y, h, on);
}

void DataPetCanvas::invertRect(int x, int y, int w, int h) {
    for (int row = y; row < y + h; ++row) {
        for (int col = x; col < x + w; ++col) {
            setPixel(col, row, !getPixel(col, row));
        }
    }
}

void DataPetCanvas::drawEllipse(int cx, int cy, int rx, int ry, bool on) {
    if (rx <= 0 || ry <= 0) {
        setPixel(cx, cy, on);
        return;
    }
    // (dx/rx)^2 + (dy/ry)^2 <= 1 in integers; the outline is every inside pixel
    // with an outside neighbour.
    auto inside = [rx, ry](int dx, int dy) {
        return dx * dx * ry * ry + dy * dy * rx * rx <= rx * rx * ry * ry;
    };
    for (int dy = -ry; dy <= ry; ++dy) {
        for (int dx = -rx; dx <= rx; ++dx) {
            if (inside(dx, dy) && (!inside(dx + 1, dy) || !inside(dx - 1, dy) ||
                                   !inside(dx, dy + 1) || !inside(dx, dy - 1))) {
                setPixel(cx + dx, cy + dy, on);
            }
        }
    }
}

void DataPetCanvas::fillEllipse(int cx, int cy, int rx, int ry, bool on) {
    if (rx <= 0 || ry <= 0) {
        setPixel(cx, cy, on);
        return;
    }
    for (int dy = -ry; dy <= ry; ++dy) {
        for (int dx = -rx; dx <= rx; ++dx) {
            // Inside when (dx/rx)^2 + (dy/ry)^2 <= 1, in integers.
            if (dx * dx * ry * ry + dy * dy * rx * rx <= rx * rx * ry * ry) {
                setPixel(cx + dx, cy + dy, on);
            }
        }
    }
}

void DataPetCanvas::blitXbm(const uint8_t* image, int w, int h, int x, int y) {
    if (image == nullptr) {
        return;
    }
    const int rowBytes = (w + 7) / 8;
    for (int row = 0; row < h; ++row) {
        for (int col = 0; col < w; ++col) {
            if ((image[row * rowBytes + col / 8] >> (col % 8)) & 1u) {
                setPixel(x + col, y + row, true);
            }
        }
    }
}

void DataPetCanvas::drawGlyph(char c, int x, int y, int scale, bool on) {
    const uint8_t* rows = DataPetFont::GLYPHS[normalise(c) - DataPetFont::FIRST];
    for (int row = 0; row < DataPetFont::GLYPH_HEIGHT; ++row) {
        for (int col = 0; col < DataPetFont::GLYPH_WIDTH; ++col) {
            if ((rows[row] >> (DataPetFont::GLYPH_WIDTH - 1 - col)) & 1u) {
                fillRect(x + col * scale, y + row * scale, scale, scale, on);
            }
        }
    }
}

int DataPetCanvas::drawText(const char* text, int x, int y, int scale, bool on) {
    if (text == nullptr) {
        return 0;
    }
    int cursor = x;
    for (const char* c = text; *c != '\0'; ++c) {
        drawGlyph(*c, cursor, y, scale, on);
        cursor += GLYPH_ADVANCE * scale;
    }
    return textWidth(text, scale);
}

void DataPetCanvas::drawTextCentered(const char* text, int y, int scale, bool on) {
    drawText(text, (WIDTH - textWidth(text, scale)) / 2, y, scale, on);
}

int DataPetCanvas::textWidth(const char* text, int scale) {
    if (text == nullptr || *text == '\0') {
        return 0;
    }
    // No spacing column after the last glyph.
    return static_cast<int>(std::strlen(text)) * GLYPH_ADVANCE * scale - scale;
}

int DataPetCanvas::drawWrappedCentered(const char* text, int y, int maxWidth, int scale, int maxLines) {
    if (text == nullptr) {
        return 0;
    }
    const int maxChars = (maxWidth + scale) / (GLYPH_ADVANCE * scale);
    if (maxChars <= 0) {
        return 0;
    }
    const int lineHeight = (DataPetFont::GLYPH_HEIGHT + 2) * scale;
    char line[64];
    int lines = 0;
    const char* cursor = text;
    while (*cursor != '\0' && lines < maxLines) {
        while (*cursor == ' ') {
            ++cursor;
        }
        const int remaining = static_cast<int>(std::strlen(cursor));
        if (remaining == 0) {
            break;
        }
        int take = remaining <= maxChars ? remaining : maxChars;
        if (take < remaining) {
            // Break at the last space that fits; a word longer than the line is cut.
            int space = take;
            while (space > 0 && cursor[space] != ' ') {
                --space;
            }
            if (space > 0) {
                take = space;
            }
        }
        if (take >= static_cast<int>(sizeof(line))) {
            take = static_cast<int>(sizeof(line)) - 1;
        }
        std::memcpy(line, cursor, static_cast<size_t>(take));
        line[take] = '\0';
        drawTextCentered(line, y + lines * lineHeight, scale);
        cursor += take;
        ++lines;
    }
    return lines;
}

void DataPetCanvas::present(Display* display) const {
    if (display == nullptr) {
        return;
    }
    display->invalidateScreen()
        ->drawImage(Image(bits, WIDTH, HEIGHT, 0, 0), 0, 0)
        ->render();
}
