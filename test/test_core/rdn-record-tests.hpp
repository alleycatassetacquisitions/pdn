#pragma once

#include <gtest/gtest.h>
#include <array>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <ArduinoJson.h>

#include "records/pdn-registry.hpp"
#include "records/record-forwarder.hpp"
#include "utils/hex.hpp"
#include "rdn-backhaul-tests.hpp"

// The provisional record forwarder: registered senders' frames go up unchanged,
// everything else is dropped and counted, and nothing is ever sent back.

namespace RdnRecordTest {

inline constexpr std::array<uint8_t, 6> RDN_MAC = {0x02, 0xBB, 0, 0, 0, 0x07};
inline constexpr std::array<uint8_t, 6> PDN_MAC = {0x02, 0xAA, 0, 0, 0, 0x01};
inline constexpr const char* REGISTRY_ENTRY =
"{\"inventory\":\"0a0b0c0d-1111-4222-8333-444455556666\",\"label\":41,\"key\":\"04"
"0000000000000000000000000000000000000000000000000000000000000000"
"0000000000000000000000000000000000000000000000000000000000000000\"}";

/** Captures what is sent over the peer-to-peer radio and delivers frames to handlers. */
class CapturePeer : public PeerCommsInterface {
public:
    /** Records the frame; the forwarder should never call this. */
    int sendData(const uint8_t* dst, PktType type, const uint8_t* data,
                 const size_t length) override {
        sent.push_back(
        {type, std::vector<uint8_t>(dst, dst + 6), std::vector<uint8_t>(data, data + length)});
        return 0;
    }
    /** Keeps the handler for receive(). */
    void setPacketHandler(PktType type, PacketCallback callback, void* ctx) override {
        handlers[type] = {std::move(callback), ctx};
    }
    /** Forgets the handler for `type`. */
    void clearPacketHandler(PktType type) override { handlers.erase(type); }
    /** Not used by the forwarder. */
    const uint8_t* getGlobalBroadcastAddress() override { return RDN_MAC.data(); }
    /** This node's address. */
    uint8_t* getMacAddress() override { return mac.data(); }
    /** Not used by the forwarder. */
    void setPeerCommsState(PeerCommsState) override {}
    /** Always enabled. */
    PeerCommsState getPeerCommsState() override { return PeerCommsState::ENABLED; }
    /** Not used by the forwarder. */
    void enable() override {}
    /** Not used by the forwarder. */
    void disable() override {}

    /** Delivers a frame to whichever handler is registered for `type`. */
    void receive(PktType type, const uint8_t* source, const std::vector<uint8_t>& frame) {
        const auto handler = handlers.find(type);
        if (handler == handlers.end()) return;
        handler->second.first(source, frame.data(), frame.size(), handler->second.second);
    }

    /** True while a handler is registered for `type`. */
    bool hears(PktType type) const { return handlers.count(type) != 0; }

    struct Sent {
        PktType type;
        std::vector<uint8_t> destination;
        std::vector<uint8_t> payload;
    };
    std::vector<Sent> sent;

private:
    std::array<uint8_t, 6> mac = RDN_MAC;
    std::map<PktType, std::pair<PacketCallback, void*>> handlers;
};

/** A forwarder for node 7 over fakes, with PDN_MAC registered. */
struct ForwarderBench {
    CapturePeer peer;
    RdnFakeMqtt mqtt;
    PdnRegistry registry;
    bool online = true;
    RecordForwarder* forwarder = nullptr;

    /** Registers PDN_MAC, connects the broker and starts the forwarder. */
    ForwarderBench() {
        EXPECT_TRUE(registry.apply(Hex::encode(PDN_MAC.data(), PDN_MAC.size()), REGISTRY_ENTRY));
        mqtt.start({});
        mqtt.connect();
        RecordForwarder::Config config;
        config.peerComms = &peer;
        config.mqtt = &mqtt;
        config.registry = &registry;
        config.nodeId = 7;
        config.isOnline = [this]() { return online; };
        forwarder = new RecordForwarder(config);
        forwarder->begin();
    }

    /** The forwarder goes first: it unregisters its handlers from the peer. */
    ~ForwarderBench() { delete forwarder; }

    /** One owner of the forwarder. */
    ForwarderBench(const ForwarderBench&) = delete;
    /** One owner of the forwarder. */
    ForwarderBench& operator=(const ForwarderBench&) = delete;

    /** The forwarder's counters. */
    const ForwarderStats& stats() const { return forwarder->getStats(); }
};

/** Frame bytes as a PDN might send them; the forwarder must not care what they say. */
inline std::vector<uint8_t> someFrame(size_t length, uint8_t seed) {
    std::vector<uint8_t> frame(length);
    for (size_t index = 0; index < length; ++index) {
        frame[index] = static_cast<uint8_t>(seed + index * 7);
    }
    return frame;
}

}  // namespace RdnRecordTest

// ---- Forwarding ----

inline void rdnForwarderDropsAFrameFromAnUnregisteredSender() {
    using namespace RdnRecordTest;
    ForwarderBench bench;
    const size_t publishesBefore = bench.mqtt.published.size();
    const std::array<uint8_t, 6> stranger = {0x02, 0xAA, 0, 0, 0, 0x99};
    for (int repeat = 0; repeat < 50; ++repeat) {
        bench.peer.receive(PktType::kMatchRecord, stranger.data(), someFrame(120, 1));
    }
    bench.peer.receive(PktType::kCrashRecord, stranger.data(), someFrame(80, 2));

    EXPECT_EQ(bench.mqtt.published.size(), publishesBefore) << "a stranger's frame was published";
    EXPECT_TRUE(bench.peer.sent.empty()) << "a stranger got a reply";
    EXPECT_EQ(bench.stats().droppedUnknownSender, 51u);
    EXPECT_EQ(bench.stats().forwarded, 0u);

    // A PDN removed from the registry is a stranger from then on.
    bench.registry.apply(Hex::encode(PDN_MAC.data(), PDN_MAC.size()), "");
    bench.peer.receive(PktType::kMatchRecord, PDN_MAC.data(), someFrame(120, 3));
    EXPECT_EQ(bench.stats().droppedUnknownSender, 52u);
    EXPECT_EQ(bench.mqtt.published.size(), publishesBefore);
}

inline void rdnForwarderPublishesARegisteredSendersFrameUnchanged() {
    using namespace RdnRecordTest;
    ForwarderBench bench;
    const std::vector<uint8_t> match = someFrame(193, 0x21);
    const std::vector<uint8_t> crash = someFrame(64, 0x40);
    bench.peer.receive(PktType::kMatchRecord, PDN_MAC.data(), match);
    bench.peer.receive(PktType::kCrashRecord, PDN_MAC.data(), crash);

    ASSERT_EQ(bench.mqtt.published.size(), 2u);
    const auto check = [&](const RdnFakeMqtt::Published& publish, const char* topic, PktType type,
                           const std::vector<uint8_t>& frame) {
        EXPECT_EQ(publish.topic, topic);
        EXPECT_EQ(publish.qos, 1);
        EXPECT_FALSE(publish.retain);
        JsonDocument document;
        ASSERT_EQ(deserializeJson(document, publish.payload), DeserializationError::Ok);
        EXPECT_EQ(document["node"].as<int>(), 7);
        EXPECT_EQ(std::string(document["mac"] | ""), "02aa00000001");
        EXPECT_EQ(document["type"].as<unsigned>(), static_cast<unsigned>(type));
        EXPECT_EQ(std::string(document["frame"] | ""), Hex::encode(frame.data(), frame.size()))
        << "the frame bytes were changed on the way up";
        EXPECT_EQ(document.as<JsonObjectConst>().size(), 4u)
        << "the envelope carries something the forwarder had to parse or work out";
    };
    check(bench.mqtt.published[0], "mc/rdn/record/07/match", PktType::kMatchRecord, match);
    check(bench.mqtt.published[1], "mc/rdn/record/07/crash", PktType::kCrashRecord, crash);

    EXPECT_EQ(bench.stats().forwarded, 2u);
    EXPECT_TRUE(bench.peer.sent.empty()) << "the forwarder answered the sender";
}

inline void rdnForwarderDropsAndCountsWhileOffline() {
    using namespace RdnRecordTest;
    ForwarderBench bench;
    const size_t publishesBefore = bench.mqtt.published.size();
    bench.online = false;
    bench.peer.receive(PktType::kMatchRecord, PDN_MAC.data(), someFrame(120, 1));
    bench.peer.receive(PktType::kCrashRecord, PDN_MAC.data(), someFrame(80, 2));
    EXPECT_EQ(bench.stats().droppedOffline, 2u);

    // Online, but the session refuses the publish: dropped the same way.
    bench.online = true;
    bench.mqtt.refusePublishes = true;
    bench.peer.receive(PktType::kMatchRecord, PDN_MAC.data(), someFrame(120, 3));
    EXPECT_EQ(bench.stats().droppedOffline, 3u);

    EXPECT_EQ(bench.mqtt.published.size(), publishesBefore);
    EXPECT_EQ(bench.stats().forwarded, 0u);
    EXPECT_TRUE(bench.peer.sent.empty()) << "no receipt, no reply while offline";

    // Nothing was kept to send later.
    bench.mqtt.refusePublishes = false;
    bench.peer.receive(PktType::kMatchRecord, PDN_MAC.data(), someFrame(120, 4));
    EXPECT_EQ(bench.mqtt.published.size(), publishesBefore + 1);
    EXPECT_EQ(bench.stats().forwarded, 1u);
}

inline void rdnForwarderStopsHearingWhenItGoes() {
    using namespace RdnRecordTest;
    CapturePeer peer;
    RdnFakeMqtt mqtt;
    PdnRegistry registry;
    RecordForwarder::Config config;
    config.peerComms = &peer;
    config.mqtt = &mqtt;
    config.registry = &registry;
    config.isOnline = []() { return true; };
    RecordForwarder* forwarder = new RecordForwarder(config);
    forwarder->begin();
    EXPECT_TRUE(peer.hears(PktType::kMatchRecord));
    EXPECT_TRUE(peer.hears(PktType::kCrashRecord));
    delete forwarder;
    EXPECT_FALSE(peer.hears(PktType::kMatchRecord));
    EXPECT_FALSE(peer.hears(PktType::kCrashRecord));
}

// ---- Registry ----

inline void rdnRegistryAppliesAndRemovesEntries() {
    PdnRegistry registry;
    const std::string key(130, '0');
    const std::string valid =
    "{\"inventory\":\"0a0b0c0d-1111-4222-8333-444455556666\",\"label\":41,"
    "\"key\":\"04" +
    key.substr(2) + "\"}";
    const uint8_t mac[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};

    EXPECT_TRUE(registry.apply("aabbccddeeff", valid));
    const PdnRegistryEntry* entry = registry.find(mac);
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(entry->label, 41);
    EXPECT_EQ(entry->inventory[0], 0x0a);
    EXPECT_EQ(entry->publicKey[0], 0x04);

    EXPECT_FALSE(registry.apply("aabbccddeeff", "{\"inventory\":\"nope\"}"));
    EXPECT_FALSE(registry.apply("aabbccddee", valid)) << "a short MAC";
    EXPECT_FALSE(registry.apply("aabbccddeeff", "{\"inventory\":\"0a0b0c0d-1111-4222-8333-"
                                                "444455556666\",\"label\":0,\"key\":\"04" +
                                                key.substr(2) + "\"}"))
    << "label 0";
    EXPECT_FALSE(registry.apply("aabbccddeeff", "{\"inventory\":\"0a0b0c0d-1111-4222-8333-"
                                                "444455556666\",\"label\":41,\"key\":\"" +
                                                key + "\"}"))
    << "a compressed or malformed point";
    ASSERT_NE(registry.find(mac), nullptr) << "a malformed message removed a good entry";
    EXPECT_EQ(registry.size(), 1u);

    EXPECT_TRUE(registry.apply("AABBCCDDEEFF", ""));
    EXPECT_EQ(registry.find(mac), nullptr);

    std::array<uint8_t, 16> event{};
    EXPECT_FALSE(registry.getEvent(event));
    const std::array<uint8_t, 16> uuid = {0x11, 0x11, 0x11, 0x11, 0x22, 0x22, 0x43, 0x33,
                                          0x84, 0x44, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55};
    registry.setEvent(uuid.data());
    ASSERT_TRUE(registry.getEvent(event));
    EXPECT_EQ(event, uuid);
    registry.setEvent(std::array<uint8_t, 16>{}.data());
    EXPECT_FALSE(registry.getEvent(event)) << "an all-zero event is no event";
    registry.setEvent(uuid.data());
    registry.setEvent(nullptr);
    EXPECT_FALSE(registry.getEvent(event)) << "no event must clear the event";
}
