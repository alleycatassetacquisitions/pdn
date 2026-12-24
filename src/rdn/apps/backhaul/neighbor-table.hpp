#pragma once

#include <array>
#include <cstdint>
#include <cstring>

#include "device/drivers/mesh-interface.hpp"
#include "apps/backhaul/mesh-advert.hpp"

/** One RDN heard on the peer channel, as of its latest beat. */
struct MeshNeighbor {
    bool heard = false;
    /** The radio address its latest beat came from. */
    std::array<uint8_t, 6> mac{};
    MeshAdvert advert;
    /** Smoothed signal of its beats, in dBm. */
    int rssi = 0;
    uint32_t heardAtMs = 0;
    /** Beats accepted from it, so a reader can tell a new beat from the last one it saw. */
    uint32_t beats = 0;
    /** Set when this node was lost or refused a join; it is not chosen again for the avoid time. */
    bool avoided = false;
    uint32_t avoidedAtMs = 0;
    /** Joins to this node that failed in a row. Each one doubles how long it is avoided. */
    uint8_t failedJoins = 0;
    /** True while this node is the joined parent: only `mac` may beat for it. */
    bool locked = false;
    /**
     * True once a join to this node has succeeded. Such a parent is preferred
     * after a failed join. What was proven is the radio that was joined, so the
     * mark belongs to `provenMac`, not to whoever beats under the id.
     */
    bool proven = false;
    std::array<uint8_t, 6> provenMac{};
    uint32_t provenHeardAtMs = 0;
};

/**
 * Every RDN this node can hear, keyed by node id. Fed by beats, so it is current
 * without the radio ever scanning.
 *
 * A beat is unauthenticated, so the table is built to limit what a stranger's
 * radio can do with one, short of forging another node's address:
 *
 * - The joined parent's entry is locked to the radio address the node is
 *   associated with. The mesh passphrase vouches for that association, so only
 *   the real parent can change what its child believes about it.
 * - One radio address holds one node id. A second id from the same address
 *   takes the place of the first. The joined parent's locked entry is the one
 *   exception: nothing another beat does can remove it.
 * - An id this node has joined before stays with the radio that was joined for
 *   as long as that radio keeps beating.
 * - For any other id the latest beat wins. A stranger can therefore make an
 *   untried candidate look better or worse than it is, which costs at most a
 *   failed join, and the avoid time doubles with each one.
 */
class NeighborTable {
public:
    /** Records a beat from `mac`. False when it is ignored. */
    bool note(const uint8_t* mac, const MeshAdvert& advert, int rssi, uint32_t nowMs) {
        if (advert.nodeId > MeshInterface::MAX_NODE_ID) return false;
        MeshNeighbor& neighbor = neighbors[advert.nodeId];
        const bool sameSender = std::memcmp(neighbor.mac.data(), mac, neighbor.mac.size()) == 0;
        if (neighbor.locked && !sameSender) return false;
        if (neighbor.proven) {
            const bool fromProven =
            std::memcmp(neighbor.provenMac.data(), mac, neighbor.provenMac.size()) == 0;
            if (fromProven) {
                neighbor.provenHeardAtMs = nowMs;
            } else if (nowMs - neighbor.provenHeardAtMs <= PROVEN_HOLD_MS) {
                // The radio this node once joined is still beating. Another
                // radio does not get to speak for its id, or to inherit its mark.
                return false;
            } else {
                // That radio has gone quiet: a replacement board may take the id,
                // and starts unproven.
                neighbor.proven = false;
            }
        }
        // Whenever this radio starts speaking for this id, whether for the first
        // time or again after speaking for another, it gives up any other id.
        if (!sameSender || !neighbor.heard) releaseOtherIdsOf(mac, advert.nodeId);
        if (!sameSender) {
            // Signal and beat count restart for a different radio; what is known
            // about avoiding the id stays.
            neighbor.heard = false;
            neighbor.beats = 0;
        }
        // The first reading sets the signal; later ones are averaged in.
        neighbor.rssi = neighbor.heard ? (neighbor.rssi * 3 + rssi) / 4 : rssi;
        neighbor.heard = true;
        std::memcpy(neighbor.mac.data(), mac, neighbor.mac.size());
        neighbor.advert = advert;
        neighbor.heardAtMs = nowMs;
        ++neighbor.beats;
        return true;
    }

    /** The latest state of `nodeId`, or null when it has never been heard. */
    const MeshNeighbor* find(uint8_t nodeId) const {
        if (nodeId > MeshInterface::MAX_NODE_ID || !neighbors[nodeId].heard) return nullptr;
        return &neighbors[nodeId];
    }

    /** Marks `nodeId` as not to be chosen for the selector's avoid time, starting now. */
    void avoid(uint8_t nodeId, uint32_t nowMs) {
        if (nodeId > MeshInterface::MAX_NODE_ID) return;
        neighbors[nodeId].avoided = true;
        neighbors[nodeId].avoidedAtMs = nowMs;
    }

    /** Counts a failed join to `nodeId` and avoids it; each failure in a row doubles the avoid
     * time. */
    void noteJoinFailed(uint8_t nodeId, uint32_t nowMs) {
        if (nodeId > MeshInterface::MAX_NODE_ID) return;
        MeshNeighbor& neighbor = neighbors[nodeId];
        if (neighbor.failedJoins < MAX_FAILED_JOINS) ++neighbor.failedJoins;
        avoid(nodeId, nowMs);
    }

    /**
     * Makes `nodeId` the joined parent: from now only `parentMac` may beat for
     * it, and its join failures are forgotten. If the entry was last written by
     * another address it is cleared, so the child waits for its parent's own beat.
     */
    void lockParent(uint8_t nodeId, const uint8_t* parentMac, uint32_t nowMs) {
        if (nodeId > MeshInterface::MAX_NODE_ID) return;
        MeshNeighbor& neighbor = neighbors[nodeId];
        if (std::memcmp(neighbor.mac.data(), parentMac, neighbor.mac.size()) != 0) {
            neighbor = MeshNeighbor{};
            std::memcpy(neighbor.mac.data(), parentMac, neighbor.mac.size());
        }
        neighbor.locked = true;
        neighbor.proven = true;
        neighbor.provenMac = neighbor.mac;
        // Counted as heard now, so the mark holds until the parent's next beat.
        neighbor.provenHeardAtMs = nowMs;
        neighbor.failedJoins = 0;
    }

    /** Ends the lock when the parent is left. */
    void unlockParent(uint8_t nodeId) {
        if (nodeId <= MeshInterface::MAX_NODE_ID) neighbors[nodeId].locked = false;
    }

    /** Calls `visit(neighbor)` for every node heard, by ascending id. */
    template <class Visit> void forEach(Visit visit) const {
        for (const MeshNeighbor& neighbor : neighbors) {
            if (neighbor.heard) visit(neighbor);
        }
    }

    /** How long after its last beat a proven radio still holds its id against others. */
    static constexpr uint32_t PROVEN_HOLD_MS = 1500;

    /** Failed joins counted at most, so the avoid time tops out at 64 times its base. */
    static constexpr uint8_t MAX_FAILED_JOINS = 6;

private:
    // One radio, one node id. Without this a single radio could present as many
    // attractive parents as there are ids.
    void releaseOtherIdsOf(const uint8_t* mac, uint8_t keepId) {
        for (uint8_t id = 0; id <= MeshInterface::MAX_NODE_ID; ++id) {
            MeshNeighbor& other = neighbors[id];
            if (id != keepId && other.heard && !other.locked &&
                std::memcmp(other.mac.data(), mac, other.mac.size()) == 0) {
                other.heard = false;
            }
        }
    }

    std::array<MeshNeighbor, MeshInterface::MAX_NODE_ID + 1> neighbors{};
};
