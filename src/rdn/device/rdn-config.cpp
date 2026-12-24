#include "device/rdn-config.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

#include <pb_decode.h>

#include "device/drivers/logger.hpp"
#include "rdn-constants.hpp"
#include "utils/hex.hpp"

#define TAG "RDN_CONFIG"

bool decodeRdnConfig(const std::string& payload, alleycat_rdn_RdnConfig& message) {
    message = alleycat_rdn_RdnConfig_init_zero;
    pb_istream_t stream =
    pb_istream_from_buffer(reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
    if (!pb_decode(&stream, alleycat_rdn_RdnConfig_fields, &message)) {
        LOG_W(TAG, "config did not decode: %s", PB_GET_ERROR(&stream));
        return false;
    }
    return true;
}

RdnNodeConfig resolveRdnConfig(const alleycat_rdn_RdnConfig& message) {
    RdnNodeConfig config;
    config.version = message.version;
    if (message.event_id.size == config.eventId.size()) {
        std::memcpy(config.eventId.data(), message.event_id.bytes, config.eventId.size());
        config.hasEvent = std::any_of(config.eventId.begin(), config.eventId.end(),
                                      [](uint8_t byte) { return byte != 0; });
    }
    config.timeServer = message.time_server;
    config.frozen = message.frozen;
    if (message.pinned_parent >= MeshInterface::MIN_NODE_ID &&
        message.pinned_parent <= MeshInterface::MAX_NODE_ID) {
        config.pinnedParent = static_cast<uint8_t>(message.pinned_parent);
    }
    return config;
}

void RdnConfigKeeper::restore() {
    config = RdnNodeConfig{};
    applied.clear();
    std::string text;
    if (targets.storage != nullptr &&
        targets.storage->readString(RDN_PREF_NAMESPACE, RDN_CONFIG_KEY, text) ==
        StorageReadResult::FOUND) {
        std::vector<uint8_t> bytes(text.size() / 2);
        alleycat_rdn_RdnConfig message;
        const std::string payload =
        Hex::decode(text, bytes.data(), bytes.size()) ? std::string(bytes.begin(), bytes.end())
                                                      : std::string();
        if (!payload.empty() && decodeRdnConfig(payload, message)) {
            config = resolveRdnConfig(message);
            applied = payload;
            LOG_I(TAG, "running the stored config, version %lu",
                  static_cast<unsigned long>(config.version));
        } else {
            LOG_W(TAG, "the stored config does not read; running with none");
        }
    }
    apply();
}

bool RdnConfigKeeper::receive(const std::string& payload) {
    ++stats.received;
    if (payload == applied) return true;
    alleycat_rdn_RdnConfig message;
    if (!decodeRdnConfig(payload, message)) {
        ++stats.refused;
        return false;
    }
    ++stats.changed;
    config = resolveRdnConfig(message);
    applied = payload;
    apply();
    LOG_I(TAG, "config version %lu applied: %s, pin %u, %s",
          static_cast<unsigned long>(config.version), config.frozen ? "frozen" : "free",
          config.pinnedParent, config.hasEvent ? "event set" : "no event");
    if (targets.storage != nullptr) {
        if (payload.empty()) {
            targets.storage->remove(RDN_PREF_NAMESPACE, RDN_CONFIG_KEY);
        } else {
            targets.storage->write(
            RDN_PREF_NAMESPACE, RDN_CONFIG_KEY,
            Hex::encode(reinterpret_cast<const uint8_t*>(payload.data()), payload.size()));
        }
    }
    return true;
}

void RdnConfigKeeper::apply() {
    if (targets.backhaul != nullptr) {
        targets.backhaul->freeze(config.frozen);
        targets.backhaul->pin(config.pinnedParent);
    }
    if (targets.registry != nullptr) {
        targets.registry->setEvent(config.hasEvent ? config.eventId.data() : nullptr);
    }
    if (targets.timeSync != nullptr) {
        // The driver does nothing when the server has not changed.
        targets.timeSync->setServer(config.timeServer.empty() ? targets.defaultTimeServer
                                                              : config.timeServer);
    }
}
