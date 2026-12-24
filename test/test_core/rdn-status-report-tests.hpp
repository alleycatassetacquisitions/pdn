#pragma once

#include <gtest/gtest.h>
#include <iostream>
#include <string>
#include <vector>

#include <pb_decode.h>

#include "device/rdn-status-report.hpp"
#include "rdn-backhaul-tests.hpp"

// The RDN's status report: an alleycat.rdn.RdnStatus filled from a node's state
// and encoded for the broker. Each test decodes the bytes again, so it reads what
// a consumer would.

namespace RdnStatusReportTest {

/** Decodes a report back into a message; fails the test when the bytes are not one. */
inline alleycat_rdn_RdnStatus decode(const std::string& bytes) {
    alleycat_rdn_RdnStatus status = alleycat_rdn_RdnStatus_init_zero;
    pb_istream_t stream =
    pb_istream_from_buffer(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
    EXPECT_TRUE(pb_decode(&stream, alleycat_rdn_RdnStatus_fields, &status))
    << PB_GET_ERROR(&stream);
    return status;
}

/** A source over `node`'s backhaul state and `uplink`, with the platform figures a board has. */
inline RdnStatusSource sourceFor(RdnSim::Node& node, const UplinkContext& uplink) {
    RdnStatusSource source;
    source.nodeId = node.context.nodeId;
    source.backhaul = &node.context;
    source.uplink = &uplink;
    source.firmware = "c9170584";
    source.uptimeS = 50400;
    source.bootCount = 3;
    source.freeHeap = 176000;
    source.parentGapMs = 420;
    source.loopStallMs = 9;
    source.registrySize = 400;
    return source;
}

}  // namespace RdnStatusReportTest

inline void rdnStatusReportCarriesALeafsPlaceInTheTree() {
    using namespace RdnStatusReportTest;
    RdnSim::Bench bench;
    bench.add(2, /*wired=*/true);
    bench.add(3);
    bench.add(4);
    bench.air.link(2, 3, -55);
    bench.air.link(3, 4, -61);
    bench.powerOnAll();
    ASSERT_GE(bench.runUntil([&]() { return bench.at(4).advert().routeToRoot; }, 10000), 0);

    UplinkContext uplink;
    uplink.sessionsOpened = 5;
    ForwarderStats records;
    records.forwarded = 900;
    records.droppedUnknownSender = 14;
    records.droppedOffline = 3;
    RdnStatusSource source = sourceFor(bench.at(4), uplink);
    source.records = &records;

    const std::string bytes = encodeRdnStatus(fillRdnStatus(source));
    ASSERT_FALSE(bytes.empty());
    EXPECT_LE(bytes.size(), static_cast<size_t>(alleycat_rdn_RdnStatus_size));
    std::cout << "RdnStatus for a leaf two hops down encodes to " << bytes.size() << " bytes\n";
    const alleycat_rdn_RdnStatus status = decode(bytes);

    EXPECT_EQ(status.node_id, 4u);
    EXPECT_EQ(std::vector<uint8_t>(status.mac, status.mac + 6),
              (std::vector<uint8_t>{0x02, 0, 0, 0, 0, 4}));
    EXPECT_STREQ(status.firmware, "c9170584");
    EXPECT_EQ(status.uptime_s, 50400u);
    EXPECT_EQ(status.boot_count, 3u);

    EXPECT_EQ(status.role, alleycat_rdn_RdnStatus_Role_ROLE_CHILD);
    EXPECT_FALSE(status.wired);
    EXPECT_TRUE(status.has_route);
    EXPECT_EQ(status.depth, 2u);
    EXPECT_EQ(status.parent_id, 3u);
    EXPECT_LT(status.parent_rssi, 0) << "the parent's signal is a negative dBm figure";
    // From the root down, this node last: the reverse of the order the advert keeps.
    ASSERT_EQ(status.path_count, 3);
    EXPECT_EQ(status.path[0], 2u);
    EXPECT_EQ(status.path[1], 3u);
    EXPECT_EQ(status.path[2], 4u);

    EXPECT_EQ(status.broker_sessions, 5u);
    EXPECT_GT(status.beats_sent, 0u);
    EXPECT_EQ(status.free_heap, 176000u);
    EXPECT_EQ(status.parent_gap_ms, 420u);
    EXPECT_EQ(status.loop_stall_ms, 9u);
    EXPECT_EQ(status.registry_size, 400u);
    ASSERT_TRUE(status.has_records);
    EXPECT_EQ(status.records.forwarded, 900u);
    EXPECT_EQ(status.records.dropped_unknown_sender, 14u);
    EXPECT_EQ(status.records.dropped_offline, 3u);
    EXPECT_FALSE(status.has_load) << "nothing counts field traffic yet";
}

inline void rdnStatusReportCarriesARootAndItsChild() {
    using namespace RdnStatusReportTest;
    RdnSim::Bench bench;
    bench.add(2, /*wired=*/true);
    bench.add(3);
    bench.air.link(2, 3, -55);
    bench.powerOnAll();
    ASSERT_GE(bench.runUntil([&]() { return bench.at(3).advert().routeToRoot; }, 10000), 0);

    UplinkContext uplink;
    const alleycat_rdn_RdnStatus status =
    decode(encodeRdnStatus(fillRdnStatus(sourceFor(bench.at(2), uplink))));

    EXPECT_EQ(status.role, alleycat_rdn_RdnStatus_Role_ROLE_ROOT);
    EXPECT_TRUE(status.wired);
    EXPECT_TRUE(status.has_route);
    EXPECT_EQ(status.depth, 0u);
    EXPECT_EQ(status.parent_id, 0u);
    EXPECT_EQ(status.parent_rssi, 0);
    EXPECT_EQ(status.child_count, 1u);
    ASSERT_EQ(status.path_count, 1);
    EXPECT_EQ(status.path[0], 2u);
    EXPECT_FALSE(status.has_records) << "no forwarder was given";
}

inline void rdnStatusReportCutsAnOverlongFirmwareName() {
    using namespace RdnStatusReportTest;
    RdnSim::Bench bench;
    bench.add(2, /*wired=*/true);
    bench.powerOnAll();
    UplinkContext uplink;
    RdnStatusSource source = sourceFor(bench.at(2), uplink);
    source.firmware = "0123456789abcdef0123456789abcdef";

    const alleycat_rdn_RdnStatus status = decode(encodeRdnStatus(fillRdnStatus(source)));
    EXPECT_STREQ(status.firmware, "0123456789abcde");
}

inline void rdnStatusReportFitsItsBoundAtEveryFieldsLimit() {
    alleycat_rdn_RdnStatus status = alleycat_rdn_RdnStatus_init_zero;
    status.node_id = status.uptime_s = status.boot_count = UINT32_MAX;
    status.parent_rssi = INT32_MIN;
    status.path_count = 8;
    for (uint32_t& hop : status.path)
        hop = UINT32_MAX;
    status.has_loss_causes = status.has_records = status.has_load = true;
    status.load.devices_by_signal_count = 3;
    status.load.field_bytes_rx = status.load.relay_bytes_up = UINT64_MAX;

    const std::string bytes = encodeRdnStatus(status);
    ASSERT_FALSE(bytes.empty());
    EXPECT_LE(bytes.size(), static_cast<size_t>(alleycat_rdn_RdnStatus_size));
}
