#include "ui/status-screen.hpp"

#include <cstdio>

namespace {

// Text baselines for seven rows of 8-pixel text on a 64-pixel-high panel.
constexpr int ROW_PITCH = 9;
constexpr int baselineOf(int row) { return 8 + row * ROW_PITCH; }

}  // namespace

StatusScreen::StatusScreen(Display* display)
    : display(display) {}

void StatusScreen::update(const StatusScreenValues& values, uint32_t nowMs) {
    if (display == nullptr) return;
    if (drawn) {
        if (values == shown) return;
        // Unsigned subtraction, so the 32-bit clock wrapping does not stall the screen.
        if (nowMs - drawnAtMs < MIN_REDRAW_MS) return;
    }
    draw(values);
    shown = values;
    drawn = true;
    drawnAtMs = nowMs;
}

void StatusScreen::draw(const StatusScreenValues& values) {
    char header[8];
    std::snprintf(header, sizeof(header), "RDN %02u", static_cast<unsigned>(values.nodeId % 100));

    display->invalidateScreen()->setGlyphMode(FontMode::TEXT_SMALL)->drawText(header, 0,
                                                                              baselineOf(0));
    drawCount("STATUS", values.statusReportsSent, baselineOf(1));
    drawCount("FWD", values.recordsForwarded, baselineOf(2));
    drawCount("CHILDREN", values.children, baselineOf(3));

    if (values.configVersion == 0) {
        drawRow("CONFIG", "DEFAULTS", baselineOf(4));
    } else {
        drawCount("CONFIG", values.configVersion, baselineOf(4));
    }

    // Arrived, changed something, refused.
    char arrivals[36];
    std::snprintf(arrivals, sizeof(arrivals), "%lu/%lu/%lu",
                  static_cast<unsigned long>(values.configReceived),
                  static_cast<unsigned long>(values.configChanged),
                  static_cast<unsigned long>(values.configRefused));
    drawRow("RX/NEW/BAD", arrivals, baselineOf(5));

    char tree[20];
    if (values.pinnedParent != 0) {
        std::snprintf(tree, sizeof(tree), "%s PIN %02u", values.frozen ? "FROZEN" : "FREE",
                      static_cast<unsigned>(values.pinnedParent % 100));
    } else {
        std::snprintf(tree, sizeof(tree), "%s", values.frozen ? "FROZEN" : "FREE");
    }
    char limits[28];
    std::snprintf(limits, sizeof(limits), "C%u D%u %lus", static_cast<unsigned>(values.maxChildren),
                  static_cast<unsigned>(values.maxDepth),
                  static_cast<unsigned long>(values.statusIntervalS));
    drawRow(tree, limits, baselineOf(6));
    display->render();
}

void StatusScreen::drawRow(const char* label, const char* value, int baseline) {
    display->drawText(label, 0, baseline);
    display->drawText(value, display->getWidth() - display->getTextWidth(value), baseline);
}

void StatusScreen::drawCount(const char* label, uint32_t count, int baseline) {
    char number[11];
    std::snprintf(number, sizeof(number), "%lu", static_cast<unsigned long>(count));
    drawRow(label, number, baseline);
}
