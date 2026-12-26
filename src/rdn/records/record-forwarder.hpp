#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

#include "apps/uplink/rdn-topics.hpp"
#include "device/drivers/mqtt-client-interface.hpp"
#include "device/drivers/peer-comms-interface.hpp"
#include "records/pdn-registry.hpp"

/** What the forwarder did with the record frames it heard, for telemetry. */
struct ForwarderStats {
    /** Frames the broker session took for publishing. */
    uint32_t forwarded = 0;
    /** Frames from an address the registry does not list. */
    uint32_t droppedUnknownSender = 0;
    /**
     * Frames from a listed PDN that the session could not take: it was not
     * online, or it refused the publish (no connection or no room).
     */
    uint32_t droppedOffline = 0;
};

/**
 * PROVISIONAL. Passes match and crash record frames from registered PDNs up to
 * the broker, byte for byte. How records travel and how the server's reply
 * (receipts and player data) gets back to the PDN are not specified yet; this
 * keeps records moving on the bench and is expected to be replaced.
 *
 * It parses nothing, verifies nothing, stores nothing and answers no one. A frame
 * that cannot be published now is dropped and counted, and the PDN keeps its
 * copy. Runs on the main loop: the peer comms driver delivers frames from its
 * exec().
 */
class RecordForwarder {
public:
    struct Config {
        PeerCommsInterface* peerComms = nullptr;
        MqttClientInterface* mqtt = nullptr;
        const PdnRegistry* registry = nullptr;
        RdnTopics::NodeKind nodeKind = RdnTopics::NodeKind::RDN;
        uint8_t nodeId = 0;
        /** True while the broker session is up. */
        std::function<bool()> isOnline;
    };

    /** Everything in `config` is borrowed and must outlive the forwarder. */
    explicit RecordForwarder(const Config& config);

    /** Stops hearing record frames. */
    ~RecordForwarder();

    /** One owner of the packet handlers. */
    RecordForwarder(const RecordForwarder&) = delete;
    /** Handlers registered with `this` cannot follow an assignment. */
    RecordForwarder& operator=(const RecordForwarder&) = delete;

    /** Starts hearing match and crash record frames. */
    void begin();

    /** For telemetry. */
    const ForwarderStats& getStats() const { return stats; }

private:
    void onFrame(PktType type, const uint8_t* source, const uint8_t* data, size_t length);

    Config config;
    ForwarderStats stats;
    bool listening = false;
};
