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
    /** Stations on this node's access point right now, RDN or not. */
    uint8_t children = 0;

    /** Version of the config in force; 0 on firmware defaults alone. */
    uint32_t configVersion = 0;
    /** Config messages that have arrived since boot. */
    uint32_t configReceived = 0;
    /** Of those, the ones that differed from the message in force. */
    uint32_t configChanged = 0;
    /** Of those, the ones that did not decode. */
    uint32_t configRefused = 0;
    /** True while the config holds the tree still. */
    bool frozen = false;
    /** The parent the config pins this node to; 0 for none. */
    uint8_t pinnedParent = 0;
    /** True once the time server has set the clock. */
    bool timeSynced = false;
    /** The clock, UTC seconds since 1970; only its time of day is shown. */
    uint32_t utcS = 0;

    /** True when everything shown matches. */
    bool operator==(const StatusScreenValues& other) const {
        return nodeId == other.nodeId && statusReportsSent == other.statusReportsSent &&
               recordsForwarded == other.recordsForwarded && children == other.children &&
               configVersion == other.configVersion && configReceived == other.configReceived &&
               configChanged == other.configChanged && configRefused == other.configRefused &&
               frozen == other.frozen && pinnedParent == other.pinnedParent &&
               timeSynced == other.timeSynced && utcS == other.utcS;
    }
};

/**
 * The RDN's one screen, seven rows of small text. The top four are the node id
 * beside the UTC time of day (or NO TIME until the time server has answered),
 * the status reports sent to Mission Control, the records forwarded and the
 * stations on its access point. The bottom three are its config: the version in force, how many
 * config messages have arrived, differed from the one in force or been refused, and whether
 * the tree is free, frozen or pinned.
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
