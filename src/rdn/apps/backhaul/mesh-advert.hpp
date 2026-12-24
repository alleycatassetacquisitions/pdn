#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

/**
 * What an RDN tells its neighbours about its place in the backhaul tree. Sent in
 * every beat, so each field is one byte and the path is bounded.
 */
struct MeshAdvert {
    static constexpr uint8_t VERSION = 1;
    /** Deepest tree the path can describe: a root plus seven hops. */
    static constexpr size_t MAX_PATH = 8;
    static constexpr size_t MAX_ENCODED_SIZE = 6 + MAX_PATH;

    uint8_t nodeId = 0;
    /** Hops to the root; a root is 0. Meaningless without routeToRoot. */
    uint8_t depth = 0;
    uint8_t childCount = 0;
    /** True when traffic handed to this node reaches a root's wired link. */
    bool routeToRoot = false;
    /** True while Mission Control has frozen the topology for play. */
    bool frozen = false;
    /** Node ids from this node up to its root, this node first. */
    uint8_t pathLength = 0;
    std::array<uint8_t, MAX_PATH> path{};

    /** True when `id` is this node or one of its ancestors. */
    bool pathContains(uint8_t id) const {
        for (uint8_t index = 0; index < pathLength; ++index) {
            if (path[index] == id) return true;
        }
        return false;
    }

    /** True when both adverts name the same path. */
    bool samePathAs(const MeshAdvert& other) const {
        return pathLength == other.pathLength && path == other.path;
    }

    /** Writes the wire form into `out` (MAX_ENCODED_SIZE bytes) and returns its length. */
    size_t encode(uint8_t* out) const {
        out[0] = VERSION;
        out[1] = nodeId;
        out[2] = depth;
        out[3] = childCount;
        out[4] = static_cast<uint8_t>((routeToRoot ? FLAG_ROUTE : 0) | (frozen ? FLAG_FROZEN : 0));
        out[5] = pathLength;
        for (uint8_t index = 0; index < pathLength; ++index)
            out[6 + index] = path[index];
        return 6 + static_cast<size_t>(pathLength);
    }

    /** Reads the wire form; false for another version, a bad length or an overlong path. */
    static bool decode(const uint8_t* data, size_t length, MeshAdvert& advert) {
        if (length < 6 || data[0] != VERSION || data[5] > MAX_PATH ||
            length != 6 + static_cast<size_t>(data[5])) {
            return false;
        }
        advert.nodeId = data[1];
        advert.depth = data[2];
        advert.childCount = data[3];
        advert.routeToRoot = (data[4] & FLAG_ROUTE) != 0;
        advert.frozen = (data[4] & FLAG_FROZEN) != 0;
        advert.pathLength = data[5];
        advert.path = {};
        for (uint8_t index = 0; index < advert.pathLength; ++index) {
            advert.path[index] = data[6 + index];
        }
        return true;
    }

private:
    static constexpr uint8_t FLAG_ROUTE = 0x01;
    static constexpr uint8_t FLAG_FROZEN = 0x02;
};
