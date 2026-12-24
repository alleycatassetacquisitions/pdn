#include "ui/status-screen.hpp"

#include <cstdio>

namespace {

// Text baselines for the four rows of a 64-pixel-high panel.
constexpr int HEADER_BASELINE = 11;
constexpr int STATUS_BASELINE = 28;
constexpr int FORWARDED_BASELINE = 45;
constexpr int CHILDREN_BASELINE = 62;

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

    display->invalidateScreen()->setGlyphMode(FontMode::TEXT)->drawText(header, 0, HEADER_BASELINE);
    drawCount("STATUS", values.statusReportsSent, STATUS_BASELINE);
    drawCount("FWD", values.recordsForwarded, FORWARDED_BASELINE);
    drawCount("CHILDREN", values.children, CHILDREN_BASELINE);
    display->render();
}

void StatusScreen::drawCount(const char* label, uint32_t count, int baseline) {
    char number[11];
    std::snprintf(number, sizeof(number), "%lu", static_cast<unsigned long>(count));
    display->drawText(label, 0, baseline);
    display->drawText(number, display->getWidth() - display->getTextWidth(number), baseline);
}
