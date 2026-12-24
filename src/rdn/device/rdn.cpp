#include "device/rdn.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>

#include <ArduinoJson.h>

#include "apps/backhaul/backhaul-states.hpp"
#include "apps/uplink/rdn-topics.hpp"
#include "device/drivers/logger.hpp"
#include "utils/hex.hpp"
#include "utils/simple-timer.hpp"

#define TAG "RDN"

namespace {

// Every RDN time value is 32 bits wide on purpose, on the device and in the
// native tests alike, so elapsed-time arithmetic wraps the same way in both.
uint32_t clockMs() {
    PlatformClock* clock = SimpleTimer::getPlatformClock();
    return clock != nullptr ? static_cast<uint32_t>(clock->milliseconds()) : 0;
}
}  // namespace

RDN* RDN::createRDN(DriverConfig& driverConfig, const RdnSettings& settings) {
    return new RDN(driverConfig, settings);
}

RDN::RDN(DriverConfig& driverConfig, const RdnSettings& settings)
    : Device(driverConfig)
    , settings(settings)
    , uplinkApp(new UplinkApp(&uplink)) {
    backhaul.mesh = getMesh();
    backhaul.uplink = getUplink();
    backhaul.peerComms = getPeerComms();
    backhaul.nowMs = clockMs;

    uplink.mqtt = getMqttClient();
    uplink.backhaul = &backhaul;
    uplink.brokerUri = settings.brokerUri;
    uplink.nowMs = clockMs;
    uplink.buildTelemetry = [this]() { return buildTelemetry(); };
}

RDN::~RDN() {
    // The forwarder first: it holds packet handlers that point into it.
    delete recordForwarder;
    delete uplinkApp;
}

void RDN::setNodeId(uint8_t id) {
    if (begun) {
        LOG_W(TAG, "the node id cannot change once the node has started");
        return;
    }
    nodeId = id;
    backhaul.nodeId = id;
    uplink.nodeId = id;
    backhaul.advertiseNoRoute();
}

int RDN::begin() {
    if (backhaul.mesh == nullptr || backhaul.peerComms == nullptr || uplink.mqtt == nullptr) {
        LOG_E(TAG, "mesh, peer comms and MQTT drivers are all required");
        return 0;
    }
    if (!backhaul.mesh->start(nodeId)) {
        LOG_E(TAG, "backhaul radio did not start for node %u", nodeId);
        return 0;
    }
    // After the mesh driver: ESP-NOW rides the interface that driver brought up.
    backhaul.peerComms->setPeerCommsState(PeerCommsState::ENABLED);
    if (backhaul.peerComms->getPeerCommsState() != PeerCommsState::ENABLED) {
        LOG_E(TAG, "ESP-NOW did not enable");
        return 0;
    }
    uplink.mqtt->setMessageHandler(
    [this](const std::string& topic, const std::string& payload, bool retained) {
        onBrokerMessage(topic, payload, retained);
    });
    uplinkApp->onStateMounted(this);
    RecordForwarder::Config forwarding;
    forwarding.peerComms = backhaul.peerComms;
    forwarding.mqtt = uplink.mqtt;
    forwarding.registry = &registry;
    forwarding.nodeId = nodeId;
    forwarding.isOnline = [this]() { return uplinkApp->isOnline(); };
    recordForwarder = new RecordForwarder(forwarding);
    recordForwarder->begin();
    lastPassAtMs = clockMs();
    begun = true;
    return 1;
}

void RDN::loop() {
    Device::loop();
    if (!begun) return;
    const uint32_t now = clockMs();
    if (now - lastPassAtMs > longestPassMs) longestPassMs = now - lastPassAtMs;
    lastPassAtMs = now;
    uplinkApp->onStateLoop(this);
}

void RDN::setDeviceId(const std::string&) {
    LOG_W(TAG, "the device id is the node id; use setNodeId before begin()");
}

std::string RDN::getDeviceId() { return RdnTopics::idSegment(nodeId); }

DeviceType RDN::getDeviceType() { return DeviceType::RDN; }

std::string RDN::buildTelemetry() {
    JsonDocument document;
    document["node"] = nodeId;
    document["role"] = backhaulStateName(backhaul.stateId);
    document["route"] = backhaul.hasRoute();
    document["depth"] = backhaul.advert.depth;
    document["parent"] = backhaul.parentId;
    // The parent's signal as its beats arrive, not the Wi-Fi stack's own figure:
    // asking the stack can block this loop.
    const MeshNeighbor* parent = backhaul.neighbors.find(backhaul.parentId);
    document["parent_rssi"] = parent != nullptr ? parent->rssi : 0;
    document["children"] = backhaul.mesh->getChildCount();
    document["frozen"] = backhaul.frozen;
    document["pinned"] = backhaul.pinnedParent;
    document["wired"] = backhaul.isWired();
    document["route_epoch"] = backhaul.routeEpoch;
    document["parent_losses"] = backhaul.parentLosses;
    document["join_failures"] = backhaul.joinFailures;
    JsonObject losses = document["loss_cause"].to<JsonObject>();
    for (size_t cause = 1; cause < LOSS_CAUSE_COUNT; ++cause) {
        losses[LOSS_CAUSE_NAMES[cause]] = backhaul.lossesBy[cause];
    }
    // Read-and-reset, so each report covers the interval since the last one.
    document["parent_gap_ms"] = backhaul.takeParentGapMs();
    document["loop_stall_ms"] = longestPassMs;
    longestPassMs = 0;
    document["beats_sent"] = backhaul.beatsSent;
    document["beats_refused"] = backhaul.beatsRefused;
    document["sessions"] = uplink.sessionsOpened;
    document["uptime_s"] = clockMs() / 1000;
    if (settings.freeHeap) document["heap"] = settings.freeHeap();
    document["commit"] = settings.commitHash;
    document["mac"] = Hex::encode(backhaul.peerComms->getMacAddress(), 6);
    document["registry"] = registry.size();
    if (recordForwarder != nullptr) {
        const ForwarderStats& stats = recordForwarder->getStats();
        JsonObject records = document["records"].to<JsonObject>();
        records["forwarded"] = stats.forwarded;
        records["dropped_unknown_sender"] = stats.droppedUnknownSender;
        records["dropped_offline"] = stats.droppedOffline;
    }
    JsonArray path = document["path"].to<JsonArray>();
    for (uint8_t index = 0; index < backhaul.advert.pathLength; ++index) {
        path.add(backhaul.advert.path[index]);
    }
    std::string text;
    serializeJson(document, text);
    return text;
}

void RDN::onBrokerMessage(const std::string& topic, const std::string& payload, bool retained) {
    const RdnTopics::Inbound inbound = RdnTopics::classify(topic, nodeId);
    switch (inbound.kind) {
        case RdnTopics::Kind::COMMAND:
            // A command is an instruction for now. One the broker stored earlier
            // would be replayed to every node on every connect: a retained
            // `reboot` would restart the whole tree for ever.
            if (retained) {
                LOG_W(TAG, "ignored a retained command on %s", topic.c_str());
            } else {
                onCommand(inbound.detail, payload);
            }
            break;
        case RdnTopics::Kind::EVENT: registry.setEvent(payload); break;
        case RdnTopics::Kind::REGISTRY:
            if (!registry.apply(inbound.detail, payload)) {
                LOG_W(TAG, "ignored a malformed or surplus registry entry on %s", topic.c_str());
            }
            break;
        case RdnTopics::Kind::OTHER: break;
    }
}

void RDN::onCommand(std::string_view action, const std::string& payload) {
    if (action == "freeze") {
        backhaul.freeze(payload == "1" || payload == "true" || payload == "on");
        LOG_I(TAG, "topology %s", backhaul.frozen ? "frozen" : "released");
    } else if (action == "pin") {
        // The payload is a parent's node id; 0 or anything unreadable clears the pin.
        const int parent = std::atoi(payload.c_str());
        backhaul.pin(parent >= MeshInterface::MIN_NODE_ID && parent <= MeshInterface::MAX_NODE_ID
                     ? static_cast<uint8_t>(parent)
                     : 0);
        LOG_I(TAG, "parent pin: %u", backhaul.pinnedParent);
    } else if (action == "reboot") {
        LOG_W(TAG, "reboot commanded");
        if (settings.restart) settings.restart();
    }
}
