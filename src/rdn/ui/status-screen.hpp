#pragma once

#include <cstdint>

#include "device/drivers/display.hpp"

/** The numbers the status screen shows. */
struct StatusScreenValues {
    /** This node's id, 2 to 99. */
    uint8_t nodeId = 0;
    /** Status reports the broker session has taken for publishing since boot. */
    uint32_t statusReportsSent = 0;
    /** Record frames forwarded to the broker since boot. */
    uint32_t recordsForwarded = 0;
    /** RDNs joined to this node's access point right now. */
    uint8_t children = 0;

    /** True when every number matches. */
    bool operator==(const StatusScreenValues& other) const {
        return nodeId == other.nodeId && statusReportsSent == other.statusReportsSent &&
               recordsForwarded == other.recordsForwarded && children == other.children;
    }
};

/**
 * The RDN's one screen: the node id, how many status reports it has sent to
 * Mission Control, how many records it has forwarded and how many RDNs are joined
 * to it.
 *
 * It redraws only when a number has changed, and no more often than
 * MIN_REDRAW_MS, so the panel's SPI transfer stays out of most main-loop passes.
 * With no display it does nothing.
 */
class StatusScreen {
public:
    /** Shortest time between two redraws. */
    static constexpr uint32_t MIN_REDRAW_MS = 250;

    /** Borrows the display, which may be null on a node without one. */
    explicit StatusScreen(Display* display);

    /** Draws `values` if they differ from what is on the panel and a redraw is due. */
    void update(const StatusScreenValues& values, uint32_t nowMs);

private:
    void draw(const StatusScreenValues& values);
    /** One row: a label at the left edge and a count against the right edge. */
    void drawCount(const char* label, uint32_t count, int baseline);

    Display* display;
    StatusScreenValues shown;
    bool drawn = false;
    uint32_t drawnAtMs = 0;
};
