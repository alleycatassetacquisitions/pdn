#pragma once

#include <cstdint>

enum class MeshLinkState {
    DOWN,
    JOINING,
    UP,
};

/**
 * The backhaul radio: this node's access point for its children and its station
 * link to one parent, both on the peer channel. Mechanism only. Which parent to
 * join, and when to leave it, is decided above this interface.
 */
class MeshInterface {
public:
    /** Node ids are 2 to 99: the id is the third octet of the subnet a node serves. */
    static constexpr uint8_t MIN_NODE_ID = 2;
    static constexpr uint8_t MAX_NODE_ID = 99;

    /** Lets a driver release the radio through this pointer. */
    virtual ~MeshInterface() = default;

    /** Brings up the access point for `nodeId` and the idle station; false when the radio refuses.
     */
    virtual bool start(uint8_t nodeId) = 0;

    /**
     * Starts joining the access point of `parentNodeId`, and only the one run by
     * the radio whose peer-to-peer address is `parentMac`. Progress shows in
     * getLinkState().
     */
    virtual bool join(uint8_t parentNodeId, const uint8_t* parentMac) = 0;

    /** Drops the parent link and stops any join in progress. */
    virtual void leave() = 0;

    /** DOWN with no parent, JOINING while associating, UP once traffic can flow. */
    virtual MeshLinkState getLinkState() = 0;

    /**
     * The peer-to-peer address of the radio this node is associated with, into
     * `mac` (6 bytes). False unless the link is UP. The association was made with
     * the mesh passphrase, so this address is the parent's and nobody else's.
     */
    virtual bool getParentAddress(uint8_t* mac) = 0;

    /** Stations currently associated to this node's access point. Cheap: read every main-loop pass.
     */
    virtual uint8_t getChildCount() = 0;

    /** Sends this node's own traffic out through the parent link. */
    virtual void makeDefaultRoute() = 0;
};
