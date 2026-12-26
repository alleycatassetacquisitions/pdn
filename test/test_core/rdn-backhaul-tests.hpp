#pragma once

#include <gtest/gtest.h>
#include <array>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "apps/backhaul/backhaul.hpp"
#include "apps/backhaul/backhaul-states.hpp"
#include "apps/uplink/rdn-topics.hpp"
#include "apps/uplink/uplink.hpp"

// A bench of simulated RDNs. Each has the real BackhaulApp over fake drivers; the
// fakes share one "air" that decides who hears whom and how strongly. Time is a
// counter the test advances, so every run is the same.

namespace RdnSim {

inline constexpr int OUT_OF_RANGE = -120;
inline constexpr uint32_t STEP_MS = 10;
inline constexpr uint32_t JOIN_TAKES_MS = 70;

class Node;

struct Air {
    /** 32 bits wide, like every RDN time value, so it wraps where the device clock does. */
    uint32_t nowMs = 1000;
    std::map<uint8_t, Node*> nodes;
    std::map<std::pair<uint8_t, uint8_t>, int> signal;

    /** Sets the signal between two nodes, the same in both directions. */
    void link(uint8_t left, uint8_t right, int rssi) {
        signal[{left, right}] = rssi;
        signal[{right, left}] = rssi;
    }

    /** What `to` hears from `from`, or OUT_OF_RANGE. */
    int rssi(uint8_t from, uint8_t to) const {
        const auto found = signal.find({from, to});
        return found != signal.end() ? found->second : OUT_OF_RANGE;
    }
};

class FakeUplink : public UplinkInterface {
public:
    bool wired = false;
    bool isDefaultRoute = false;
    /** True while the test says the cable is in. */
    bool hasAddress() override { return wired; }
    /** Records that the root sent its traffic out of the wire. */
    void makeDefaultRoute() override { isDefaultRoute = true; }
};

/** One node's radio: the ESP-NOW side and the access-point/station side over the shared air. */
class Node : public PeerCommsInterface, public MeshInterface {
public:
    /** Joins `air` as node `id`, powered off. */
    Node(Air& air, uint8_t id)
        : air(air)
        , id(id) {
        mac = {0x02, 0, 0, 0, 0, id};
        air.nodes[id] = this;
        context.mesh = this;
        context.uplink = &uplink;
        context.peerComms = this;
        context.nodeId = id;
        context.nowMs = [&air]() { return air.nowMs; };
        context.advertiseNoRoute();
        app = new BackhaulApp(&context);
    }

    /** The app releases its packet handler as it goes, so it goes before the handler table. */
    ~Node() override { delete app; }

    /** The air holds this node by address. */
    Node(const Node&) = delete;
    /** The air holds this node by address. */
    Node& operator=(const Node&) = delete;

    /** Mounts the backhaul app. */
    void powerOn() {
        alive = true;
        app->onStateMounted(nullptr);
    }

    /** The node vanishes from the air: no beats, no association either way. */
    void powerOff() {
        alive = false;
        parent = 0;
        link = MeshLinkState::DOWN;
    }

    /** One pass: settles a pending join, drops a dead parent's association, runs the app. */
    void tick() {
        if (!alive) return;
        // A parent that died takes the association with it, well after its beats stop.
        const bool willSucceed =
        parentReachable() && joiningTheRealRadio() && !refuseJoins && parent != refuseJoinsTo;
        const uint32_t takes = willSucceed ? JOIN_TAKES_MS : failedJoinTakesMs;
        if (link == MeshLinkState::JOINING && air.nowMs - joinStartedAtMs >= takes) {
            const bool refusedNow = refuseJoins || parent == refuseJoinsTo;
            link = parentReachable() && joiningTheRealRadio() && !refusedNow ? MeshLinkState::UP
                                                                             : MeshLinkState::DOWN;
        }
        if (link == MeshLinkState::UP && !parentReachable() &&
            air.nowMs - parentGoneAtMs() > ASSOCIATION_TIMEOUT_MS) {
            link = MeshLinkState::DOWN;
        }
        app->onStateLoop(nullptr);
    }

    /** The backhaul state id the app last wrote. */
    int state() const { return context.stateId; }

    /** Delivers one beat frame to this node as if `source` had sent it at `rssi`. */
    void hear(const uint8_t* source, const uint8_t* data, size_t length, int rssi) {
        const auto handler = handlers.find(PktType::kRdnBeat);
        if (handler == handlers.end()) return;
        forcedRssi = rssi;
        handler->second.first(source, data, length, handler->second.second);
        forcedRssi = 0;
    }
    /** What this node beats. */
    const MeshAdvert& advert() const { return context.advert; }

    // --- PeerCommsInterface ---
    /** Delivers the frame to every live node in range, whatever the destination. */
    int sendData(const uint8_t*, PktType type, const uint8_t* data, const size_t length) override {
        for (auto& [otherId, other] : air.nodes) {
            if (otherId == id || !other->alive || air.rssi(id, otherId) <= OUT_OF_RANGE) continue;
            auto handler = other->handlers.find(type);
            if (handler == other->handlers.end()) continue;
            other->lastHeardFrom = id;
            handler->second.first(mac.data(), data, length, handler->second.second);
        }
        ++framesSent;
        return 0;
    }
    /** Keeps the handler for frames of `type`. */
    void setPacketHandler(PktType type, PacketCallback callback, void* ctx) override {
        handlers[type] = {std::move(callback), ctx};
    }
    /** Forgets the handler for `type`. */
    void clearPacketHandler(PktType type) override { handlers.erase(type); }
    /** FF:FF:FF:FF:FF:FF. */
    const uint8_t* getGlobalBroadcastAddress() override { return BROADCAST.data(); }
    /** 02:00:00:00:00:{id}. */
    uint8_t* getMacAddress() override { return mac.data(); }
    /** Not used by the backhaul. */
    void setPeerCommsState(PeerCommsState) override {}
    /** Always enabled. */
    PeerCommsState getPeerCommsState() override { return PeerCommsState::ENABLED; }
    /** Not used by the backhaul. */
    void enable() override {}
    /** Not used by the backhaul. */
    void disable() override {}
    /** The forced signal of a frame from hear(), else the air's signal from that node. */
    int getRssiForPeer(const uint8_t* peerMac) override {
        return forcedRssi != 0 ? forcedRssi : air.rssi(peerMac[5], id);
    }

    // --- MeshInterface ---
    /** Always starts. */
    bool start(uint8_t) override { return true; }
    /** Starts an association that tick() settles after JOIN_TAKES_MS. */
    bool join(uint8_t parentNodeId, const uint8_t* parentMac) override {
        ++joins;
        parent = parentNodeId;
        std::memcpy(joinMac.data(), parentMac, joinMac.size());
        link = MeshLinkState::JOINING;
        joinStartedAtMs = air.nowMs;
        return true;
    }
    /** Drops the association at once. */
    void leave() override {
        parent = 0;
        link = MeshLinkState::DOWN;
    }
    /** The association as tick() last left it. */
    MeshLinkState getLinkState() override { return link; }
    /** The address joined, once the link is up. */
    bool getParentAddress(uint8_t* out) override {
        if (link != MeshLinkState::UP) return false;
        std::memcpy(out, joinMac.data(), joinMac.size());
        return true;
    }
    /** The node id this node is associated to, or 0. */
    uint8_t getParentNodeId() const { return parent; }
    /** Live nodes whose association to this node is up. */
    uint8_t getChildCount() override {
        uint8_t count = 0;
        for (auto& [otherId, other] : air.nodes) {
            if (other->alive && other->parent == id && other->link == MeshLinkState::UP) ++count;
        }
        return count;
    }
    /** Takes the default route off the wire. */
    void makeDefaultRoute() override { uplink.isDefaultRoute = false; }

    /** Makes this node's association attempts fail, as a parent that refuses it would. */
    bool refuseJoins = false;
    /** How long a join that will fail takes to fail. On a radio it can be the whole join timeout.
     */
    uint32_t failedJoinTakesMs = JOIN_TAKES_MS;
    /** Fails association attempts to this one node id only. */
    uint8_t refuseJoinsTo = 0;
    int forcedRssi = 0;

    Air& air;
    const uint8_t id;
    FakeUplink uplink;
    BackhaulContext context;
    BackhaulApp* app = nullptr;
    bool alive = false;
    uint32_t joins = 0;
    uint32_t framesSent = 0;

private:
    static constexpr uint32_t ASSOCIATION_TIMEOUT_MS = 6000;
    static constexpr std::array<uint8_t, 6> BROADCAST = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

    // An association only succeeds with the access point of the radio it names.
    bool joiningTheRealRadio() const {
        const auto found = air.nodes.find(parent);
        return found != air.nodes.end() && found->second->mac == joinMac;
    }

    bool parentReachable() const {
        const auto found = air.nodes.find(parent);
        return found != air.nodes.end() && found->second->alive &&
               air.rssi(parent, id) > OUT_OF_RANGE;
    }

    uint32_t parentGoneAtMs() const {
        const MeshNeighbor* neighbor = context.neighbors.find(parent);
        return neighbor != nullptr ? neighbor->heardAtMs : 0;
    }

    std::array<uint8_t, 6> mac{};
    std::array<uint8_t, 6> joinMac{};
    std::map<PktType, std::pair<PacketCallback, void*>> handlers;
    uint8_t lastHeardFrom = 0;
    uint8_t parent = 0;
    MeshLinkState link = MeshLinkState::DOWN;
    uint32_t joinStartedAtMs = 0;
};

struct Bench {
    Air air;
    std::map<uint8_t, Node*> nodes;

    /** No nodes yet. */
    Bench() = default;

    /** Deletes every node it added. */
    ~Bench() {
        for (auto& [id, node] : nodes)
            delete node;
    }

    /** Owns its nodes. */
    Bench(const Bench&) = delete;
    /** Owns its nodes. */
    Bench& operator=(const Bench&) = delete;

    /** Adds node `id`, powered off; `wired` makes it a root once on. */
    Node& add(uint8_t id, bool wired = false) {
        nodes[id] = new Node(air, id);
        nodes[id]->uplink.wired = wired;
        return *nodes[id];
    }

    /** Powers every node on at the same moment. */
    void powerOnAll() {
        for (auto& [id, node] : nodes)
            node->powerOn();
    }

    /** Advances the clock by `milliseconds` in STEP_MS steps, ticking every node each step. */
    void run(uint32_t milliseconds) {
        for (uint32_t elapsed = 0; elapsed < milliseconds; elapsed += STEP_MS) {
            air.nowMs += STEP_MS;
            for (auto& [id, node] : nodes)
                node->tick();
        }
    }

    /** Runs until `done()` holds; returns the milliseconds it took, or -1 past the limit. */
    template <class Done> long runUntil(Done done, uint32_t limitMs) {
        for (uint32_t elapsed = 0; elapsed <= limitMs; elapsed += STEP_MS) {
            if (done()) return static_cast<long>(elapsed);
            run(STEP_MS);
        }
        return -1;
    }

    /** Node `id`, which must have been added. */
    Node& at(uint8_t id) { return *nodes.at(id); }
};

inline std::vector<uint8_t> pathOf(const Node& node) {
    return {node.advert().path.begin(), node.advert().path.begin() + node.advert().pathLength};
}

}  // namespace RdnSim

// ---- Advert ----

inline void rdnAdvertRoundTrips() {
    MeshAdvert sent;
    sent.nodeId = 7;
    sent.depth = 2;
    sent.childCount = 3;
    sent.routeToRoot = true;
    sent.frozen = true;
    sent.pathLength = 3;
    sent.path = {7, 4, 2};
    uint8_t wire[MeshAdvert::MAX_ENCODED_SIZE];
    const size_t length = sent.encode(wire);
    ASSERT_EQ(length, 9u);

    MeshAdvert heard;
    ASSERT_TRUE(MeshAdvert::decode(wire, length, heard));
    EXPECT_EQ(heard.nodeId, 7);
    EXPECT_EQ(heard.depth, 2);
    EXPECT_EQ(heard.childCount, 3);
    EXPECT_TRUE(heard.routeToRoot);
    EXPECT_TRUE(heard.frozen);
    EXPECT_TRUE(heard.pathContains(4));
    EXPECT_FALSE(heard.pathContains(9));
}

inline void rdnAdvertRejectsMalformedFrames() {
    MeshAdvert sent;
    sent.nodeId = 7;
    sent.pathLength = 2;
    sent.path = {7, 2};
    uint8_t wire[MeshAdvert::MAX_ENCODED_SIZE];
    const size_t length = sent.encode(wire);
    MeshAdvert heard;

    EXPECT_FALSE(MeshAdvert::decode(wire, length - 1, heard)) << "truncated";
    EXPECT_FALSE(MeshAdvert::decode(wire, length + 1, heard)) << "trailing byte";
    wire[0] = MeshAdvert::VERSION + 1;
    EXPECT_FALSE(MeshAdvert::decode(wire, length, heard)) << "another version";
    wire[0] = MeshAdvert::VERSION;
    wire[5] = MeshAdvert::MAX_PATH + 1;
    EXPECT_FALSE(MeshAdvert::decode(wire, 6 + MeshAdvert::MAX_PATH + 1, heard)) << "overlong path";
}

// ---- Parent choice ----

inline const uint8_t* rdnMac(uint8_t id) {
    static std::array<std::array<uint8_t, 6>, 256> macs{};
    macs[id] = {0x02, 0, 0, 0, 0, id};
    return macs[id].data();
}

inline MeshAdvert rdnRoutedAdvert(uint8_t id, uint8_t depth, std::initializer_list<uint8_t> path) {
    MeshAdvert advert;
    advert.nodeId = id;
    advert.depth = depth;
    advert.routeToRoot = true;
    advert.pathLength = static_cast<uint8_t>(path.size());
    std::copy(path.begin(), path.end(), advert.path.begin());
    return advert;
}

inline void rdnSelectorPrefersShallowAmongGoodSignals() {
    NeighborTable table;
    ParentSelector selector;
    table.note(rdnMac(2), rdnRoutedAdvert(2, 0, {2}), -70, 1000);
    table.note(rdnMac(3), rdnRoutedAdvert(3, 1, {3, 2}), -40, 1000);
    EXPECT_EQ(selector.choose(table, 9, 1000), 2) << "a good root beats a louder relay";

    NeighborTable weakRoot;
    weakRoot.note(rdnMac(2), rdnRoutedAdvert(2, 0, {2}), -80, 1000);
    weakRoot.note(rdnMac(3), rdnRoutedAdvert(3, 1, {3, 2}), -60, 1000);
    EXPECT_EQ(selector.choose(weakRoot, 9, 1000), 3) << "a weak root loses to a good relay";
}

inline void rdnSelectorRefusesUnusableParents() {
    ParentSelector selector;
    const auto only = [&](const MeshAdvert& advert, int rssi, uint32_t heardAt) {
        NeighborTable table;
        table.note(rdnMac(advert.nodeId), advert, rssi, heardAt);
        return selector.choose(table, 9, 5000);
    };

    EXPECT_EQ(only(rdnRoutedAdvert(3, 1, {3, 2}), -60, 5000), 3) << "the usable baseline";
    EXPECT_EQ(only(rdnRoutedAdvert(3, 2, {3, 9, 2}), -60, 5000), 0) << "its path runs through us";
    EXPECT_EQ(only(rdnRoutedAdvert(3, 1, {3, 2}), -90, 5000), 0) << "too weak";
    EXPECT_EQ(only(rdnRoutedAdvert(3, 1, {3, 2}), -60, 3000), 0) << "not heard lately";
    EXPECT_EQ(only(rdnRoutedAdvert(9, 1, {9, 2}), -60, 5000), 0) << "our own id";

    MeshAdvert noRoute = rdnRoutedAdvert(3, 1, {3, 2});
    noRoute.routeToRoot = false;
    EXPECT_EQ(only(noRoute, -60, 5000), 0) << "no route to a root";

    MeshAdvert full = rdnRoutedAdvert(3, 1, {3, 2});
    full.childCount = ParentRules{}.maxChildren;
    EXPECT_EQ(only(full, -60, 5000), 0) << "no room";

    // The design's limits: a node takes 4 children and sits at most 3 hops down.
    EXPECT_EQ(ParentRules{}.maxChildren, 4);
    EXPECT_EQ(ParentRules{}.maxDepth, 3);
    NeighborTable depths;
    depths.note(rdnMac(3), rdnRoutedAdvert(3, 3, {3, 5, 4, 2}), -60, 5000);
    EXPECT_EQ(selector.choose(depths, 9, 5000), 0) << "joining it would put us past the depth limit";
    depths.note(rdnMac(4), rdnRoutedAdvert(4, 2, {4, 5, 2}), -60, 5000);
    EXPECT_EQ(selector.choose(depths, 9, 5000), 4) << "a parent that leaves us at the limit is fine";

    MeshAdvert deepest = rdnRoutedAdvert(3, 7, {3, 8, 7, 6, 5, 4, 10, 2});
    EXPECT_EQ(only(deepest, -60, 5000), 0) << "its path cannot be extended";

    NeighborTable avoiding;
    avoiding.note(rdnMac(3), rdnRoutedAdvert(3, 1, {3, 2}), -60, 5000);
    avoiding.avoid(3, 4000);
    EXPECT_EQ(selector.choose(avoiding, 9, 5000), 0) << "being avoided";
    avoiding.note(rdnMac(3), rdnRoutedAdvert(3, 1, {3, 2}), -60, 9500);
    EXPECT_EQ(selector.choose(avoiding, 9, 9500), 3) << "the avoid time has passed";
}

inline void rdnAvoidTimeDoublesWithEachFailedJoin() {
    ParentSelector selector;
    NeighborTable table;
    const uint32_t base = ParentRules{}.avoidMs;
    uint32_t now = 100000;
    const auto eligibleAfter = [&](uint32_t elapsed) {
        // A fresh beat at the moment asked about, so only the avoid decides.
        table.note(rdnMac(3), rdnRoutedAdvert(3, 1, {3, 2}), -60, now + elapsed);
        return selector.choose(table, 9, now + elapsed) == 3;
    };

    table.note(rdnMac(3), rdnRoutedAdvert(3, 1, {3, 2}), -60, now);
    table.noteJoinFailed(3, now);
    EXPECT_FALSE(eligibleAfter(2 * base - 100)) << "one failure: avoided for twice the base";
    EXPECT_TRUE(eligibleAfter(2 * base));

    now += 10 * base;
    table.noteJoinFailed(3, now);
    table.noteJoinFailed(3, now);
    EXPECT_FALSE(eligibleAfter(8 * base - 100)) << "three in a row: eight times the base";
    EXPECT_TRUE(eligibleAfter(8 * base));

    // It tops out, so a parent is never written off for good.
    now += 100 * base;
    for (int failure = 0; failure < 20; ++failure)
        table.noteJoinFailed(3, now);
    EXPECT_TRUE(eligibleAfter((base << NeighborTable::MAX_FAILED_JOINS)));

    // A join that works wipes the record.
    now += 1000 * base;
    table.lockParent(3, rdnMac(3), now);
    table.unlockParent(3);
    table.avoid(3, now);
    EXPECT_FALSE(eligibleAfter(base - 100));
    EXPECT_TRUE(eligibleAfter(base)) << "after a good join, a loss costs only the base time";
}

inline void rdnSelectorLeavesAWorkingParentOnlyForAClearGain() {
    ParentSelector selector;
    const auto neighbor = [](uint8_t id, uint8_t depth, int rssi) {
        MeshNeighbor result;
        result.heard = true;
        result.advert.nodeId = id;
        result.advert.depth = depth;
        result.rssi = rssi;
        return result;
    };
    EXPECT_FALSE(selector.shouldSwitch(neighbor(3, 1, -60), neighbor(4, 1, -55)))
    << "five decibels is not worth a re-join";
    EXPECT_TRUE(selector.shouldSwitch(neighbor(3, 1, -60), neighbor(4, 1, -50)));
    EXPECT_TRUE(selector.shouldSwitch(neighbor(3, 2, -60), neighbor(4, 1, -70)))
    << "a shallower good parent";
    EXPECT_FALSE(selector.shouldSwitch(neighbor(3, 1, -60), neighbor(4, 0, -80)))
    << "a shallower parent below good signal";
    EXPECT_TRUE(selector.shouldSwitch(neighbor(3, 1, -80), neighbor(4, 2, -60)))
    << "from a weak parent to a good one";
}

// ---- The tree ----

inline void rdnChainFormsThroughARelay() {
    RdnSim::Bench bench;
    bench.add(2, /*wired=*/true);
    bench.add(3);
    bench.add(4);
    bench.air.link(2, 3, -55);
    bench.air.link(3, 4, -55);  // 4 cannot hear the root at all
    bench.powerOnAll();

    const long took = bench.runUntil([&]() { return bench.at(4).advert().routeToRoot; }, 10000);
    ASSERT_GE(took, 0) << "the leaf never got a route";

    EXPECT_EQ(bench.at(2).state(), BackhaulStateId::ROOT);
    EXPECT_TRUE(bench.at(2).uplink.isDefaultRoute);
    EXPECT_EQ(bench.at(3).state(), BackhaulStateId::CHILD);
    EXPECT_EQ(bench.at(3).getParentNodeId(), 2);
    EXPECT_EQ(bench.at(3).advert().depth, 1);
    EXPECT_EQ(bench.at(4).getParentNodeId(), 3);
    EXPECT_EQ(bench.at(4).advert().depth, 2);
    EXPECT_EQ(RdnSim::pathOf(bench.at(4)), (std::vector<uint8_t>{4, 3, 2}));
    EXPECT_FALSE(bench.at(4).uplink.isDefaultRoute);
}

inline void rdnOrphanFindsAnotherParent() {
    RdnSim::Bench bench;
    bench.add(2, /*wired=*/true);
    bench.add(3);
    bench.add(4);
    bench.add(5);
    bench.air.link(2, 3, -55);
    bench.air.link(2, 4, -55);
    bench.air.link(3, 5, -50);
    bench.air.link(4, 5, -65);
    bench.powerOnAll();
    ASSERT_GE(bench.runUntil([&]() { return bench.at(5).advert().routeToRoot; }, 10000), 0);
    ASSERT_EQ(bench.at(5).getParentNodeId(), 3) << "the stronger of two equal-depth relays";

    bench.at(3).powerOff();
    const long took = bench.runUntil(
    [&]() { return bench.at(5).getParentNodeId() == 4 && bench.at(5).advert().routeToRoot; },
    10000);
    ASSERT_GE(took, 0) << "the orphan never re-joined";
    EXPECT_LE(took, 2500) << "five missed beats, then one join";
    EXPECT_EQ(bench.at(5).context.parentLosses, 1u);
    EXPECT_EQ(RdnSim::pathOf(bench.at(5)), (std::vector<uint8_t>{5, 4, 2}));
}

inline void rdnNoNodeClaimsARouteAfterTheOnlyRootDies() {
    RdnSim::Bench bench;
    bench.add(2, /*wired=*/true);
    for (uint8_t id : {3, 4, 5})
        bench.add(id);
    // Every relay hears every other relay; only 3 hears the root.
    bench.air.link(2, 3, -55);
    bench.air.link(3, 4, -55);
    bench.air.link(3, 5, -55);
    bench.air.link(4, 5, -55);
    bench.powerOnAll();
    ASSERT_GE(
    bench.runUntil(
    [&]() { return bench.at(4).advert().routeToRoot && bench.at(5).advert().routeToRoot; }, 15000),
    0);

    bench.at(2).powerOff();
    // Long enough for every grace period and several rounds of re-choosing.
    bench.run(30000);
    for (uint8_t id : {3, 4, 5}) {
        EXPECT_FALSE(bench.at(id).advert().routeToRoot) << "node " << int(id) << " claims a route";
        EXPECT_NE(bench.at(id).state(), BackhaulStateId::CHILD)
        << "node " << int(id) << " is joined to a node with no root above it";
    }
}

inline void rdnTreeReformsWhenASecondRootAppears() {
    RdnSim::Bench bench;
    bench.add(2, /*wired=*/true);
    bench.add(3);
    bench.add(6);  // a PoE unit with no cable yet
    bench.air.link(2, 3, -55);
    bench.air.link(3, 6, -55);
    bench.powerOnAll();
    ASSERT_GE(bench.runUntil([&]() { return bench.at(6).advert().routeToRoot; }, 10000), 0);
    ASSERT_EQ(bench.at(6).state(), BackhaulStateId::CHILD);

    bench.at(6).uplink.wired = true;  // someone plugs it in
    ASSERT_GE(bench.runUntil([&]() { return bench.at(6).state() == BackhaulStateId::ROOT; }, 1000),
              0);
    EXPECT_EQ(bench.at(6).advert().depth, 0);
    EXPECT_EQ(bench.at(6).getParentNodeId(), 0);

    bench.at(2).powerOff();  // the first root dies; 3 must move under the new one
    const long took = bench.runUntil(
    [&]() { return bench.at(3).getParentNodeId() == 6 && bench.at(3).advert().routeToRoot; },
    10000);
    ASSERT_GE(took, 0);
    EXPECT_EQ(RdnSim::pathOf(bench.at(3)), (std::vector<uint8_t>{3, 6}));

    bench.at(6).uplink.wired = false;  // and the cable comes out again
    ASSERT_GE(bench.runUntil([&]() { return !bench.at(3).advert().routeToRoot; }, 5000), 0)
    << "a child kept advertising a route its root no longer has";
}

inline void rdnFrozenTopologyHoldsAWorkingParent() {
    const auto build = [](RdnSim::Bench& bench) {
        bench.add(2, /*wired=*/true);
        bench.add(3);
        bench.add(4);
        bench.air.link(2, 3, -55);
        bench.air.link(3, 4, -55);
        bench.powerOnAll();
        EXPECT_GE(bench.runUntil([&]() { return bench.at(4).advert().routeToRoot; }, 10000), 0);
        EXPECT_EQ(bench.at(4).getParentNodeId(), 3);
        // The leaf is carried to within good range of the root.
        bench.air.link(2, 4, -55);
    };

    RdnSim::Bench released;
    build(released);
    released.run(15000);
    EXPECT_EQ(released.at(4).getParentNodeId(), 2)
    << "an unfrozen leaf should take the shorter path";

    RdnSim::Bench frozen;
    build(frozen);
    frozen.at(4).context.frozen = true;
    frozen.run(15000);
    EXPECT_EQ(frozen.at(4).getParentNodeId(), 3) << "a frozen leaf left a working parent";

    frozen.at(3).powerOff();
    EXPECT_GE(frozen.runUntil([&]() { return frozen.at(4).getParentNodeId() == 2; }, 5000), 0)
    << "frozen must not stop a leaf replacing a dead parent";
}

inline void rdnPinnedParentOutranksTheSelectorButNotADeadParent() {
    RdnSim::Bench bench;
    bench.add(2, /*wired=*/true);
    bench.add(3);
    bench.add(4);
    // Everyone hears everyone well, so unpinned, both relays would join the root.
    bench.air.link(2, 3, -50);
    bench.air.link(2, 4, -50);
    bench.air.link(3, 4, -50);
    bench.at(4).context.pinnedParent = 3;
    bench.powerOnAll();
    ASSERT_GE(bench.runUntil([&]() { return bench.at(4).advert().routeToRoot; }, 10000), 0);
    EXPECT_EQ(bench.at(4).getParentNodeId(), 3);
    EXPECT_EQ(RdnSim::pathOf(bench.at(4)), (std::vector<uint8_t>{4, 3, 2}));
    bench.run(25000);
    EXPECT_EQ(bench.at(4).getParentNodeId(), 3) << "a pinned leaf shopped for a better parent";

    // Pinning a joined node moves it without waiting for the next reconsideration.
    bench.at(3).context.pinnedParent = 0;
    bench.at(4).context.pinnedParent = 2;
    EXPECT_GE(bench.runUntil([&]() { return bench.at(4).getParentNodeId() == 2; }, 1000), 0);

    bench.at(4).context.pinnedParent = 3;
    ASSERT_GE(bench.runUntil([&]() { return bench.at(4).getParentNodeId() == 3; }, 1000), 0);
    bench.at(3).powerOff();
    const long took = bench.runUntil(
    [&]() { return bench.at(4).getParentNodeId() == 2 && bench.at(4).advert().routeToRoot; },
    30000);
    ASSERT_GE(took, 0) << "a dead pinned parent stranded its child";

    // A pinned parent that has simply never been heard is waited for, for the
    // fallback time and no longer.
    RdnSim::Bench waiting;
    waiting.add(2, /*wired=*/true);
    waiting.add(4);
    waiting.air.link(2, 4, -50);
    waiting.at(4).context.pinnedParent = 9;
    waiting.powerOnAll();
    waiting.run(9000);
    EXPECT_FALSE(waiting.at(4).advert().routeToRoot)
    << "the pin was abandoned before the fallback time";
    EXPECT_GE(waiting.runUntil([&]() { return waiting.at(4).advert().routeToRoot; }, 4000), 0)
    << "a pinned parent that never appears stranded the node";
}

inline void rdnForgedBeatCannotRewriteALiveNeighbour() {
    RdnSim::Bench bench;
    bench.add(2, /*wired=*/true);
    for (uint8_t id : {3, 4})
        bench.add(id);
    bench.air.link(2, 3, -55);
    bench.air.link(2, 4, -55);
    bench.powerOnAll();
    ASSERT_GE(
    bench.runUntil(
    [&]() { return bench.at(3).advert().routeToRoot && bench.at(4).advert().routeToRoot; }, 10000),
    0);

    // A stranger's radio, in range of everyone, claims to be the root and lists
    // the root's children in its path: the frame that would read as a loop.
    MeshAdvert forged;
    forged.nodeId = 2;
    forged.depth = 1;
    forged.routeToRoot = true;
    forged.pathLength = 3;
    forged.path = {2, 3, 4};
    uint8_t frame[MeshAdvert::MAX_ENCODED_SIZE];
    const size_t length = forged.encode(frame);
    const std::array<uint8_t, 6> stranger = {0x02, 0xEE, 0, 0, 0, 0x99};
    for (int repeat = 0; repeat < 20; ++repeat) {
        for (uint8_t id : {3, 4})
            bench.at(id).hear(stranger.data(), frame, length, -40);
        bench.run(100);
    }
    for (uint8_t id : {3, 4}) {
        EXPECT_EQ(bench.at(id).getParentNodeId(), 2) << "node " << int(id) << " left the root";
        EXPECT_TRUE(bench.at(id).advert().routeToRoot);
        EXPECT_EQ(bench.at(id).context.parentLosses, 0u);
    }
}

inline void rdnStrangerBeatingFirstCannotHoldAnId() {
    RdnSim::Bench bench;
    bench.add(2, /*wired=*/true);
    bench.add(3);
    bench.air.link(2, 3, -55);
    // A stranger, from its own address, beats under the root's id before node 3
    // has heard the root at all, and keeps doing so: "node 2 has no route".
    MeshAdvert claim;
    claim.nodeId = 2;
    claim.pathLength = 1;
    claim.path = {2};
    uint8_t frame[MeshAdvert::MAX_ENCODED_SIZE];
    const size_t length = claim.encode(frame);
    const std::array<uint8_t, 6> stranger = {0x02, 0xEE, 0, 0, 0, 0x99};
    bench.at(3).powerOn();
    bench.at(3).hear(stranger.data(), frame, length, -40);
    bench.at(2).powerOn();

    uint32_t routedSteps = 0;
    const uint32_t steps = 12000;
    for (uint32_t step = 0; step < steps; ++step) {
        if (step % 500 == 0) bench.at(3).hear(stranger.data(), frame, length, -40);
        bench.run(RdnSim::STEP_MS);
        if (bench.at(3).advert().routeToRoot) ++routedSteps;
    }
    EXPECT_EQ(bench.at(3).getParentNodeId(), 2);
    EXPECT_GE(routedSteps * 100 / steps, 90u) << "a stranger held the root's id";
    EXPECT_EQ(bench.at(3).context.parentLosses, 0u)
    << "a stranger's beat changed what a child believes about its joined parent";
}

inline void rdnOneRadioHoldsOneNodeId() {
    NeighborTable table;
    const uint8_t* radio = rdnMac(200);
    // The same radio speaks for ten ids, twice over.
    for (int pass = 0; pass < 2; ++pass) {
        for (uint8_t id = 50; id < 60; ++id) {
            table.note(radio, rdnRoutedAdvert(id, 0, {id}), -40, 1000 + pass * 100 + id);
        }
    }
    int heard = 0;
    table.forEach([&](const MeshNeighbor&) { ++heard; });
    EXPECT_EQ(heard, 1) << "one radio is holding several node ids";
    EXPECT_NE(table.find(59), nullptr) << "the id it spoke for last is the one it keeps";

    // The joined parent's entry is the exception: no beat removes it.
    table.note(rdnMac(2), rdnRoutedAdvert(2, 0, {2}), -50, 2000);
    table.lockParent(2, rdnMac(2), 2000);
    table.note(rdnMac(2), rdnRoutedAdvert(7, 0, {7}), -50, 2100);
    EXPECT_NE(table.find(2), nullptr) << "a beat removed the joined parent";
}

inline void rdnFakeRootsCostABoundedOutage() {
    RdnSim::Bench bench;
    bench.add(2, /*wired=*/true);
    bench.add(3);
    bench.air.link(2, 3, -70);
    // On a radio a join that fails can take the whole join timeout.
    bench.at(3).failedJoinTakesMs = 3000;
    bench.powerOnAll();
    ASSERT_GE(bench.runUntil([&]() { return bench.at(3).advert().routeToRoot; }, 10000), 0);

    // One radio presenting fifty node ids in turn as loud roots. None can be
    // joined. Thirty minutes of it.
    const std::array<uint8_t, 6> stranger = {0x02, 0xEE, 0, 0, 0, 0x99};
    uint32_t routedSteps = 0;
    const uint32_t steps = 180000;
    for (uint32_t step = 0; step < steps; ++step) {
        if (step % 10 == 0) {
            MeshAdvert fake;
            fake.nodeId = static_cast<uint8_t>(40 + (step / 10) % 50);
            fake.routeToRoot = true;
            fake.pathLength = 1;
            fake.path = {fake.nodeId};
            uint8_t frame[MeshAdvert::MAX_ENCODED_SIZE];
            bench.at(3).hear(stranger.data(), frame, fake.encode(frame), -40);
        }
        bench.run(RdnSim::STEP_MS);
        if (bench.at(3).advert().routeToRoot) ++routedSteps;
    }
    EXPECT_GE(routedSteps * 100 / steps, 95u) << "fake roots kept the node off its real parent";
    EXPECT_LE(bench.at(3).context.joinFailures, 12u)
    << "the node kept trying parents it cannot join";
}

inline void rdnStrangerCannotInheritAParentTheNodeHasJoined() {
    RdnSim::Bench bench;
    bench.add(2, /*wired=*/true);
    bench.add(3);
    bench.air.link(2, 3, -45);
    bench.at(3).failedJoinTakesMs = 3000;
    bench.powerOnAll();
    ASSERT_GE(bench.runUntil([&]() { return bench.at(3).advert().routeToRoot; }, 10000), 0);

    // Two things at once from radios without the passphrase: fake roots under
    // rotating ids to lure the node off its parent, and beats under the parent's
    // own id, faster than the parent's, to be chosen in its place.
    const std::array<uint8_t, 6> stranger = {0x02, 0xEE, 0, 0, 0, 0x99};
    const std::array<uint8_t, 6> second = {0x02, 0xEE, 0, 0, 0, 0x98};
    uint32_t routedSteps = 0;
    const uint32_t steps = 180000;
    uint8_t frame[MeshAdvert::MAX_ENCODED_SIZE];
    for (uint32_t step = 0; step < steps; ++step) {
        if (step % 10 == 0) {
            MeshAdvert fake;
            fake.nodeId = static_cast<uint8_t>(40 + (step / 10) % 50);
            fake.routeToRoot = true;
            fake.pathLength = 1;
            fake.path = {fake.nodeId};
            bench.at(3).hear(stranger.data(), frame, fake.encode(frame), -40);
        }
        if (step % 5 == 0) {
            MeshAdvert asParent;
            asParent.nodeId = 2;
            asParent.routeToRoot = true;
            asParent.pathLength = 1;
            asParent.path = {2};
            bench.at(3).hear(second.data(), frame, asParent.encode(frame), -81);
        }
        bench.run(RdnSim::STEP_MS);
        if (bench.at(3).advert().routeToRoot) ++routedSteps;
    }
    EXPECT_GE(routedSteps * 100 / steps, 90u)
    << "a stranger beating under the parent's id took the node off its route";

    // A replacement board still takes the id once the old radio has gone quiet.
    NeighborTable table;
    table.note(rdnMac(2), rdnRoutedAdvert(2, 0, {2}), -50, 1000);
    table.lockParent(2, rdnMac(2), 1000);
    table.unlockParent(2);
    EXPECT_FALSE(table.note(rdnMac(77), rdnRoutedAdvert(2, 0, {2}), -50, 1200))
    << "another radio spoke for a parent that is still beating";
    EXPECT_TRUE(table.note(rdnMac(77), rdnRoutedAdvert(2, 0, {2}), -50,
                           1000 + NeighborTable::PROVEN_HOLD_MS + 1));
    EXPECT_FALSE(table.find(2)->proven) << "the replacement inherited the old radio's mark";
}

inline void rdnLoopNeedsConsecutiveBeatsAndIsNotHeldAgainstTheParent() {
    RdnSim::Bench bench;
    bench.add(2, /*wired=*/true);
    bench.add(3);
    bench.air.link(2, 3, -55);
    bench.powerOnAll();
    ASSERT_GE(bench.runUntil([&]() { return bench.at(3).advert().routeToRoot; }, 10000), 0);

    // One beat from the real parent naming the child in its path, as can happen
    // while a tree re-forms, then normal beats again.
    MeshAdvert stale = bench.at(2).advert();
    stale.pathLength = 2;
    stale.path = {2, 3};
    uint8_t frame[MeshAdvert::MAX_ENCODED_SIZE];
    bench.at(3).hear(bench.at(2).getMacAddress(), frame, stale.encode(frame), -55);
    bench.run(2000);
    EXPECT_EQ(bench.at(3).context.parentLosses, 0u) << "one stale beat was treated as a loop";

    // Two in a row are a loop. The parent is left but not avoided.
    for (int repeat = 0; repeat < 2; ++repeat) {
        bench.at(3).hear(bench.at(2).getMacAddress(), frame, stale.encode(frame), -55);
        bench.run(10);
    }
    EXPECT_EQ(bench.at(3).context.lossesBy[static_cast<size_t>(LossCause::LOOP)], 1u);
    EXPECT_GE(bench.runUntil([&]() { return bench.at(3).getParentNodeId() == 2; }, 2000), 0)
    << "a parent left for a loop was avoided";
}

inline void rdnUnjoinablePinnedParentDoesNotStrandANode() {
    RdnSim::Bench bench;
    bench.add(2, /*wired=*/true);
    bench.add(3);
    bench.add(4);
    bench.air.link(2, 3, -50);
    bench.air.link(2, 4, -50);
    bench.air.link(3, 4, -50);
    // Node 3 beats and looks eligible, but every association to it fails.
    bench.at(4).context.pinnedParent = 3;
    bench.at(4).refuseJoinsTo = 3;
    bench.powerOnAll();
    const long took = bench.runUntil(
    [&]() { return bench.at(4).getParentNodeId() == 2 && bench.at(4).advert().routeToRoot; },
    20000);
    ASSERT_GE(took, 0) << "a pinned parent that refuses every join stranded the node";
    EXPECT_GE(bench.at(4).context.joinFailures, 1u) << "the pinned parent was never tried";

    // Having found another parent, it must keep it: not drop it for the pinned
    // one each time that parent's avoid time lapses.
    uint32_t routedSteps = 0;
    const uint32_t steps = 6000;
    for (uint32_t step = 0; step < steps; ++step) {
        bench.run(RdnSim::STEP_MS);
        if (bench.at(4).advert().routeToRoot) ++routedSteps;
    }
    EXPECT_GE(routedSteps * 100 / steps, 90u) << "the node kept leaving its route for the pin";
    EXPECT_GE(bench.at(4).context.joinFailures, 2u) << "the pinned parent was never tried again";
}

inline void rdnTreeSurvivesTheMillisecondClockWrapping() {
    RdnSim::Bench bench;
    // Twenty seconds before a 32-bit millisecond counter wraps.
    bench.air.nowMs = UINT32_MAX - 20000;
    bench.add(2, /*wired=*/true);
    bench.add(3);
    bench.add(4);
    bench.air.link(2, 3, -55);
    bench.air.link(2, 4, -55);
    bench.air.link(3, 4, -55);
    bench.powerOnAll();
    ASSERT_GE(bench.runUntil([&]() { return bench.at(4).advert().routeToRoot; }, 10000), 0);
    const uint32_t beatsBefore = bench.at(2).framesSent;

    bench.run(40000);  // across the wrap
    ASSERT_LT(bench.air.nowMs, 30000u) << "the test clock did not wrap";
    EXPECT_GE(bench.at(2).framesSent - beatsBefore, 120u) << "beats stopped at the wrap";
    EXPECT_TRUE(bench.at(4).advert().routeToRoot);
    EXPECT_EQ(bench.at(4).context.parentLosses, 0u);

    // A parent lost just before the wrap must be usable again after the avoid time.
    bench.at(2).powerOff();
    bench.run(8000);
    bench.at(2).powerOn();
    EXPECT_GE(bench.runUntil([&]() { return bench.at(4).advert().routeToRoot; }, 15000), 0)
    << "a parent avoided before the wrap was never chosen again";
}

inline void rdnBeatsAreSentAtTheBeatInterval() {
    RdnSim::Bench bench;
    RdnSim::Node& node = bench.add(2, /*wired=*/true);
    bench.powerOnAll();
    bench.run(3000);
    EXPECT_GE(node.framesSent, 9u);
    EXPECT_LE(node.framesSent, 11u);
}

// ---- The broker session ----

class RdnFakeMqtt : public MqttClientInterface {
public:
    /** Records the session asked for; refused when `refuseStart` is set. */
    bool start(const MqttSessionConfig& config) override {
        ++starts;
        running = true;
        last = config;
        return !refuseStart;
    }
    /** Closes the session and the connection. */
    void stop() override {
        running = false;
        connected = false;
    }
    /** True while a session runs and the test has connected it. */
    bool isConnected() override { return running && connected; }
    /** Connections the test has made with connect(). */
    uint32_t connectionCount() override { return connections; }
    /** Records the publish under a new ticket; 0 when unconnected or `refusePublishes` is set. */
    uint32_t publish(const std::string& topic, const std::string& payload, int qos,
                     bool retain) override {
        if (!isConnected() || refusePublishes) return 0;
        published.push_back({topic, payload, retain, qos, ++tickets});
        return tickets;
    }
    /** Takes the oldest ticket the test put in `delivered`. */
    bool takeDelivered(uint32_t& ticket) override {
        if (delivered.empty()) return false;
        ticket = delivered.front();
        delivered.erase(delivered.begin());
        return true;
    }
    /** Records the subscription. */
    bool subscribe(const std::string& topic, int) override {
        subscriptions.push_back(topic);
        return true;
    }
    /** Not used: the tests deliver no inbound messages. */
    void setMessageHandler(MessageHandler) override {}

    /** The broker accepts a connection. */
    void connect() {
        connected = true;
        ++connections;
    }

    struct Published {
        std::string topic;
        std::string payload;
        bool retain;
        int qos;
        uint32_t ticket;
    };
    int starts = 0;
    bool running = false;
    bool connected = false;
    bool refuseStart = false;
    bool refusePublishes = false;
    uint32_t connections = 0;
    uint32_t tickets = 0;
    MqttSessionConfig last;
    std::vector<Published> published;
    std::vector<uint32_t> delivered;
    std::vector<std::string> subscriptions;
};

struct RdnUplinkFixture {
    BackhaulContext backhaul;
    RdnFakeMqtt mqtt;
    UplinkContext context;
    UplinkApp* session = nullptr;
    uint32_t nowMs = 1000;
    /** What the node would report; a test empties it to stand for a report that did not encode. */
    std::string statusReport = "report";

    /** Node 7 with no route, its uplink app mounted. */
    RdnUplinkFixture() {
        backhaul.nodeId = 7;
        backhaul.advertiseNoRoute();
        context.mqtt = &mqtt;
        context.backhaul = &backhaul;
        context.nodeId = 7;
        context.brokerUri = "mqtt://10.0.0.1:1883";
        context.nowMs = [this]() { return nowMs; };
        context.buildStatusReport = [this]() { return statusReport; };
        session = new UplinkApp(&context);
        session->onStateMounted(nullptr);
    }

    /** Deletes the uplink app. */
    ~RdnUplinkFixture() { delete session; }

    /** Owns the uplink app. */
    RdnUplinkFixture(const RdnUplinkFixture&) = delete;
    /** Owns the uplink app. */
    RdnUplinkFixture& operator=(const RdnUplinkFixture&) = delete;

    /** The backhaul reports a route on a new path. */
    void gainRoute() {
        backhaul.advert.routeToRoot = true;
        ++backhaul.routeEpoch;
    }

    /** Advances the clock and runs one pass of the uplink app. */
    void tick(uint32_t milliseconds = 10) {
        nowMs += milliseconds;
        session->onStateLoop(nullptr);
    }
};

inline void rdnUplinkWaitsForARoute() {
    RdnUplinkFixture fixture;
    for (int pass = 0; pass < 50; ++pass)
        fixture.tick();
    EXPECT_EQ(fixture.mqtt.starts, 0);
    EXPECT_FALSE(fixture.session->isOnline());

    fixture.gainRoute();
    fixture.tick();
    EXPECT_EQ(fixture.mqtt.starts, 1);
    EXPECT_EQ(fixture.mqtt.last.clientId, "rdn-07");
    EXPECT_EQ(fixture.mqtt.last.willTopic, "mc/rdn/status/07");
    EXPECT_EQ(fixture.mqtt.last.willPayload, "offline");
    EXPECT_FALSE(fixture.session->isOnline());
}

inline void rdnUplinkAnnouncesAndSubscribesOnEveryConnect() {
    RdnUplinkFixture fixture;
    fixture.gainRoute();
    fixture.tick();
    fixture.mqtt.connect();
    fixture.tick();
    ASSERT_TRUE(fixture.session->isOnline());
    ASSERT_FALSE(fixture.mqtt.published.empty());
    EXPECT_EQ(fixture.mqtt.published[0].topic, "mc/rdn/status/07");
    EXPECT_EQ(fixture.mqtt.published[0].payload, "online");
    EXPECT_TRUE(fixture.mqtt.published[0].retain);
    const std::vector<std::string> expected = {"mc/rdn/cmd/07/#", "mc/rdn/cmd/all/#",
                                               "mc/rdn/desired/device/07/config",
                                               "mc/rdn/desired/registry/#"};
    EXPECT_EQ(fixture.mqtt.subscriptions, expected);

    fixture.tick();
    ASSERT_EQ(fixture.mqtt.published.size(), 2u);
    EXPECT_EQ(fixture.mqtt.published[1].topic, "mc/rdn/status/07/pb");

    // The broker drops us and the driver gets back in on its own.
    fixture.mqtt.connected = false;
    fixture.tick();
    EXPECT_FALSE(fixture.session->isOnline());
    fixture.mqtt.connect();
    fixture.tick();
    EXPECT_TRUE(fixture.session->isOnline());
    EXPECT_EQ(fixture.mqtt.subscriptions.size(), 8u) << "subscriptions do not survive a reconnect";
    EXPECT_EQ(fixture.mqtt.starts, 1) << "the driver reconnects; the session is not reopened";
}

inline void rdnUplinkReopensOnANewRoute() {
    RdnUplinkFixture fixture;
    fixture.gainRoute();
    fixture.tick();
    fixture.mqtt.connect();
    fixture.tick();
    ASSERT_TRUE(fixture.session->isOnline());

    // A new parent: the route never reads as lost, but it is a different path.
    ++fixture.backhaul.routeEpoch;
    fixture.tick();
    EXPECT_FALSE(fixture.mqtt.running) << "the session on the dead path was left open";
    fixture.tick();
    EXPECT_EQ(fixture.mqtt.starts, 2);

    fixture.backhaul.advert.routeToRoot = false;
    fixture.tick();
    EXPECT_FALSE(fixture.mqtt.running);
    for (int pass = 0; pass < 20; ++pass)
        fixture.tick();
    EXPECT_EQ(fixture.mqtt.starts, 2) << "no session without a route";
}

inline void rdnUplinkCountsTheStatusReportsTheSessionTakes() {
    RdnUplinkFixture fixture;
    fixture.gainRoute();
    fixture.tick();
    EXPECT_EQ(fixture.context.statusReportsSent, 0u) << "counted before the broker was reached";
    fixture.mqtt.connect();
    fixture.tick();
    ASSERT_TRUE(fixture.session->isOnline());

    // The first pass online publishes one report; the next is due 5 s later.
    fixture.tick();
    EXPECT_EQ(fixture.context.statusReportsSent, 1u);
    fixture.tick(4000);
    EXPECT_EQ(fixture.context.statusReportsSent, 1u);
    fixture.tick(1000);
    EXPECT_EQ(fixture.context.statusReportsSent, 2u);

    EXPECT_EQ(fixture.mqtt.published.back().topic, "mc/rdn/status/07/pb");
    EXPECT_EQ(fixture.mqtt.published.back().payload, "report");
    EXPECT_TRUE(fixture.mqtt.published.back().retain);

    // A report that did not encode is not published.
    const size_t publishedSoFar = fixture.mqtt.published.size();
    fixture.statusReport.clear();
    fixture.tick(5000);
    EXPECT_EQ(fixture.mqtt.published.size(), publishedSoFar) << "published an empty report";
    EXPECT_EQ(fixture.context.statusReportsSent, 2u);
    fixture.statusReport = "report";

    // A report the session refuses was not sent.
    fixture.mqtt.refusePublishes = true;
    fixture.tick(5000);
    EXPECT_EQ(fixture.context.statusReportsSent, 2u) << "counted a refused publish";
}

inline void rdnTopicsFollowTheMissionControlScheme() {
    using RdnTopics::NodeKind;
    EXPECT_EQ(RdnTopics::status(NodeKind::RDN, 7), "mc/rdn/status/07");
    EXPECT_EQ(RdnTopics::statusReport(NodeKind::RDN, 42), "mc/rdn/status/42/pb");
    EXPECT_EQ(RdnTopics::commandsForNode(NodeKind::RDN, 7), "mc/rdn/cmd/07/#");
    EXPECT_EQ(RdnTopics::commandsForAll(NodeKind::RDN), "mc/rdn/cmd/all/#");
    EXPECT_EQ(RdnTopics::record(NodeKind::RDN, 7, "match"), "mc/rdn/record/07/match");
    EXPECT_EQ(RdnTopics::registryPrefix(NodeKind::RDN) + "aabbccddeeff",
              "mc/rdn/desired/registry/aabbccddeeff");

    using RdnTopics::Kind;
    const auto inbound = [](const char* topic) {
        return RdnTopics::classify(topic, NodeKind::RDN, 7);
    };
    const auto kind = [&](const char* topic) { return inbound(topic).kind; };
    EXPECT_EQ(kind("mc/rdn/cmd/all/freeze"), Kind::COMMAND);
    EXPECT_EQ(inbound("mc/rdn/cmd/all/freeze").detail, "freeze");
    EXPECT_EQ(inbound("mc/rdn/cmd/07/reboot").detail, "reboot");
    EXPECT_EQ(kind("mc/rdn/cmd/08/reboot"), Kind::OTHER) << "another node's command";
    EXPECT_EQ(kind("mc/rdn/cmd/all/"), Kind::OTHER) << "no action named";
    EXPECT_EQ(RdnTopics::desiredConfig(NodeKind::RDN, 7), "mc/rdn/desired/device/07/config");
    EXPECT_EQ(kind("mc/rdn/desired/device/07/config"), Kind::CONFIG);
    EXPECT_EQ(kind("mc/rdn/desired/device/08/config"), Kind::OTHER) << "another node's config";
    EXPECT_EQ(kind("mc/rdn/desired/event"), Kind::OTHER) << "the event comes in the config now";
    EXPECT_EQ(kind("mc/rdn/desired/registry/aabbccddeeff"), Kind::REGISTRY);
    EXPECT_EQ(inbound("mc/rdn/desired/registry/aabbccddeeff").detail, "aabbccddeeff");
    EXPECT_EQ(kind("mc/rdn/status/07"), Kind::OTHER);
    EXPECT_EQ(kind("mc/ldn/cmd/all/reboot"), Kind::OTHER) << "for the LDNs";
}

inline void ldnTopicsAreAKindOfTheirOwn() {
    using RdnTopics::Kind;
    using RdnTopics::NodeKind;
    RdnUplinkFixture fixture;
    fixture.context.nodeKind = NodeKind::LDN;
    fixture.gainRoute();
    fixture.tick();
    EXPECT_EQ(fixture.mqtt.last.clientId, "ldn-07");
    EXPECT_EQ(fixture.mqtt.last.willTopic, "mc/ldn/status/07");
    fixture.mqtt.connect();
    fixture.tick();
    fixture.tick();
    ASSERT_EQ(fixture.mqtt.published.size(), 2u);
    EXPECT_EQ(fixture.mqtt.published[0].topic, "mc/ldn/status/07");
    EXPECT_EQ(fixture.mqtt.published[1].topic, "mc/ldn/status/07/pb");
    const std::vector<std::string> expected = {"mc/ldn/cmd/device/07/#", "mc/ldn/cmd/all/#",
                                               "mc/ldn/desired/device/07/config",
                                               "mc/ldn/desired/registry/#"};
    EXPECT_EQ(fixture.mqtt.subscriptions, expected);

    EXPECT_EQ(RdnTopics::record(NodeKind::LDN, 7, "match"), "mc/ldn/record/07/match");
    EXPECT_EQ(RdnTopics::registrationScan(7), "mc/ldn/registration/07/scan");
    EXPECT_EQ(RdnTopics::registrationResult(7), "mc/ldn/registration/07/result");

    const auto inbound = [](const char* topic) {
        return RdnTopics::classify(topic, NodeKind::LDN, 7);
    };
    EXPECT_EQ(inbound("mc/ldn/cmd/device/07/registration").kind, Kind::COMMAND);
    EXPECT_EQ(inbound("mc/ldn/cmd/device/07/registration").detail, RdnTopics::REGISTRATION_ACTION);
    EXPECT_EQ(inbound("mc/ldn/cmd/all/reboot").detail, "reboot");
    EXPECT_EQ(inbound("mc/ldn/desired/device/07/config").kind, Kind::CONFIG);
    EXPECT_EQ(inbound("mc/ldn/desired/registry/aabbccddeeff").kind, Kind::REGISTRY);
    EXPECT_EQ(inbound("mc/ldn/cmd/device/08/registration").kind, Kind::OTHER);
    EXPECT_EQ(inbound("mc/ldn/cmd/07/registration").kind, Kind::OTHER) << "the RDN's older form";
    EXPECT_EQ(inbound("mc/rdn/cmd/all/reboot").kind, Kind::OTHER) << "for the RDNs";
}
