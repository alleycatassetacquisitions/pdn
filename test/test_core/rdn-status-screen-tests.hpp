#pragma once

#include <gtest/gtest.h>
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "device/drivers/display.hpp"
#include "ui/status-screen.hpp"

// The RDN's status screen: it shows the node id and the two counts, redraws only
// when a number changes, and holds redraws to its minimum interval.

namespace RdnStatusScreenTest {

/**
 * A display that records each frame as the strings drawn between a clear and a
 * render. The native display driver keeps only its last four strings, fewer than
 * one frame of this screen.
 */
class RecordingDisplay : public Display {
public:
    /** One drawn string and where it was put. */
    struct Text {
        std::string text;
        int x;
        int baseline;
    };

    /** Starts a new frame. */
    Display* invalidateScreen() override {
        pending.clear();
        return this;
    }
    /** Completes the frame: it becomes the newest entry in `frames`. */
    void render() override { frames.push_back(pending); }
    /** Records the string at the origin. */
    Display* drawText(const char* text) override { return drawText(text, 0, 0); }
    /** Records the string and its position. */
    Display* drawText(const char* text, int xStart, int yStart) override {
        pending.push_back({text, xStart, yStart});
        return this;
    }
    /** Keeps the newest font asked for. */
    Display* setGlyphMode(FontMode mode) override {
        font = mode;
        return this;
    }
    /** Not used by the status screen. */
    Display* renderGlyph(const char*, int, int) override { return this; }
    /** Not used by the status screen. */
    Display* drawButton(const char*, int, int) override { return this; }
    /** Not used by the status screen. */
    Display* drawImage(Image) override { return this; }
    /** Not used by the status screen. */
    Display* drawImage(Image, int, int) override { return this; }
    /** Ten pixels a character, so right-aligned positions are easy to predict. */
    int getTextWidth(const char* text) override {
        return static_cast<int>(std::string(text).size()) * GLYPH_WIDTH;
    }
    /** A 128-pixel-wide panel. */
    int getWidth() override { return WIDTH; }
    /** Not used by the status screen. */
    Display* whiteScreen() override { return this; }
    /** Not used by the status screen. */
    Display* whiteScreenLeftHalf() override { return this; }
    /** Not used by the status screen. */
    Display* whiteScreenRightHalf() override { return this; }

    /** The position of `text` in the newest frame, or null when it is not there. */
    const Text* find(const std::string& text) const {
        if (frames.empty()) return nullptr;
        const std::vector<Text>& frame = frames.back();
        const auto found = std::find_if(frame.begin(), frame.end(),
                                        [&](const Text& drawn) { return drawn.text == text; });
        return found != frame.end() ? &*found : nullptr;
    }

    static constexpr int WIDTH = 128;
    static constexpr int GLYPH_WIDTH = 10;

    std::vector<std::vector<Text>> frames;
    FontMode font = FontMode::TEXT;

private:
    std::vector<Text> pending;
};

/** The numbers a node 7 would show after `sent` reports and `forwarded` records, with
 * `children` RDNs joined to it. */
inline StatusScreenValues valuesOf(uint32_t sent, uint32_t forwarded, uint8_t children = 0) {
    StatusScreenValues values;
    values.nodeId = 7;
    values.statusReportsSent = sent;
    values.recordsForwarded = forwarded;
    values.children = children;
    return values;
}

}  // namespace RdnStatusScreenTest

inline void rdnStatusScreenShowsTheNodeAndBothCounts() {
    using namespace RdnStatusScreenTest;
    RecordingDisplay display;
    StatusScreen screen(&display);

    screen.update(valuesOf(12, 345, 6), 1000);
    ASSERT_EQ(display.frames.size(), 1u);
    EXPECT_NE(display.find("RDN 07"), nullptr);

    // Each count sits on its label's row, against the right edge.
    const RecordingDisplay::Text* statusLabel = display.find("STATUS");
    const RecordingDisplay::Text* statusCount = display.find("12");
    ASSERT_NE(statusLabel, nullptr);
    ASSERT_NE(statusCount, nullptr);
    EXPECT_EQ(statusLabel->x, 0);
    EXPECT_EQ(statusCount->baseline, statusLabel->baseline);
    EXPECT_EQ(statusCount->x, RecordingDisplay::WIDTH - 2 * RecordingDisplay::GLYPH_WIDTH);

    const RecordingDisplay::Text* forwardedLabel = display.find("FWD");
    const RecordingDisplay::Text* forwardedCount = display.find("345");
    ASSERT_NE(forwardedLabel, nullptr);
    ASSERT_NE(forwardedCount, nullptr);
    EXPECT_EQ(forwardedCount->baseline, forwardedLabel->baseline);
    EXPECT_NE(forwardedLabel->baseline, statusLabel->baseline);
    EXPECT_EQ(forwardedCount->x, RecordingDisplay::WIDTH - 3 * RecordingDisplay::GLYPH_WIDTH);

    const RecordingDisplay::Text* childrenLabel = display.find("CHILDREN");
    const RecordingDisplay::Text* childrenCount = display.find("6");
    ASSERT_NE(childrenLabel, nullptr);
    ASSERT_NE(childrenCount, nullptr);
    EXPECT_EQ(childrenCount->baseline, childrenLabel->baseline);
    EXPECT_NE(childrenLabel->baseline, forwardedLabel->baseline);
    EXPECT_LT(childrenLabel->baseline, 64) << "the last row is off the bottom of the panel";
}

inline void rdnStatusScreenShowsTheConfigAndWhatHasArrived() {
    using namespace RdnStatusScreenTest;
    RecordingDisplay display;
    StatusScreen screen(&display);

    // No config yet, nothing arrived, the tree free, the clock not set.
    StatusScreenValues values = valuesOf(1, 0);
    screen.update(values, 1000);
    EXPECT_EQ(display.font, FontMode::TEXT_SMALL);
    const RecordingDisplay::Text* header = display.find("RDN 07");
    const RecordingDisplay::Text* noTime = display.find("NO TIME");
    ASSERT_NE(header, nullptr);
    ASSERT_NE(noTime, nullptr);
    EXPECT_EQ(noTime->baseline, header->baseline);
    EXPECT_NE(display.find("NONE"), nullptr);
    EXPECT_NE(display.find("0/0/0"), nullptr);
    EXPECT_NE(display.find("FREE"), nullptr);

    // A config arrives and changes things: the screen redraws with it.
    values.configVersion = 1798146961;
    values.configReceived = 3;
    values.configChanged = 1;
    values.frozen = true;
    screen.update(values, 2000);
    ASSERT_EQ(display.frames.size(), 2u);
    EXPECT_NE(display.find("1798146961"), nullptr);
    EXPECT_NE(display.find("3/1/0"), nullptr);
    EXPECT_NE(display.find("FROZEN"), nullptr);

    // The clock shows as a UTC time of day once it is set, and ticks.
    values.timeSynced = true;
    values.utcS = 1798147418;
    screen.update(values, 2400);
    EXPECT_NE(display.find("UTC 21:23:38"), nullptr);
    values.utcS = 1798147419;
    screen.update(values, 2800);
    EXPECT_NE(display.find("UTC 21:23:39"), nullptr);

    values.pinnedParent = 5;
    screen.update(values, 3200);
    EXPECT_NE(display.find("FROZEN PIN 05"), nullptr);
    values.frozen = false;
    screen.update(values, 4000);
    EXPECT_NE(display.find("PIN 05"), nullptr);

    // The same config arriving again still shows: the arrivals count moves.
    values.configReceived = 4;
    screen.update(values, 5000);
    ASSERT_EQ(display.frames.size(), 7u);
    EXPECT_NE(display.find("4/1/0"), nullptr);

    // Every row is on the panel and no two share a baseline.
    std::vector<int> baselines;
    for (const RecordingDisplay::Text& text : display.frames.back()) {
        EXPECT_GT(text.baseline, 0);
        EXPECT_LT(text.baseline, 64) << text.text << " is off the bottom of the panel";
        if (text.x == 0) baselines.push_back(text.baseline);
    }
    EXPECT_EQ(baselines.size(), 7u);
    std::sort(baselines.begin(), baselines.end());
    EXPECT_EQ(std::adjacent_find(baselines.begin(), baselines.end()), baselines.end());
}

inline void rdnStatusScreenRedrawsWhenAChildJoinsOrLeaves() {
    using namespace RdnStatusScreenTest;
    RecordingDisplay display;
    StatusScreen screen(&display);

    screen.update(valuesOf(1, 0, 0), 1000);
    screen.update(valuesOf(1, 0, 2), 2000);
    ASSERT_EQ(display.frames.size(), 2u);
    EXPECT_NE(display.find("2"), nullptr);
    screen.update(valuesOf(1, 0, 1), 3000);
    EXPECT_EQ(display.frames.size(), 3u);
}

inline void rdnStatusScreenRedrawsOnlyOnAChangeAndNoFasterThanItsInterval() {
    using namespace RdnStatusScreenTest;
    RecordingDisplay display;
    StatusScreen screen(&display);

    screen.update(valuesOf(1, 0), 1000);
    ASSERT_EQ(display.frames.size(), 1u);

    // Unchanged numbers never redraw, however long it has been.
    screen.update(valuesOf(1, 0), 60000);
    EXPECT_EQ(display.frames.size(), 1u);

    // A change inside the interval waits; the same change after it is drawn.
    screen.update(valuesOf(2, 0), 1000 + StatusScreen::MIN_REDRAW_MS - 1);
    EXPECT_EQ(display.frames.size(), 1u) << "redrew inside the minimum interval";
    screen.update(valuesOf(2, 0), 1000 + StatusScreen::MIN_REDRAW_MS);
    ASSERT_EQ(display.frames.size(), 2u);
    EXPECT_NE(display.find("2"), nullptr);
}

inline void rdnStatusScreenRedrawsAcrossTheClockWrapping() {
    using namespace RdnStatusScreenTest;
    RecordingDisplay display;
    StatusScreen screen(&display);

    screen.update(valuesOf(1, 0), 0xFFFFFF00u);
    screen.update(valuesOf(1, 7), 0x00000100u);
    EXPECT_EQ(display.frames.size(), 2u) << "the 32-bit clock wrapping stalled the screen";
    EXPECT_NE(display.find("7"), nullptr);
}

inline void rdnStatusScreenDoesNothingWithoutADisplay() {
    using namespace RdnStatusScreenTest;
    StatusScreen screen(nullptr);
    screen.update(valuesOf(1, 1), 1000);
    SUCCEED();
}
