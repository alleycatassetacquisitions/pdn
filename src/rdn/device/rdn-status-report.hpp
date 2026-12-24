#pragma once

#include <cstdint>
#include <string>

#include "alleycat-server/rdn-status.pb.h"
#include "apps/backhaul/backhaul-context.hpp"
#include "apps/uplink/uplink.hpp"
#include "records/record-forwarder.hpp"

// The RDN's status report: the alleycat.rdn.RdnStatus message of
// lib/alleycat-server/proto/rdn-status.proto, filled from the node's state and
// encoded for the broker.

/** Everything a status report is filled from. The pointers are borrowed for the call. */
struct RdnStatusSource {
    uint8_t nodeId = 0;
    /** Required. Its mesh and peer comms drivers may be null; their fields then stay zero. */
    const BackhaulContext* backhaul = nullptr;
    /** Required. */
    const UplinkContext* uplink = nullptr;
    /** Null before the forwarder exists; the record counters are then left out. */
    const ForwarderStats* records = nullptr;
    uint32_t registrySize = 0;
    /** Firmware commit. Cut to what the message's firmware field holds. */
    std::string firmware;
    uint32_t uptimeS = 0;
    uint32_t bootCount = 0;
    uint32_t freeHeap = 0;
    /** Longest parent beat gap since the previous report; the caller reads and resets it. */
    uint32_t parentGapMs = 0;
    /** Longest main-loop pass since the previous report; the caller reads and resets it. */
    uint32_t loopStallMs = 0;
    /** Version of the config the node runs; 0 with no config. */
    uint32_t configVersion = 0;
    /** True once the time server has set the node's clock since boot. */
    bool timeSynced = false;
    /** Seconds since the time server last answered. */
    uint32_t timeSyncAgeS = 0;
    /** The node's clock, UTC milliseconds since 1970; 0 when never synced. */
    uint64_t utcMs = 0;
};

/**
 * Fills a status message from the node's state.
 */
alleycat_rdn_RdnStatus fillRdnStatus(const RdnStatusSource& source);

/** Encodes `status` as protobuf bytes. Empty when the encoder refuses it. */
std::string encodeRdnStatus(const alleycat_rdn_RdnStatus& status);
