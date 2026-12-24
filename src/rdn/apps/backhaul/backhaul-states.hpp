#pragma once

#include <cstdint>

#include "state/state.hpp"
#include "device/rdn.hpp"
#include "apps/backhaul/backhaul-context.hpp"
#include "apps/backhaul/neighbor-table.hpp"

// State ids, distinct across every machine on the device (apps/rdn-app-ids.hpp).
namespace BackhaulStateId {
constexpr int BOOT = 101;
constexpr int ROOT = 102;
constexpr int SEEK = 103;
constexpr int JOIN = 104;
constexpr int CHILD = 105;
}  // namespace BackhaulStateId

/** The backhaul state `stateId` names, for logs and telemetry. */
const char* backhaulStateName(int stateId);

// Every state takes what it needs from the context, not from the device it is
// handed: the native tests drive these states over fake drivers with no RDN.

/** Listens before choosing, so a node booting among neighbours hears them first. */
class BackhaulBootState : public TypedState<RDN> {
public:
    /** Borrows the device's context. */
    explicit BackhaulBootState(BackhaulContext* context);

    /** Starts the listening window with no route advertised. */
    void onStateMounted(RDN* rdn) override;

    /** True once the listening window has passed. */
    bool hasListened() const;

private:
    BackhaulContext* context;
    uint32_t mountedAtMs = 0;
};

/** A node with a live wired uplink: depth 0, the top of its own tree. */
class BackhaulRootState : public TypedState<RDN> {
public:
    /** Borrows the device's context. */
    explicit BackhaulRootState(BackhaulContext* context);

    /** Drops any parent and sends this node's own traffic out of the wired link. */
    void onStateMounted(RDN* rdn) override;

    /** A root has a route for as long as it is one. */
    void onStateLoop(RDN* rdn) override;

    /** A root that stops being one takes its route down before the next beat. */
    void onStateDismounted(RDN* rdn) override;

private:
    BackhaulContext* context;
};

/** No parent. Picks the best one it can hear, as soon as there is one. */
class BackhaulSeekState : public TypedState<RDN> {
public:
    /** Borrows the device's context. */
    explicit BackhaulSeekState(BackhaulContext* context);

    /** Leaves any parent and advertises no route, so nothing joins this node meanwhile. */
    void onStateMounted(RDN* rdn) override;

    /**
     * Re-runs the choice every pass; beats arrive between passes. While a pin
     * holds, the pinned parent is the only choice.
     */
    void onStateLoop(RDN* rdn) override;

    /** True when a parent has been chosen. */
    bool hasCandidate() const;

private:
    BackhaulContext* context;
};

/** Associating to the chosen parent. Ends in Child, or back in Seek with that parent avoided. */
class BackhaulJoinState : public TypedState<RDN> {
public:
    /** Borrows the device's context. */
    explicit BackhaulJoinState(BackhaulContext* context);

    /** Starts the association. A refusal from the radio fails the join at once. */
    void onStateMounted(RDN* rdn) override;

    /** True once the parent link carries traffic. */
    bool hasJoined() const;

    /** True when the radio refused, the association dropped, or the attempt ran out of time. */
    bool hasFailed() const;

    /** A join that did not reach UP keeps that parent out of the next choice. */
    void onStateDismounted(RDN* rdn) override;

private:
    BackhaulContext* context;
    uint32_t mountedAtMs = 0;
    bool refused = false;
};

/** Joined to a parent. Mirrors the parent's route and watches for losing it. */
class BackhaulChildState : public TypedState<RDN> {
public:
    /** Borrows the device's context. */
    explicit BackhaulChildState(BackhaulContext* context);

    /** Takes the parent's route as its own and starts the watch timers. */
    void onStateMounted(RDN* rdn) override;

    /** Refreshes the advert from the parent's latest beat, then checks every way of losing it. */
    void onStateLoop(RDN* rdn) override;

    /** True when the parent is gone, looped, or has been without a route too long. */
    bool hasLostParent() const;

    /** True when a clearly better or a pinned parent was found. */
    bool hasBetterParent() const;

    /**
     * A lost parent is avoided, except after a loop: the parent is healthy, and
     * its next beat without this node in its path makes it a fair choice again.
     * A better parent becomes the one Join will join.
     */
    void onStateDismounted(RDN* rdn) override;

private:
    void countLoopBeats(const MeshNeighbor* parent);
    void refreshAdvert(uint32_t now);

    BackhaulContext* context;
    LossCause cause = LossCause::NONE;
    uint8_t switchTo = 0;
    bool hadRoute = false;
    uint8_t loopBeats = 0;
    uint32_t lastParentBeat = 0;
    uint32_t mountedAtMs = 0;
    /** The last moment this node had a route through its parent. */
    uint32_t routeSeenAtMs = 0;
    uint32_t reconsideredAtMs = 0;
};
