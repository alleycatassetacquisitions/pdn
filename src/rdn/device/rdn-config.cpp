#include "device/rdn-config.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

#include <pb_decode.h>
#include <pb_encode.h>

#include "device/drivers/logger.hpp"
#include "rdn-constants.hpp"
#include "utils/hex.hpp"

#define TAG "RDN_CONFIG"

namespace {

// Takes `value` into [low, high] and notes when that changed it.
uint32_t clampTo(uint32_t value, uint32_t low, uint32_t high, bool& clamped) {
    const uint32_t result = std::min(std::max(value, low), high);
    if (result != value) clamped = true;
    return result;
}

}  // namespace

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

RdnNodeConfig resolveRdnConfig(const alleycat_rdn_RdnConfig& message, const RdnNodeConfig& base) {
    using namespace RdnConfigLimits;
    RdnNodeConfig config = base;
    // Whether this message was clamped, not any before it.
    config.clamped = false;
    bool& clamped = config.clamped;
    config.version = message.version;

    if (message.has_event_id) {
        std::memcpy(config.eventId.data(), message.event_id, config.eventId.size());
        config.hasEvent = std::any_of(config.eventId.begin(), config.eventId.end(),
                                      [](uint8_t byte) { return byte != 0; });
    }
    if (message.has_game_rules_version) config.gameRulesVersion = message.game_rules_version;
    if (message.has_time_server) config.timeServer = message.time_server;

    if (message.has_hello_interval_ms) {
        config.helloIntervalMs = clampTo(message.hello_interval_ms, MIN_HELLO_INTERVAL_MS,
                                         MAX_HELLO_INTERVAL_MS, clamped);
    }
    if (message.has_status_interval_s) {
        config.statusIntervalS = clampTo(message.status_interval_s, MIN_STATUS_INTERVAL_S,
                                         MAX_STATUS_INTERVAL_S, clamped);
    }

    if (message.has_frozen) config.frozen = message.frozen;
    if (message.has_max_children) {
        config.maxChildren =
        static_cast<uint8_t>(clampTo(message.max_children, 0, MAX_CHILDREN, clamped));
    }
    if (message.has_pinned_parent) {
        // A parent that cannot exist is no pin at all, not the nearest node.
        const bool valid = message.pinned_parent >= MeshInterface::MIN_NODE_ID &&
                           message.pinned_parent <= MeshInterface::MAX_NODE_ID;
        config.pinnedParent = valid ? static_cast<uint8_t>(message.pinned_parent) : 0;
        if (!valid && message.pinned_parent != 0) clamped = true;
    }
    if (message.has_max_depth) {
        config.maxDepth =
        static_cast<uint8_t>(clampTo(message.max_depth, MIN_DEPTH, MAX_DEPTH, clamped));
    }

    if (message.has_record_rate_limit) config.recordRateLimit = message.record_rate_limit;
    if (message.has_log_level &&
        message.log_level != alleycat_rdn_RdnConfig_LogLevel_LOG_LEVEL_UNSPECIFIED) {
        if (message.log_level >= _alleycat_rdn_RdnConfig_LogLevel_MIN &&
            message.log_level <= _alleycat_rdn_RdnConfig_LogLevel_MAX) {
            config.logLevel = message.log_level;
        } else {
            clamped = true;
        }
    }
    return config;
}

std::string encodeRdnNodeConfig(const RdnNodeConfig& config) {
    alleycat_rdn_RdnConfig message = alleycat_rdn_RdnConfig_init_zero;
    message.version = config.version;
    message.has_event_id = config.hasEvent;
    if (config.hasEvent) std::memcpy(message.event_id, config.eventId.data(), config.eventId.size());
    message.has_game_rules_version = true;
    message.game_rules_version = config.gameRulesVersion;
    message.has_time_server = !config.timeServer.empty();
    config.timeServer.copy(message.time_server, sizeof(message.time_server) - 1);
    message.has_hello_interval_ms = true;
    message.hello_interval_ms = config.helloIntervalMs;
    message.has_status_interval_s = true;
    message.status_interval_s = config.statusIntervalS;
    message.has_frozen = true;
    message.frozen = config.frozen;
    message.has_max_children = true;
    message.max_children = config.maxChildren;
    message.has_pinned_parent = true;
    message.pinned_parent = config.pinnedParent;
    message.has_max_depth = true;
    message.max_depth = config.maxDepth;
    message.has_record_rate_limit = true;
    message.record_rate_limit = config.recordRateLimit;
    message.has_log_level = true;
    message.log_level = config.logLevel;

    std::array<uint8_t, alleycat_rdn_RdnConfig_size> buffer{};
    pb_ostream_t stream = pb_ostream_from_buffer(buffer.data(), buffer.size());
    if (!pb_encode(&stream, alleycat_rdn_RdnConfig_fields, &message)) {
        LOG_E(TAG, "config did not encode: %s", PB_GET_ERROR(&stream));
        return {};
    }
    return std::string(reinterpret_cast<const char*>(buffer.data()), stream.bytes_written);
}

void RdnConfigKeeper::restore() {
    config = RdnNodeConfig{};
    stored.clear();
    std::string text;
    if (targets.storage != nullptr &&
        targets.storage->readString(RDN_PREF_NAMESPACE, RDN_CONFIG_KEY, text) ==
        StorageReadResult::FOUND) {
        std::vector<uint8_t> bytes(text.size() / 2);
        alleycat_rdn_RdnConfig message;
        if (bytes.size() <= alleycat_rdn_RdnConfig_size &&
            Hex::decode(text, bytes.data(), bytes.size()) &&
            decodeRdnConfig(std::string(bytes.begin(), bytes.end()), message)) {
            config = resolveRdnConfig(message);
            stored = encodeRdnNodeConfig(config);
            LOG_I(TAG, "running the stored config, version %lu",
                  static_cast<unsigned long>(config.version));
        } else {
            LOG_W(TAG, "the stored config does not read; running on defaults");
        }
    }
    apply();
}

bool RdnConfigKeeper::receive(const std::string& payload) {
    ++stats.received;
    alleycat_rdn_RdnConfig message;
    if (!decodeRdnConfig(payload, message)) {
        ++stats.refused;
        return false;
    }
    // An empty payload starts again from the defaults; anything else builds on
    // what the node runs.
    config = resolveRdnConfig(message, payload.empty() ? RdnNodeConfig{} : config);
    apply();
    if (store()) ++stats.changed;
    return true;
}

bool RdnConfigKeeper::store() {
    const RdnNodeConfig defaults;
    const std::string encoded = encodeRdnNodeConfig(config);
    // All defaults is stored as nothing at all.
    const std::string wanted = encoded == encodeRdnNodeConfig(defaults) ? std::string() : encoded;
    if (wanted == stored) return false;
    LOG_I(TAG, "config version %lu applied%s", static_cast<unsigned long>(config.version),
          config.clamped ? ", with a value clamped" : "");
    stored = wanted;
    if (targets.storage == nullptr) return true;
    if (wanted.empty()) {
        targets.storage->remove(RDN_PREF_NAMESPACE, RDN_CONFIG_KEY);
    } else {
        targets.storage->write(
        RDN_PREF_NAMESPACE, RDN_CONFIG_KEY,
        Hex::encode(reinterpret_cast<const uint8_t*>(wanted.data()), wanted.size()));
    }
    return true;
}

void RdnConfigKeeper::apply() {
    if (targets.backhaul != nullptr) {
        targets.backhaul->freeze(config.frozen);
        targets.backhaul->pin(config.pinnedParent);
        targets.backhaul->selector.setLimits(config.maxChildren, config.maxDepth);
    }
    if (targets.uplink != nullptr) targets.uplink->reportIntervalMs = config.statusIntervalS * 1000;
    if (targets.registry != nullptr) {
        targets.registry->setEvent(config.hasEvent ? config.eventId.data() : nullptr);
    }
}
