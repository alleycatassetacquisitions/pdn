#include "device/rdn.hpp"

#include <cstdio>
#include <string>
#include <utility>

#include "apps/uplink/rdn-topics.hpp"
#include "device/drivers/logger.hpp"
#include "device/rdn-status-report.hpp"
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
    , uplinkApp(new UplinkApp(&uplink))
    , statusScreen(getDisplay()) {
    backhaul.mesh = getMesh();
    backhaul.uplink = getUplink();
    backhaul.peerComms = getPeerComms();
    backhaul.nowMs = clockMs;

    // A node with an NFC reader is an LDN, which Mission Control treats as its own device.
    if (getNfc() != nullptr) uplink.nodeKind = RdnTopics::NodeKind::LDN;
    uplink.mqtt = getMqttClient();
    uplink.backhaul = &backhaul;
    uplink.brokerUri = settings.brokerUri;
    uplink.nowMs = clockMs;
    uplink.buildStatusReport = [this]() { return buildStatusReport(); };
}

RDN::~RDN() {
    // The forwarder first: it holds packet handlers that point into it.
    delete recordForwarder;
    delete registrationStation;
    delete pdnLink;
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
    // Before anything runs, so the tree starts out frozen and pinned the way
    // the node last was.
    RdnConfigKeeper::Targets configTargets;
    configTargets.backhaul = &backhaul;
    configTargets.registry = &registry;
    configTargets.storage = getStorage();
    configTargets.timeSync = getTimeSync();
    configTargets.defaultTimeServer = settings.defaultTimeServer;
    configKeeper.attach(configTargets);
    configKeeper.restore();
    uplink.mqtt->setMessageHandler(
    [this](const std::string& topic, const std::string& payload, bool retained) {
        onBrokerMessage(topic, payload, retained);
    });
    uplinkApp->onStateMounted(this);
    RecordForwarder::Config forwarding;
    forwarding.peerComms = backhaul.peerComms;
    forwarding.mqtt = uplink.mqtt;
    forwarding.registry = &registry;
    forwarding.nodeKind = uplink.nodeKind;
    forwarding.nodeId = nodeId;
    forwarding.isOnline = [this]() { return uplinkApp->isOnline(); };
    recordForwarder = new RecordForwarder(forwarding);
    recordForwarder->begin();
    if (getNfc() != nullptr) {
        RegistrationStation::Config registration;
        registration.nfc = getNfc();
        HWSerialWrapper* jack = getPeripheral<HWSerialWrapper>(SERIAL_OUT_DRIVER_NAME);
        if (jack != nullptr) pdnLink = new PdnLink(jack, backhaul.peerComms);
        registration.pdn = pdnLink;
        registration.mqtt = uplink.mqtt;
        registration.node = &configKeeper;
        registration.nodeId = nodeId;
        registration.bootCount = settings.bootCount;
        registrationStation = new RegistrationStation(registration);
    }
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
    if (registrationStation != nullptr) registrationStation->loop(now);

    // A new route is a new path to the time server: ask over it now, not at
    // the client's next interval.
    TimeSyncInterface* timeSync = getTimeSync();
    if (timeSync != nullptr && backhaul.hasRoute() && backhaul.routeEpoch != timeAskedOnEpoch) {
        timeAskedOnEpoch = backhaul.routeEpoch;
        timeSync->syncNow();
    }
    if (timeSync != nullptr && !timeSyncLogged && timeSync->isSynced()) {
        timeSyncLogged = true;
        LOG_I(TAG, "clock set from the time server: %llu ms UTC",
              static_cast<unsigned long long>(timeSync->utcMs()));
    }

    StatusScreenValues values;
    values.nodeId = nodeId;
    values.statusReportsSent = uplink.statusReportsSent;
    values.recordsForwarded = recordForwarder->getStats().forwarded;
    values.children = backhaul.mesh->getChildCount();
    const RdnNodeConfig& config = configKeeper.current();
    values.configVersion = config.version;
    values.configReceived = configKeeper.getStats().received;
    values.configChanged = configKeeper.getStats().changed;
    values.configRefused = configKeeper.getStats().refused;
    values.frozen = config.frozen;
    values.pinnedParent = config.pinnedParent;
    values.timeSynced = timeSync != nullptr && timeSync->isSynced();
    values.utcS = values.timeSynced ? static_cast<uint32_t>(timeSync->utcMs() / 1000) : 0;
    statusScreen.update(values, now);
}

void RDN::setDeviceId(const std::string&) {
    LOG_W(TAG, "the device id is the node id; use setNodeId before begin()");
}

std::string RDN::getDeviceId() { return RdnTopics::idSegment(nodeId); }

DeviceType RDN::getDeviceType() { return DeviceType::RDN; }

std::string RDN::buildStatusReport() {
    RdnStatusSource source;
    source.nodeId = nodeId;
    source.backhaul = &backhaul;
    source.uplink = &uplink;
    source.records = recordForwarder != nullptr ? &recordForwarder->getStats() : nullptr;
    source.registrySize = static_cast<uint32_t>(registry.size());
    source.firmware = settings.commitHash;
    source.uptimeS = clockMs() / 1000;
    source.bootCount = settings.bootCount;
    source.freeHeap = settings.freeHeap ? settings.freeHeap() : 0;
    // Read-and-reset, so each report covers the interval since the last one.
    source.parentGapMs = backhaul.takeParentGapMs();
    source.loopStallMs = longestPassMs;
    longestPassMs = 0;
    source.configVersion = configKeeper.current().version;
    if (TimeSyncInterface* timeSync = getTimeSync()) {
        source.timeSynced = timeSync->isSynced();
        source.timeSyncAgeS = timeSync->millisSinceSync() / 1000;
        source.utcMs = timeSync->utcMs();
    }
    return encodeRdnStatus(fillRdnStatus(source));
}

void RDN::onBrokerMessage(const std::string& topic, const std::string& payload, bool retained) {
    const RdnTopics::Inbound inbound = RdnTopics::classify(topic, uplink.nodeKind, nodeId);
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
        case RdnTopics::Kind::CONFIG:
            if (!configKeeper.receive(payload)) {
                LOG_W(TAG, "ignored a malformed config on %s", topic.c_str());
            }
            break;
        case RdnTopics::Kind::REGISTRY:
            if (!registry.apply(inbound.detail, payload)) {
                LOG_W(TAG, "ignored a malformed or surplus registry entry on %s", topic.c_str());
            }
            break;
        case RdnTopics::Kind::OTHER: break;
    }
}

void RDN::onCommand(std::string_view action, const std::string& payload) {
    // The freeze and the pin are settings, so they arrive in the node's config.
    if (action == "reboot") {
        LOG_W(TAG, "reboot commanded");
        if (settings.restart) settings.restart();
    } else if (action == RdnTopics::REGISTRATION_ACTION && registrationStation != nullptr) {
        if (!registrationStation->receive(payload)) {
            LOG_W(TAG, "ignored a malformed registration command");
        }
    }
}
