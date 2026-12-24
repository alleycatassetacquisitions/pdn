#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>

#include "device/drivers/mesh-interface.hpp"
#include "device/drivers/peer-comms-interface.hpp"
#include "device/drivers/uplink-interface.hpp"
#include "apps/backhaul/mesh-advert.hpp"
#include "apps/backhaul/neighbor-table.hpp"
#include "apps/backhaul/parent-selector.hpp"

// The RDN backhaul: a self-healing tree of RDNs on the peer channel. A node with
// a live wired uplink is a root. Every other node joins the best parent it can
// hear and carries its own children's traffic up through it.
//
// Nodes find each other by beats, small ESP-NOW broadcasts carrying each node's
// MeshAdvert. A beat is both the neighbour discovery and the parent heartbeat, so
// the radio never scans and never leaves the peer channel.
//
// Every time test in the backhaul is an elapsed time (`now - then >= interval`),
// never a stored deadline, so the 32-bit millisecond clock's wrap is harmless.

/** Why a joined node gave up its parent. */
enum class LossCause : uint8_t { NONE, LINK, SILENCE, ROUTE, LOOP };
inline constexpr size_t LOSS_CAUSE_COUNT = 5;
/** Telemetry names, indexed by LossCause. */
inline constexpr std::array<const char*, LOSS_CAUSE_COUNT> LOSS_CAUSE_NAMES = {
"none", "link", "silence", "route", "loop"};

struct BackhaulTiming {
    /** How often this node beats. */
    uint32_t beatIntervalMs = 300;
    /** A parent silent for this long is gone: five missed beats. */
    uint32_t parentSilenceMs = 1500;
    /** How long a node listens after boot before it may choose a parent. */
    uint32_t bootListenMs = 1500;
    /** How long one join attempt may take. */
    uint32_t joinTimeoutMs = 3000;
    /** A joined parent may be without a route this long before its children leave it. */
    uint32_t routeGraceMs = 3000;
    /** How often a joined node looks for a better parent. */
    uint32_t reconsiderMs = 10000;
    /** How long a node may be without a route before it stops waiting for its pinned parent. */
    uint32_t pinFallbackMs = 10000;
    /** Beats in a row in which the parent's path must name this node before it is a loop. */
    uint8_t loopBeats = 2;
    /** How long a failed join counts against trying new parents. */
    uint32_t failureMemoryMs = 600000;
    /** Recent failed joins counted at most: the reconsider interval tops out at 64 times its base.
     */
    uint8_t maxRecentJoinFailures = 6;
};

/** State shared by every backhaul state. The device owns it; the states borrow it. */
struct BackhaulContext {
    MeshInterface* mesh = nullptr;
    /** Null on a build with no wired uplink driver. */
    UplinkInterface* uplink = nullptr;
    PeerCommsInterface* peerComms = nullptr;
    uint8_t nodeId = 0;
    std::function<uint32_t()> nowMs;
    BackhaulTiming timing;
    ParentSelector selector;

    NeighborTable neighbors;
    /** What this node beats. Each state keeps it true to that state. */
    MeshAdvert advert;
    /**
     * The current backhaul state's id (BackhaulStateId), written by the app once
     * per pass. 0 until the app is first mounted.
     */
    int stateId = 0;
    /** Set by Mission Control: a joined node stays with a working parent. */
    bool frozen = false;
    /**
     * An operator's choice of parent, or 0 for none. It outranks the selector and
     * the freeze. A silent pinned parent is waited for pinFallbackMs; one that
     * has refused a join is not waited for at all.
     */
    uint8_t pinnedParent = 0;
    /** The parent Seek chose and Join is joining, then the parent Child holds. */
    uint8_t parentId = 0;
    /** Counts each time this node's route becomes a different path, so a session above can tell. */
    uint32_t routeEpoch = 0;
    /** When this node last had a route. A node with one now reads as "just now". */
    uint32_t routedAtMs = 0;
    uint32_t parentLosses = 0;
    uint32_t joinFailures = 0;
    /**
     * Joins that failed lately, to any parent. It is not cleared by a join that
     * works, only by time (failureMemoryMs), so a radio that keeps offering
     * parents that cannot be joined makes this node try new parents less and less.
     */
    uint8_t recentJoinFailures = 0;
    uint32_t joinFailedAtMs = 0;
    /** Parent losses by cause, indexed by LossCause. */
    std::array<uint32_t, LOSS_CAUSE_COUNT> lossesBy{};
    /** Longest gap between two beats from the current parent since it was last read. */
    uint32_t longestParentGapMs = 0;
    uint32_t beatsSent = 0;
    uint32_t beatsRefused = 0;

    /** True when this node holds a wired address and so should be a root. */
    bool isWired() const { return uplink != nullptr && uplink->hasAddress(); }

    /** True when traffic from this node reaches Mission Control. */
    bool hasRoute() const { return advert.routeToRoot; }

    /** The advert of a node with no place in the tree. */
    void advertiseNoRoute();

    /** Recent failed joins that still count, after forgetting those older than the memory time. */
    uint8_t recentFailures();

    /** Freezes or releases the topology, as Mission Control commands. */
    void freeze(bool on) { frozen = on; }

    /** Pins this node to `parent`, or clears the pin with 0. */
    void pin(uint8_t parent) { pinnedParent = parent; }

    /** The longest parent beat gap since this was last called, which resets it. */
    uint32_t takeParentGapMs();

    /**
     * True when the pinned parent could carry this node's traffic right now.
     * Eligibility includes not being avoided, and each failed join doubles how
     * long a parent is avoided, so a pinned parent that refuses the join is
     * tried again at 10 s, 20 s, 40 s and so on, not every few seconds.
     */
    bool pinIsUsable() const;

    /**
     * True while a pin still restricts the choice to the pinned parent: one is
     * set, it has not refused a join, and this node has not yet been without a
     * route for the fallback time. A pinned parent that is merely silent is
     * waited for. One that has refused a join is not: the node chooses freely
     * and goes back to it when its avoid time allows.
     */
    bool pinHolds() const;
};
