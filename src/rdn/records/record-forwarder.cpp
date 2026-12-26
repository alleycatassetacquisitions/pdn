#include "records/record-forwarder.hpp"

#include <string>

#include <ArduinoJson.h>

#include "apps/uplink/rdn-topics.hpp"
#include "utils/hex.hpp"

namespace {
constexpr size_t MAC_SIZE = 6;
}  // namespace

RecordForwarder::RecordForwarder(const Config& config)
    : config(config) {}

RecordForwarder::~RecordForwarder() {
    if (!listening) return;
    config.peerComms->clearPacketHandler(PktType::kMatchRecord);
    config.peerComms->clearPacketHandler(PktType::kCrashRecord);
}

void RecordForwarder::begin() {
    config.peerComms->setPacketHandler(
    PktType::kMatchRecord,
    [](const uint8_t* source, const uint8_t* data, size_t length, void* self) {
        static_cast<RecordForwarder*>(self)->onFrame(PktType::kMatchRecord, source, data, length);
    },
    this);
    config.peerComms->setPacketHandler(
    PktType::kCrashRecord,
    [](const uint8_t* source, const uint8_t* data, size_t length, void* self) {
        static_cast<RecordForwarder*>(self)->onFrame(PktType::kCrashRecord, source, data, length);
    },
    this);
    listening = true;
}

// A dropped frame is counted and costs nothing else, no log line and no publish:
// anyone in radio range can send one.
void RecordForwarder::onFrame(PktType type, const uint8_t* source, const uint8_t* data,
                              size_t length) {
    if (config.registry->find(source) == nullptr) {
        ++stats.droppedUnknownSender;
        return;
    }
    if (!config.isOnline || !config.isOnline()) {
        ++stats.droppedOffline;
        return;
    }
    JsonDocument document;
    document["node"] = config.nodeId;
    document["mac"] = Hex::encode(source, MAC_SIZE);
    document["type"] = static_cast<unsigned>(type);
    document["frame"] = Hex::encode(data, length);
    std::string text;
    serializeJson(document, text);
    const char* kind = type == PktType::kMatchRecord ? "match" : "crash";
    // QoS 1 lets the session's own retry cover a short broker drop. Nothing here
    // waits for the acknowledgement or publishes the frame a second time.
    if (config.mqtt->publish(RdnTopics::record(config.nodeKind, config.nodeId, kind), text, 1,
                             false) == 0) {
        ++stats.droppedOffline;
        return;
    }
    ++stats.forwarded;
}
