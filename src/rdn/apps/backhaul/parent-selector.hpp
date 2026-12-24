#pragma once

#include <cstdint>

#include "apps/backhaul/neighbor-table.hpp"

/** The numbers parent choice turns on. Defaults are the design values; tests vary them. */
struct ParentRules {
    /** Below this a parent is not usable at all. */
    int signalFloor = -82;
    /** At or above this a parent is as good as any other; depth then decides. */
    int signalGood = -72;
    /** How much stronger a same-depth parent must be before a working one is left. */
    int switchMargin = 8;
    /** A parent whose last beat is older than this is treated as gone. */
    uint32_t freshMs = 1500;
    /**
     * A lost parent is not chosen again for this long. A parent that failed a join
     * is avoided for this shifted left by its failed joins in a row: twice as long
     * after the first, four times after the second, up to 64 times.
     */
    uint32_t avoidMs = 5000;
    /** A parent already carrying this many stations takes no more. */
    uint8_t maxChildren = 4;
    /**
     * Deepest this node may sit, in hops below a root: a parent already this deep
     * is not joined.
     */
    uint8_t maxDepth = 3;
};

/**
 * Picks the parent an RDN should join from what it hears. Pure: no clock, radio
 * or state of its own, so the whole policy is reachable from the native tests.
 * Every time test is an elapsed time, so the millisecond clock's wrap is harmless.
 */
class ParentSelector {
public:
    /** Keeps the rules it is given. Only the two limits can change afterwards. */
    explicit ParentSelector(const ParentRules& rules = {})
        : rules(rules) {}

    /** Replaces the child and depth limits, as the node's config sets them. */
    void setLimits(uint8_t maxChildren, uint8_t maxDepth) {
        rules.maxChildren = maxChildren;
        rules.maxDepth = maxDepth;
    }

    /** The rules in force. */
    const ParentRules& getRules() const { return rules; }

    /**
     * True when `neighbor` could carry this node's traffic to a root now: heard
     * recently and strongly enough, with a route, with room, not too deep, not
     * being avoided, and without this node anywhere above it. That last test is
     * the loop rule.
     */
    bool isEligible(const MeshNeighbor& neighbor, uint8_t selfId, uint32_t nowMs) const {
        const MeshAdvert& advert = neighbor.advert;
        const bool beingAvoided =
        neighbor.avoided && nowMs - neighbor.avoidedAtMs < (rules.avoidMs << neighbor.failedJoins);
        return advert.nodeId != selfId && advert.nodeId >= MeshInterface::MIN_NODE_ID &&
               advert.routeToRoot && !advert.pathContains(selfId) && advert.pathLength >= 1 &&
               advert.pathLength < MeshAdvert::MAX_PATH && advert.childCount < rules.maxChildren &&
               advert.depth < rules.maxDepth &&
               neighbor.rssi >= rules.signalFloor && nowMs - neighbor.heardAtMs <= rules.freshMs &&
               !beingAvoided;
    }

    /**
     * The best eligible parent's node id, or 0 when there is none. With
     * `preferProven`, a parent this node has joined before beats one it has not,
     * whatever their signal and depth: after a failed join, an untried parent's
     * beats are worth less than a parent that has actually carried traffic.
     */
    uint8_t choose(const NeighborTable& neighbors, uint8_t selfId, uint32_t nowMs,
                   bool preferProven = false) const {
        const MeshNeighbor* best = nullptr;
        neighbors.forEach([&](const MeshNeighbor& neighbor) {
            if (!isEligible(neighbor, selfId, nowMs)) return;
            if (best == nullptr) {
                best = &neighbor;
            } else if (preferProven && neighbor.proven != best->proven) {
                if (neighbor.proven) best = &neighbor;
            } else if (ranksAbove(neighbor, *best)) {
                best = &neighbor;
            }
        });
        return best != nullptr ? best->advert.nodeId : 0;
    }

    /**
     * True when a joined node should give up `current` for `candidate`. A working
     * parent is left only for a clear gain, so two similar parents do not trade a
     * child back and forth.
     */
    bool shouldSwitch(const MeshNeighbor& current, const MeshNeighbor& candidate) const {
        if (candidate.advert.nodeId == current.advert.nodeId) return false;
        const bool currentGood = current.rssi >= rules.signalGood;
        const bool candidateGood = candidate.rssi >= rules.signalGood;
        if (candidateGood != currentGood) return candidateGood;
        if (candidateGood && candidate.advert.depth != current.advert.depth) {
            return candidate.advert.depth < current.advert.depth;
        }
        return candidate.rssi >= current.rssi + rules.switchMargin;
    }

private:
    // Good signal first. Among good parents the shallower tree wins, then the
    // stronger signal. Below "good", signal outranks depth: a weak short path
    // loses more than a hop costs. The id tiebreak makes the choice repeatable.
    bool ranksAbove(const MeshNeighbor& left, const MeshNeighbor& right) const {
        const bool leftGood = left.rssi >= rules.signalGood;
        const bool rightGood = right.rssi >= rules.signalGood;
        if (leftGood != rightGood) return leftGood;
        if (leftGood && left.advert.depth != right.advert.depth) {
            return left.advert.depth < right.advert.depth;
        }
        if (left.rssi != right.rssi) return left.rssi > right.rssi;
        if (left.advert.depth != right.advert.depth) return left.advert.depth < right.advert.depth;
        return left.advert.nodeId < right.advert.nodeId;
    }

    ParentRules rules;
};
