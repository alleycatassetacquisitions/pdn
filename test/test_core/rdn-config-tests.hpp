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

// The RDN's config: an alleycat.rdn.RdnConfig from the broker, resolved against
// the firmware defaults, put into effect and kept across restarts. Each test
// encodes the message the way the backend would.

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

/** A message with every setting present and in range. */
inline alleycat_rdn_RdnConfig fullMessage() {
    alleycat_rdn_RdnConfig message = alleycat_rdn_RdnConfig_init_zero;
    message.version = 12;
    message.has_event_id = true;
    std::memcpy(message.event_id, EVENT.data(), EVENT.size());
    message.has_game_rules_version = true;
    message.game_rules_version = 3;
    message.has_time_server = true;
    std::strcpy(message.time_server, "192.168.1.20");
    message.has_hello_interval_ms = true;
    message.hello_interval_ms = 2000;
    message.has_status_interval_s = true;
    message.status_interval_s = 10;
    message.has_frozen = true;
    message.frozen = true;
    message.has_max_children = true;
    message.max_children = 2;
    message.has_pinned_parent = true;
    message.pinned_parent = 3;
    message.has_max_depth = true;
    message.max_depth = 5;
    message.has_record_rate_limit = true;
    message.record_rate_limit = 20;
    message.has_log_level = true;
    message.log_level = alleycat_rdn_RdnConfig_LogLevel_LOG_LEVEL_DEBUG;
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

/** A keeper over the things a config acts on, all owned here. */
struct Rig {
    BackhaulContext backhaul;
    UplinkContext uplink;
    PdnRegistry registry;
    CountingStorage storage;
    RdnConfigKeeper keeper;

    /** Attaches the keeper; nothing is applied yet. */
    Rig() { attach(keeper); }

    /** Attaches `other` to this rig's targets, as a restarted node's keeper would be. */
    void attach(RdnConfigKeeper& other) {
        RdnConfigKeeper::Targets targets;
        targets.backhaul = &backhaul;
        targets.uplink = &uplink;
        targets.registry = &registry;
        targets.storage = &storage;
        other.attach(targets);
    }

    /** True when the registry holds an event, which `out` then carries. */
    bool event(std::array<uint8_t, 16>& out) const { return registry.getEvent(out); }
};

}  // namespace RdnConfigTest

inline void rdnConfigAnEmptyMessageIsTheFirmwareDefaults() {
    alleycat_rdn_RdnConfig message;
    ASSERT_TRUE(decodeRdnConfig("", message));
    const RdnNodeConfig config = resolveRdnConfig(message);
    EXPECT_EQ(config.version, 0u);
    EXPECT_FALSE(config.hasEvent);
    EXPECT_TRUE(config.timeServer.empty());
    EXPECT_EQ(config.helloIntervalMs, 1000u);
    EXPECT_EQ(config.statusIntervalS, 5u);
    EXPECT_FALSE(config.frozen);
    EXPECT_EQ(config.maxChildren, ParentRules{}.maxChildren);
    EXPECT_EQ(config.pinnedParent, 0);
    EXPECT_EQ(config.maxDepth, ParentRules{}.maxDepth);
    EXPECT_EQ(config.recordRateLimit, 0u);
    EXPECT_EQ(config.logLevel, alleycat_rdn_RdnConfig_LogLevel_LOG_LEVEL_INFO);
    EXPECT_FALSE(config.clamped);
}

inline void rdnConfigCarriesEverySetting() {
    using namespace RdnConfigTest;
    const std::string bytes = encode(fullMessage());
    EXPECT_LE(bytes.size(), static_cast<size_t>(alleycat_rdn_RdnConfig_size));
    std::cout << "RdnConfig with every setting present encodes to " << bytes.size() << " bytes\n";

    alleycat_rdn_RdnConfig message;
    ASSERT_TRUE(decodeRdnConfig(bytes, message));
    const RdnNodeConfig config = resolveRdnConfig(message);
    EXPECT_EQ(config.version, 12u);
    ASSERT_TRUE(config.hasEvent);
    EXPECT_EQ(config.eventId, EVENT);
    EXPECT_EQ(config.gameRulesVersion, 3u);
    EXPECT_EQ(config.timeServer, "192.168.1.20");
    EXPECT_EQ(config.helloIntervalMs, 2000u);
    EXPECT_EQ(config.statusIntervalS, 10u);
    EXPECT_TRUE(config.frozen);
    EXPECT_EQ(config.maxChildren, 2);
    EXPECT_EQ(config.pinnedParent, 3);
    EXPECT_EQ(config.maxDepth, 5);
    EXPECT_EQ(config.recordRateLimit, 20u);
    EXPECT_EQ(config.logLevel, alleycat_rdn_RdnConfig_LogLevel_LOG_LEVEL_DEBUG);
    EXPECT_FALSE(config.clamped);
}

inline void rdnConfigClampsValuesOutOfRange() {
    using namespace RdnConfigTest;
    alleycat_rdn_RdnConfig message = fullMessage();
    message.hello_interval_ms = 1;
    message.status_interval_s = 0;
    message.max_children = 40;
    message.max_depth = 0;
    message.pinned_parent = 200;
    message.log_level = static_cast<alleycat_rdn_RdnConfig_LogLevel>(9);
    RdnNodeConfig config = resolveRdnConfig(message);
    EXPECT_TRUE(config.clamped);
    EXPECT_EQ(config.helloIntervalMs, RdnConfigLimits::MIN_HELLO_INTERVAL_MS);
    EXPECT_EQ(config.statusIntervalS, RdnConfigLimits::MIN_STATUS_INTERVAL_S);
    EXPECT_EQ(config.maxChildren, RdnConfigLimits::MAX_CHILDREN);
    EXPECT_EQ(config.maxDepth, RdnConfigLimits::MIN_DEPTH);
    EXPECT_EQ(config.pinnedParent, 0) << "a parent that cannot exist is no pin";
    EXPECT_EQ(config.logLevel, alleycat_rdn_RdnConfig_LogLevel_LOG_LEVEL_INFO);

    message = fullMessage();
    message.status_interval_s = 100000;
    message.max_depth = 50;
    config = resolveRdnConfig(message);
    EXPECT_EQ(config.statusIntervalS, RdnConfigLimits::MAX_STATUS_INTERVAL_S);
    EXPECT_EQ(config.maxDepth, RdnConfigLimits::MAX_DEPTH);

    // An all-zero event id is no event, and a pin of 0 is no pin; neither is a clamp.
    message = fullMessage();
    std::memset(message.event_id, 0, sizeof(message.event_id));
    message.pinned_parent = 0;
    config = resolveRdnConfig(message);
    EXPECT_FALSE(config.hasEvent);
    EXPECT_EQ(config.pinnedParent, 0);
    EXPECT_FALSE(config.clamped);
}

inline void rdnConfigTakesEffectOnTheNode() {
    using namespace RdnConfigTest;
    Rig rig;
    rig.keeper.restore();
    EXPECT_EQ(rig.keeper.current().version, 0u);
    EXPECT_EQ(rig.uplink.reportIntervalMs, 5000u);

    ASSERT_TRUE(rig.keeper.receive(encode(fullMessage())));
    EXPECT_EQ(rig.keeper.current().version, 12u);
    EXPECT_TRUE(rig.backhaul.frozen);
    EXPECT_EQ(rig.backhaul.pinnedParent, 3);
    EXPECT_EQ(rig.backhaul.selector.getRules().maxChildren, 2);
    EXPECT_EQ(rig.backhaul.selector.getRules().maxDepth, 5);
    EXPECT_EQ(rig.uplink.reportIntervalMs, 10000u);
    std::array<uint8_t, 16> event{};
    ASSERT_TRUE(rig.event(event));
    EXPECT_EQ(event, EVENT);
}

inline void rdnConfigASettingLeftOutKeepsItsValue() {
    using namespace RdnConfigTest;
    Rig rig;
    ASSERT_TRUE(rig.keeper.receive(encode(fullMessage())));

    // The next message only names the status interval; everything else stays.
    alleycat_rdn_RdnConfig next = alleycat_rdn_RdnConfig_init_zero;
    next.version = 13;
    next.has_status_interval_s = true;
    next.status_interval_s = 30;
    ASSERT_TRUE(rig.keeper.receive(encode(next)));
    EXPECT_EQ(rig.keeper.current().version, 13u);
    EXPECT_EQ(rig.uplink.reportIntervalMs, 30000u);
    EXPECT_TRUE(rig.backhaul.frozen) << "a message that did not name the freeze released it";
    EXPECT_EQ(rig.backhaul.pinnedParent, 3) << "a message that did not name the pin cleared it";
    EXPECT_EQ(rig.backhaul.selector.getRules().maxChildren, 2);
    EXPECT_EQ(rig.backhaul.selector.getRules().maxDepth, 5);
    std::array<uint8_t, 16> event{};
    ASSERT_TRUE(rig.event(event)) << "a message that did not name the event ended it";
    EXPECT_EQ(event, EVENT);
    EXPECT_EQ(rig.keeper.current().timeServer, "192.168.1.20");

    // A setting is undone by naming it: false, 0 and an all-zero event id.
    alleycat_rdn_RdnConfig undo = alleycat_rdn_RdnConfig_init_zero;
    undo.version = 14;
    undo.has_frozen = true;
    undo.has_pinned_parent = true;
    undo.has_event_id = true;
    ASSERT_TRUE(rig.keeper.receive(encode(undo)));
    EXPECT_FALSE(rig.backhaul.frozen);
    EXPECT_EQ(rig.backhaul.pinnedParent, 0);
    EXPECT_FALSE(rig.event(event));
    EXPECT_EQ(rig.uplink.reportIntervalMs, 30000u);

    // The merged settings are what a restart comes back to, not the last message alone.
    RdnConfigKeeper restarted;
    rig.attach(restarted);
    restarted.restore();
    EXPECT_EQ(restarted.current().version, 14u);
    EXPECT_EQ(rig.uplink.reportIntervalMs, 30000u);
    EXPECT_EQ(restarted.current().timeServer, "192.168.1.20");
    EXPECT_EQ(restarted.current().maxChildren, 2);

    // A lower version is applied like any other: the node never compares them.
    alleycat_rdn_RdnConfig older = alleycat_rdn_RdnConfig_init_zero;
    older.version = 2;
    older.has_frozen = true;
    older.frozen = true;
    ASSERT_TRUE(restarted.receive(encode(older)));
    EXPECT_EQ(restarted.current().version, 2u);
    EXPECT_TRUE(rig.backhaul.frozen);

    // An empty payload puts everything back to the defaults.
    ASSERT_TRUE(restarted.receive(""));
    EXPECT_EQ(restarted.current().version, 0u);
    EXPECT_FALSE(rig.backhaul.frozen);
    EXPECT_EQ(rig.uplink.reportIntervalMs, 5000u);
    EXPECT_TRUE(restarted.current().timeServer.empty());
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

    // The node restarts with no broker: a fresh keeper and a tree back at its defaults.
    rig.backhaul.freeze(false);
    rig.backhaul.pin(0);
    RdnConfigKeeper restarted;
    rig.attach(restarted);
    restarted.restore();
    EXPECT_EQ(restarted.current().version, 12u);
    EXPECT_TRUE(rig.backhaul.frozen);
    EXPECT_EQ(rig.backhaul.pinnedParent, 3);
    EXPECT_EQ(rig.uplink.reportIntervalMs, 10000u);
    ASSERT_TRUE(restarted.receive(bytes));
    EXPECT_EQ(rig.storage.writes, 1) << "the stored config was written again after a restart";

    // An empty payload is "all defaults", and the next restart starts there too.
    ASSERT_TRUE(restarted.receive(""));
    EXPECT_EQ(restarted.current().version, 0u);
    EXPECT_FALSE(rig.backhaul.frozen);
    RdnConfigKeeper cleared;
    rig.attach(cleared);
    cleared.restore();
    EXPECT_EQ(cleared.current().version, 0u);
    EXPECT_FALSE(rig.backhaul.frozen);
}

inline void rdnConfigRunsOnDefaultsWhenTheStoredOneDoesNotRead() {
    using namespace RdnConfigTest;
    Rig rig;
    rig.storage.write(RDN_PREF_NAMESPACE, RDN_CONFIG_KEY, "not hex at all");
    rig.backhaul.freeze(true);
    rig.keeper.restore();
    EXPECT_EQ(rig.keeper.current().version, 0u);
    EXPECT_FALSE(rig.backhaul.frozen);
    EXPECT_EQ(rig.uplink.reportIntervalMs, 5000u);

    // With no storage at all the config still applies; it is only not kept.
    RdnConfigKeeper unkept;
    RdnConfigKeeper::Targets targets;
    targets.backhaul = &rig.backhaul;
    unkept.attach(targets);
    unkept.restore();
    ASSERT_TRUE(unkept.receive(encode(fullMessage())));
    EXPECT_TRUE(rig.backhaul.frozen);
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

inline void rdnConfigSetsTheStatusInterval() {
    RdnUplinkFixture fixture;
    fixture.gainRoute();
    fixture.tick();
    fixture.mqtt.connect();
    fixture.tick();
    ASSERT_TRUE(fixture.session->isOnline());
    fixture.tick();
    EXPECT_EQ(fixture.context.statusReportsSent, 1u);

    fixture.context.reportIntervalMs = 1000;
    fixture.tick(1000);
    EXPECT_EQ(fixture.context.statusReportsSent, 2u);
    fixture.context.reportIntervalMs = 30000;
    fixture.tick(20000);
    EXPECT_EQ(fixture.context.statusReportsSent, 2u);
    fixture.tick(10000);
    EXPECT_EQ(fixture.context.statusReportsSent, 3u);
}
