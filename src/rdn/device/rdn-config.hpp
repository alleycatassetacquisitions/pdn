#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "alleycat-server/rdn-config.pb.h"
#include "apps/backhaul/backhaul-context.hpp"
#include "device/drivers/storage-interface.hpp"
#include "device/drivers/time-sync-interface.hpp"
#include "records/pdn-registry.hpp"

// The RDN's config: the alleycat.rdn.RdnConfig message of
// lib/alleycat-server/proto/rdn-config.proto, which the backend keeps retained on
// mc/{kind}/desired/device/{node}/config. The message is the whole truth: the node
// runs exactly what the newest one says and carries nothing over from the one
// before.

/** The settings a node runs on, as one config message gives them. */
struct RdnNodeConfig {
    /** The message's version, echoed in the status report. 0 with no config. */
    uint32_t version = 0;
    bool hasEvent = false;
    std::array<uint8_t, 16> eventId{};
    /** The time server's address. Empty: none named, so the firmware's own is used. */
    std::string timeServer;
    bool frozen = false;
    /** 0: not pinned. */
    uint8_t pinnedParent = 0;
};

/** Decodes a config payload. False when the bytes are not an RdnConfig. Empty bytes are one. */
bool decodeRdnConfig(const std::string& payload, alleycat_rdn_RdnConfig& message);

/**
 * The settings `message` gives. An event id that is not 16 bytes, or is all
 * zeroes, is no event. A pinned parent that is not a node id is no pin.
 */
RdnNodeConfig resolveRdnConfig(const alleycat_rdn_RdnConfig& message);

/**
 * Holds the node's config and puts it into effect: the freeze and the pin on the
 * backhaul, the event on the registry and the server on the time client. Keeps the last message applied in
 * storage, so a node that restarts out of the broker's reach runs as it did
 * before. Called on the main loop only.
 */
class RdnConfigKeeper {
public:
    /** What a config acts on. Any may be null and is then left alone. */
    struct Targets {
        BackhaulContext* backhaul = nullptr;
        PdnRegistry* registry = nullptr;
        /** Null: the config is not kept across restarts. */
        StorageInterface* storage = nullptr;
        /** Null on a node with no time client. */
        TimeSyncInterface* timeSync = nullptr;
        /** The time server asked while the config names none. Empty: none is asked. */
        std::string defaultTimeServer;
    };

    /** Sets what the config acts on. Before restore() or receive(). */
    void attach(const Targets& targets) { this->targets = targets; }

    /** Applies the stored message, or no config when there is none or it does not read. */
    void restore();

    /**
     * Takes a config message from the broker: applies it in place of the running
     * one and stores it. An empty payload is "no config". False when the bytes
     * are not a config, which leaves the running one as it was. The same message
     * again costs no flash write, so the retained copy that arrives on every
     * connect is free.
     */
    bool receive(const std::string& payload);

    /** The config in force. */
    const RdnNodeConfig& current() const { return config; }

    /** Config messages since boot, for the status screen. */
    struct Stats {
        /** Messages that arrived on the config topic. */
        uint32_t received = 0;
        /** Of those, the ones that differed from the message in force. */
        uint32_t changed = 0;
        /** Of those, the ones that did not decode. */
        uint32_t refused = 0;
    };
    /** What has arrived since boot. */
    const Stats& getStats() const { return stats; }

private:
    void apply();

    Targets targets;
    RdnNodeConfig config;
    /** The message `config` came from; empty for no config. */
    std::string applied;
    Stats stats;
};
