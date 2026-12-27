#pragma once

#include <gtest/gtest.h>
#include <array>
#include <cstring>
#include <string>

#include <pb_encode.h>

#include "device/drivers/native/native-prefs-driver.hpp"
#include "device/rdn-config.hpp"
#include "device/rdn-status-report.hpp"
#include "rdn-constants.hpp"
#include "rdn-status-report-tests.hpp"

// The RDN's config: an alleycat.rdn.RdnConfig from the broker, put into effect
// in place of the one before and kept across restarts. Each test encodes the
// message the way the backend would.

namespace RdnConfigTest {

inline constexpr std::array<uint8_t, 16> EVENT = {0x11, 0x11, 0x11, 0x11, 0x22, 0x22, 0x43, 0x33,
                                                  0x84, 0x44, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55};

/** Encodes a config message as the backend would publish it. */
inline std::string encode(const alleycat_rdn_RdnConfig& message) {
    std::array<uint8_t, alleycat_rdn_RdnConfig_size> buffer{};
    pb_ostream_t stream = pb_ostream_from_buffer(buffer.data(), buffer.size());
    EXPECT_TRUE(pb_encode(&stream, alleycat_rdn_RdnConfig_fields, &message))
    << PB_GET_ERROR(&stream);
    return std::string(reinterpret_cast<const char*>(buffer.data()), stream.bytes_written);
}

/** A message with every setting on. */
inline alleycat_rdn_RdnConfig fullMessage() {
    alleycat_rdn_RdnConfig message = alleycat_rdn_RdnConfig_init_zero;
    message.version = 12;
    message.event_id.size = static_cast<pb_size_t>(EVENT.size());
    std::memcpy(message.event_id.bytes, EVENT.data(), EVENT.size());
    std::strcpy(message.time_server, "192.168.1.20");
    message.frozen = true;
    message.pinned_parent = 3;
    return message;
}

/** Storage that counts its writes, to show when the flash is touched. */
class CountingStorage : public NativePrefsDriver {
public:
    /** Registers the RDN's namespace. */
    CountingStorage()
        : NativePrefsDriver("storage", {RDN_PREF_NAMESPACE}) {}

    /** Counts, then stores. */
    size_t write(const std::string& ns, const std::string& key, const std::string& value) override {
        ++writes;
        return NativePrefsDriver::write(ns, key, value);
    }

    int writes = 0;
};

/** A time client that records what it was told and has a clock the test sets. */
class FakeTimeSync : public TimeSyncInterface {
public:
    /** Records the server; counts only real changes, as a driver restarts only on those. */
    bool setServer(const std::string& newServer) override {
        if (newServer != server) ++changes;
        server = newServer;
        return true;
    }
    /** Counts the request. */
    void syncNow() override { ++asks; }
    /** As the test set it. */
    bool isSynced() override { return synced; }
    /** As the test set it. */
    uint32_t millisSinceSync() override { return sinceSyncMs; }
    /** As the test set it. */
    uint64_t utcMs() override { return synced ? nowUtcMs : 0; }

    std::string server;
    int changes = 0;
    int asks = 0;
    bool synced = false;
    uint32_t sinceSyncMs = 0;
    uint64_t nowUtcMs = 0;
};

/** A keeper over the things a config acts on, all owned here. */
struct Rig {
    BackhaulContext backhaul;
    CountingStorage storage;
    FakeTimeSync timeSync;
    /** The server the firmware was built with; a test sets it before restore(). */
    std::string defaultTimeServer;
    RdnConfigKeeper keeper;

    /** Attaches the keeper; nothing is applied yet. */
    Rig() { attach(keeper); }

    /** Attaches `other` to this rig's targets, as a restarted node's keeper would be. */
    void attach(RdnConfigKeeper& other) {
        RdnConfigKeeper::Targets targets;
        targets.backhaul = &backhaul;
        targets.storage = &storage;
        targets.timeSync = &timeSync;
        targets.defaultTimeServer = defaultTimeServer;
        other.attach(targets);
    }
};

}  // namespace RdnConfigTest

inline void rdnConfigAnEmptyMessageIsNoConfig() {
    alleycat_rdn_RdnConfig message;
    ASSERT_TRUE(decodeRdnConfig("", message));
    const RdnNodeConfig config = resolveRdnConfig(message);
    EXPECT_EQ(config.version, 0u);
    EXPECT_FALSE(config.hasEvent);
    EXPECT_TRUE(config.timeServer.empty());
    EXPECT_FALSE(config.frozen);
    EXPECT_EQ(config.pinnedParent, 0);
}

inline void rdnConfigCarriesEverySetting() {
    using namespace RdnConfigTest;
    const std::string bytes = encode(fullMessage());
    EXPECT_LE(bytes.size(), static_cast<size_t>(alleycat_rdn_RdnConfig_size));
    std::cout << "RdnConfig with every setting on encodes to " << bytes.size() << " bytes\n";

    alleycat_rdn_RdnConfig message;
    ASSERT_TRUE(decodeRdnConfig(bytes, message));
    const RdnNodeConfig config = resolveRdnConfig(message);
    EXPECT_EQ(config.version, 12u);
    ASSERT_TRUE(config.hasEvent);
    EXPECT_EQ(config.eventId, EVENT);
    EXPECT_EQ(config.timeServer, "192.168.1.20");
    EXPECT_TRUE(config.frozen);
    EXPECT_EQ(config.pinnedParent, 3);
}

inline void rdnConfigReadsABadEventOrPinAsNone() {
    using namespace RdnConfigTest;
    alleycat_rdn_RdnConfig message = fullMessage();
    std::memset(message.event_id.bytes, 0, sizeof(message.event_id.bytes));
    EXPECT_FALSE(resolveRdnConfig(message).hasEvent) << "an all-zero event id is no event";

    message = fullMessage();
    message.event_id.size = 8;
    EXPECT_FALSE(resolveRdnConfig(message).hasEvent) << "half a UUID is no event";

    // Too long is no event too, and the rest of the config is still applied.
    message = fullMessage();
    message.event_id.size = 17;
    Rig rig;
    ASSERT_TRUE(rig.keeper.receive(encode(message)));
    EXPECT_FALSE(rig.keeper.current().hasEvent);
    EXPECT_EQ(rig.keeper.current().version, message.version);

    message = fullMessage();
    message.pinned_parent = 200;
    EXPECT_EQ(resolveRdnConfig(message).pinnedParent, 0) << "a parent that cannot exist is no pin";
    message.pinned_parent = 1;
    EXPECT_EQ(resolveRdnConfig(message).pinnedParent, 0);
    // The rest of the message still stands.
    EXPECT_TRUE(resolveRdnConfig(message).frozen);
}

inline void rdnConfigTakesEffectOnTheNode() {
    using namespace RdnConfigTest;
    Rig rig;
    rig.keeper.restore();
    EXPECT_EQ(rig.keeper.current().version, 0u);
    EXPECT_FALSE(rig.backhaul.frozen);

    ASSERT_TRUE(rig.keeper.receive(encode(fullMessage())));
    EXPECT_EQ(rig.keeper.current().version, 12u);
    EXPECT_TRUE(rig.backhaul.frozen);
    EXPECT_EQ(rig.backhaul.pinnedParent, 3);
    ASSERT_TRUE(rig.keeper.current().hasEvent);
    EXPECT_EQ(rig.keeper.current().eventId, EVENT);
    EXPECT_EQ(rig.keeper.getStats().received, 1u);
    EXPECT_EQ(rig.keeper.getStats().changed, 1u);
}

inline void rdnConfigEachMessageReplacesTheLast() {
    using namespace RdnConfigTest;
    Rig rig;
    ASSERT_TRUE(rig.keeper.receive(encode(fullMessage())));

    // The next message has only a version and a time server. Everything it does
    // not turn on is off: nothing carries over.
    alleycat_rdn_RdnConfig next = alleycat_rdn_RdnConfig_init_zero;
    next.version = 13;
    std::strcpy(next.time_server, "192.168.1.21");
    ASSERT_TRUE(rig.keeper.receive(encode(next)));
    EXPECT_EQ(rig.keeper.current().version, 13u);
    EXPECT_EQ(rig.keeper.current().timeServer, "192.168.1.21");
    EXPECT_FALSE(rig.backhaul.frozen) << "the freeze outlived the message that set it";
    EXPECT_EQ(rig.backhaul.pinnedParent, 0) << "the pin outlived the message that set it";
    EXPECT_FALSE(rig.keeper.current().hasEvent) << "the event outlived the message that set it";

    // A lower version is applied like any other: the node never compares them.
    alleycat_rdn_RdnConfig older = fullMessage();
    older.version = 2;
    ASSERT_TRUE(rig.keeper.receive(encode(older)));
    EXPECT_EQ(rig.keeper.current().version, 2u);
    EXPECT_TRUE(rig.backhaul.frozen);

    // An empty payload is no config at all.
    ASSERT_TRUE(rig.keeper.receive(""));
    EXPECT_EQ(rig.keeper.current().version, 0u);
    EXPECT_FALSE(rig.backhaul.frozen);
    EXPECT_EQ(rig.keeper.getStats().received, 4u);
    EXPECT_EQ(rig.keeper.getStats().changed, 4u);
}

inline void rdnConfigIgnoresSettingsItNoLongerHas() {
    using namespace RdnConfigTest;
    Rig rig;
    // A message from before the cut: max_children (41), max_depth (43),
    // status_interval_s (31) and log_level (70) follow a version and a freeze.
    const std::string old("\x08\x07\xf8\x01\x0a\xc0\x02\x01\xc8\x02\x04\xd8\x02\x03\xb0\x04\x04", 17);
    ASSERT_TRUE(rig.keeper.receive(old));
    EXPECT_EQ(rig.keeper.current().version, 7u);
    EXPECT_TRUE(rig.backhaul.frozen);
    EXPECT_EQ(rig.keeper.getStats().refused, 0u);
}

inline void rdnConfigAMalformedMessageChangesNothing() {
    using namespace RdnConfigTest;
    Rig rig;
    ASSERT_TRUE(rig.keeper.receive(encode(fullMessage())));
    const int writes = rig.storage.writes;

    // A length-delimited field that claims more bytes than the message holds.
    EXPECT_FALSE(rig.keeper.receive(std::string("\x52\x7f\x01", 3)));
    EXPECT_EQ(rig.keeper.current().version, 12u);
    EXPECT_TRUE(rig.backhaul.frozen);
    EXPECT_EQ(rig.storage.writes, writes) << "a malformed config reached storage";
    EXPECT_EQ(rig.keeper.getStats().refused, 1u);
}

inline void rdnConfigSurvivesARestart() {
    using namespace RdnConfigTest;
    Rig rig;
    const std::string bytes = encode(fullMessage());
    ASSERT_TRUE(rig.keeper.receive(bytes));
    EXPECT_EQ(rig.storage.writes, 1);

    // The retained copy arrives again on every connect; it must not cost a write.
    ASSERT_TRUE(rig.keeper.receive(bytes));
    EXPECT_EQ(rig.storage.writes, 1) << "the same config was stored twice";
    EXPECT_EQ(rig.keeper.getStats().received, 2u);
    EXPECT_EQ(rig.keeper.getStats().changed, 1u);

    // The node restarts with no broker: a fresh keeper and a tree back at its defaults.
    rig.backhaul.freeze(false);
    rig.backhaul.pin(0);
    RdnConfigKeeper restarted;
    rig.attach(restarted);
    restarted.restore();
    EXPECT_EQ(restarted.current().version, 12u);
    EXPECT_TRUE(rig.backhaul.frozen);
    EXPECT_EQ(rig.backhaul.pinnedParent, 3);
    ASSERT_TRUE(restarted.receive(bytes));
    EXPECT_EQ(rig.storage.writes, 1) << "the stored config was written again after a restart";
    EXPECT_EQ(restarted.getStats().changed, 0u);

    // An empty payload is no config, and the next restart starts there too.
    ASSERT_TRUE(restarted.receive(""));
    EXPECT_FALSE(rig.backhaul.frozen);
    RdnConfigKeeper cleared;
    rig.attach(cleared);
    cleared.restore();
    EXPECT_EQ(cleared.current().version, 0u);
    EXPECT_FALSE(rig.backhaul.frozen);
}

inline void rdnConfigRunsWithNoneWhenTheStoredOneDoesNotRead() {
    using namespace RdnConfigTest;
    Rig rig;
    rig.storage.write(RDN_PREF_NAMESPACE, RDN_CONFIG_KEY, "not hex at all");
    rig.backhaul.freeze(true);
    rig.keeper.restore();
    EXPECT_EQ(rig.keeper.current().version, 0u);
    EXPECT_FALSE(rig.backhaul.frozen);

    // With no storage at all the config still applies; it is only not kept.
    RdnConfigKeeper unkept;
    RdnConfigKeeper::Targets targets;
    targets.backhaul = &rig.backhaul;
    unkept.attach(targets);
    unkept.restore();
    ASSERT_TRUE(unkept.receive(encode(fullMessage())));
    EXPECT_TRUE(rig.backhaul.frozen);
}

inline void rdnConfigPointsTheTimeClientAtItsServer() {
    using namespace RdnConfigTest;
    Rig rig;
    rig.keeper.restore();
    EXPECT_TRUE(rig.timeSync.server.empty()) << "no config and no built-in server: nothing to ask";

    ASSERT_TRUE(rig.keeper.receive(encode(fullMessage())));
    EXPECT_EQ(rig.timeSync.server, "192.168.1.20");
    EXPECT_EQ(rig.timeSync.changes, 1);

    // Another setting changes; the server does not, so the client is left running.
    alleycat_rdn_RdnConfig thawed = fullMessage();
    thawed.version = 13;
    thawed.frozen = false;
    ASSERT_TRUE(rig.keeper.receive(encode(thawed)));
    EXPECT_EQ(rig.timeSync.changes, 1);

    thawed.version = 14;
    std::strcpy(thawed.time_server, "192.168.1.21");
    ASSERT_TRUE(rig.keeper.receive(encode(thawed)));
    EXPECT_EQ(rig.timeSync.server, "192.168.1.21");

    // After a restart the stored config names the server before any broker session.
    rig.timeSync.server.clear();
    RdnConfigKeeper restarted;
    rig.attach(restarted);
    restarted.restore();
    EXPECT_EQ(rig.timeSync.server, "192.168.1.21");

    // A node built with a server asks it until a config names another, and
    // goes back to it when the config names none.
    Rig built;
    built.defaultTimeServer = "10.0.0.5";
    built.attach(built.keeper);
    built.keeper.restore();
    EXPECT_EQ(built.timeSync.server, "10.0.0.5");
    ASSERT_TRUE(built.keeper.receive(encode(fullMessage())));
    EXPECT_EQ(built.timeSync.server, "192.168.1.20");
    ASSERT_TRUE(built.keeper.receive(""));
    EXPECT_EQ(built.timeSync.server, "10.0.0.5");
}

inline void rdnStatusReportCarriesTheClockOnceSynced() {
    using namespace RdnStatusReportTest;
    RdnSim::Bench bench;
    bench.add(2, /*wired=*/true);
    bench.powerOnAll();
    bench.run(3000);
    UplinkContext uplink;
    RdnStatusSource source = sourceFor(bench.at(2), uplink);

    // Never synced: no time is claimed, whatever the clock reads.
    source.utcMs = 1234;
    source.timeSyncAgeS = 9;
    alleycat_rdn_RdnStatus status = decode(encodeRdnStatus(fillRdnStatus(source)));
    EXPECT_FALSE(status.time_synced);
    EXPECT_EQ(status.time_sync_age_s, 0u);
    EXPECT_EQ(status.utc_ms, 0u);

    source.timeSynced = true;
    source.timeSyncAgeS = 40;
    source.utcMs = 1798147418123ULL;
    status = decode(encodeRdnStatus(fillRdnStatus(source)));
    EXPECT_TRUE(status.time_synced);
    EXPECT_EQ(status.time_sync_age_s, 40u);
    EXPECT_EQ(status.utc_ms, 1798147418123ULL);
}

inline void rdnConfigVersionIsReportedInTheStatus() {
    using namespace RdnStatusReportTest;
    RdnSim::Bench bench;
    bench.add(2, /*wired=*/true);
    bench.powerOnAll();
    bench.run(3000);
    UplinkContext uplink;
    RdnStatusSource source = sourceFor(bench.at(2), uplink);
    EXPECT_EQ(decode(encodeRdnStatus(fillRdnStatus(source))).config_version, 0u);
    source.configVersion = 12;
    EXPECT_EQ(decode(encodeRdnStatus(fillRdnStatus(source))).config_version, 12u);
}
