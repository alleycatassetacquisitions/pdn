#pragma once

#include <cstdint>

#include "device/drivers/display.hpp"

/** What the status screen shows. */
struct StatusScreenValues {
    /** This node's id, 2 to 99. */
    uint8_t nodeId = 0;
    /** Status reports the broker session has taken for publishing since boot. */
    uint32_t statusReportsSent = 0;
    /** Record frames forwarded to the broker since boot. */
    uint32_t recordsForwarded = 0;
    /** RDNs joined to this node's access point right now. */
    uint8_t children = 0;

    /** Version of the config in force; 0 on firmware defaults alone. */
    uint32_t configVersion = 0;
    /** Config messages that have arrived since boot. */
    uint32_t configReceived = 0;
    /** Of those, the ones that changed a setting or the version. */
    uint32_t configChanged = 0;
    /** Of those, the ones that did not decode. */
    uint32_t configRefused = 0;
    /** The settings in force that the config acts on. */
    bool frozen = false;
    uint8_t pinnedParent = 0;
    uint8_t maxChildren = 0;
    uint8_t maxDepth = 0;
    uint32_t statusIntervalS = 0;

    /** True when everything shown matches. */
    bool operator==(const StatusScreenValues& other) const {
        return nodeId == other.nodeId && statusReportsSent == other.statusReportsSent &&
               recordsForwarded == other.recordsForwarded && children == other.children &&
               configVersion == other.configVersion && configReceived == other.configReceived &&
               configChanged == other.configChanged && configRefused == other.configRefused &&
               frozen == other.frozen && pinnedParent == other.pinnedParent &&
               maxChildren == other.maxChildren && maxDepth == other.maxDepth &&
               statusIntervalS == other.statusIntervalS;
    }
};

/**
 * The RDN's one screen, seven rows of small text. The top four are the node id,
 * the status reports sent to Mission Control, the records forwarded and the RDNs
 * joined to it. The bottom three are its config: the version in force, how many
 * config messages have arrived, changed something or been refused, and the
 * settings it runs.
 *
 * It redraws only when something shown has changed, and no more often than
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
    /** One row: a label at the left edge and a value against the right edge. */
    void drawRow(const char* label, const char* value, int baseline);
    /** One row whose value is a count. */
    void drawCount(const char* label, uint32_t count, int baseline);

    Display* display;
    StatusScreenValues shown;
    bool drawn = false;
    uint32_t drawnAtMs = 0;
};
