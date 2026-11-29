#pragma once

#include <cstdint>

#include "device/drivers/display.hpp"

/**
 * A 128x64 one-bit frame DataPet draws into, then hands to the display as one XBM image.
 * Shapes, sprites and the 3x5 font all draw here, so the shared display driver needs
 * nothing new. Coordinates outside the frame are clipped.
 */
class DataPetCanvas {
public:
    static constexpr int WIDTH = 128;
    static constexpr int HEIGHT = 64;
    static constexpr int ROW_BYTES = WIDTH / 8;

    void clear();
    void setPixel(int x, int y, bool on = true);
    bool getPixel(int x, int y) const;

    void hline(int x, int y, int w, bool on = true);
    void vline(int x, int y, int h, bool on = true);
    void fillRect(int x, int y, int w, int h, bool on = true);
    void drawRect(int x, int y, int w, int h, bool on = true);
    /** Flips every pixel in the rectangle; used for menu highlights and flashes. */
    void invertRect(int x, int y, int w, int h);

    void drawEllipse(int cx, int cy, int rx, int ry, bool on = true);
    void fillEllipse(int cx, int cy, int rx, int ry, bool on = true);

    /** Draws the set bits of an XBM image (rows of (w+7)/8 bytes, bit 0 leftmost). */
    void blitXbm(const uint8_t* bits, int w, int h, int x, int y);

    /** Draws @p text in the 3x5 font with its top-left at (x, y). @return the width drawn. */
    int drawText(const char* text, int x, int y, int scale = 1, bool on = true);
    void drawTextCentered(const char* text, int y, int scale = 1, bool on = true);
    static int textWidth(const char* text, int scale = 1);

    /**
     * Word-wraps @p text into lines at most @p maxWidth wide, centred on the screen.
     * @return the number of lines drawn (at most @p maxLines).
     */
    int drawWrappedCentered(const char* text, int y, int maxWidth, int scale, int maxLines);

    /** Clears the screen, draws the frame and sends it. */
    void present(Display* display) const;

private:
    void drawGlyph(char c, int x, int y, int scale, bool on);

    uint8_t bits[ROW_BYTES * HEIGHT] = {};
};
