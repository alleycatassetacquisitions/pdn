#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "alleycat-server/rdn-config.pb.h"
#include "apps/backhaul/backhaul-context.hpp"
#include "apps/uplink/uplink.hpp"
#include "device/drivers/storage-interface.hpp"
#include "records/pdn-registry.hpp"

// The RDN's config: the alleycat.rdn.RdnConfig message of
// lib/alleycat-server/proto/rdn-config.proto, which the backend keeps retained on
// mc/rdn/desired/device/{node}/config. A setting a message leaves out keeps the
// value the node already runs; one never set is the firmware default below. An
// empty payload puts every setting back to its default.

/** The limits a config value is clamped to. */
namespace RdnConfigLimits {
inline constexpr uint32_t MIN_HELLO_INTERVAL_MS = 100;
inline constexpr uint32_t MAX_HELLO_INTERVAL_MS = 10000;
inline constexpr uint32_t MIN_STATUS_INTERVAL_S = 1;
inline constexpr uint32_t MAX_STATUS_INTERVAL_S = 300;
/** As many stations as a node's access point admits. */
inline constexpr uint32_t MAX_CHILDREN = 8;
inline constexpr uint32_t MIN_DEPTH = 1;
/** The deepest place a beat's path can describe. */
inline constexpr uint32_t MAX_DEPTH = MeshAdvert::MAX_PATH - 1;
}  // namespace RdnConfigLimits

/** The settings a node runs on: the defaults, changed by every config message since. */
struct RdnNodeConfig {
    /** The message's version, echoed in the status report. 0 on defaults alone. */
    uint32_t version = 0;
    bool hasEvent = false;
    std::array<uint8_t, 16> eventId{};
    /** Held for the game engine; nothing reads it yet. */
    uint32_t gameRulesVersion = 0;
    /** Held for the time client; nothing reads it yet. Empty: none named. */
    std::string timeServer;
    /** Held for the hello; nothing reads it yet. */
    uint32_t helloIntervalMs = 1000;
    uint32_t statusIntervalS = 5;
    bool frozen = false;
    uint8_t maxChildren = ParentRules{}.maxChildren;
    /** 0: not pinned. */
    uint8_t pinnedParent = 0;
    uint8_t maxDepth = ParentRules{}.maxDepth;
    /** Held for the record forwarder; nothing reads it yet. 0: no limit. */
    uint32_t recordRateLimit = 0;
    /** Held for the logger; nothing reads it yet. */
    alleycat_rdn_RdnConfig_LogLevel logLevel = alleycat_rdn_RdnConfig_LogLevel_LOG_LEVEL_INFO;
    /** True when a value was out of range and the nearest allowed one was taken. */
    bool clamped = false;
};

/** Decodes a config payload. False when the bytes are not an RdnConfig. Empty bytes are one. */
bool decodeRdnConfig(const std::string& payload, alleycat_rdn_RdnConfig& message);

/**
 * `base` with the settings `message` names laid over it, each clamped. A setting
 * the message leaves out stays as `base` has it.
 */
RdnNodeConfig resolveRdnConfig(const alleycat_rdn_RdnConfig& message,
                               const RdnNodeConfig& base = {});

/** `config` as a message naming every setting, for storage. Empty when it does not encode. */
std::string encodeRdnNodeConfig(const RdnNodeConfig& config);

/**
 * Holds the node's config and puts it into effect: the freeze, the pin and the
 * child and depth limits on the backhaul, the status interval on the uplink and
 * the event on the registry. Keeps the settings in force in storage, so a node
 * that restarts out of the broker's reach runs as it did before. Called on the
 * main loop only.
 */
class RdnConfigKeeper {
public:
    /** What a config acts on. Any may be null and is then left alone. */
    struct Targets {
        BackhaulContext* backhaul = nullptr;
        UplinkContext* uplink = nullptr;
        PdnRegistry* registry = nullptr;
        /** Null: the config is not kept across restarts. */
        StorageInterface* storage = nullptr;
    };

    /** Sets what the config acts on. Before restore() or receive(). */
    void attach(const Targets& targets) { this->targets = targets; }

    /** Applies the stored config, or the defaults when there is none or it does not read. */
    void restore();

    /**
     * Takes a config message from the broker: lays it over the running config
     * and stores the result. An empty payload is "all defaults". False when the
     * bytes are not a config, which leaves the running one as it was. A message
     * that changes nothing costs no flash write, so the retained copy that
     * arrives on every connect is free.
     */
    bool receive(const std::string& payload);

    /** The config in force. */
    const RdnNodeConfig& current() const { return config; }

    /** Config messages since boot, for the status screen. */
    struct Stats {
        /** Messages that arrived on the config topic. */
        uint32_t received = 0;
        /** Of those, the ones that changed a setting or the version. */
        uint32_t changed = 0;
        /** Of those, the ones that did not decode. */
        uint32_t refused = 0;
    };
    /** What has arrived since boot. */
    const Stats& getStats() const { return stats; }

private:
    void apply();
    /** True when the config in force differs from what storage held. */
    bool store();

    Targets targets;
    RdnNodeConfig config;
    /** What storage holds: `config` encoded, or empty when nothing is stored. */
    std::string stored;
    Stats stats;
};
