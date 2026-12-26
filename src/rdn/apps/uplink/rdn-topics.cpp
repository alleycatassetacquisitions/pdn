#include "apps/uplink/rdn-topics.hpp"

#include <cstdio>

namespace RdnTopics {

std::string idSegment(uint8_t nodeId) {
    char text[4];
    std::snprintf(text, sizeof(text), "%02u", static_cast<unsigned>(nodeId % 100));
    return text;
}

std::string status(uint8_t nodeId) { return std::string(ROOT) + "/status/" + idSegment(nodeId); }

std::string statusReport(uint8_t nodeId) { return status(nodeId) + "/pb"; }

std::string commandsForNode(uint8_t nodeId) {
    return std::string(ROOT) + "/cmd/" + idSegment(nodeId) + "/#";
}

std::string commandsForAll() { return std::string(ROOT) + "/cmd/all/#"; }

std::string desiredConfig(uint8_t nodeId) {
    return std::string(ROOT) + "/desired/device/" + idSegment(nodeId) + "/config";
}

std::string registryPrefix() { return std::string(ROOT) + "/desired/registry/"; }

std::string registryAll() { return registryPrefix() + "#"; }

std::string record(uint8_t nodeId, std::string_view kind) {
    return std::string(ROOT) + "/record/" + idSegment(nodeId) + "/" + std::string(kind);
}

std::string registrationScan(uint8_t nodeId) {
    return std::string(ROOT) + "/registration/" + idSegment(nodeId) + "/scan";
}

std::string registrationResult(uint8_t nodeId) {
    return std::string(ROOT) + "/registration/" + idSegment(nodeId) + "/result";
}

Inbound classify(std::string_view topic, uint8_t nodeId) {
    const auto after = [&](const std::string& prefix) -> std::string_view {
        if (topic.size() > prefix.size() && topic.substr(0, prefix.size()) == prefix) {
            return topic.substr(prefix.size());
        }
        return {};
    };
    for (const std::string& prefix :
         {std::string(ROOT) + "/cmd/all/", std::string(ROOT) + "/cmd/" + idSegment(nodeId) + "/"}) {
        const std::string_view action = after(prefix);
        if (!action.empty()) return {Kind::COMMAND, action};
    }
    if (topic == desiredConfig(nodeId)) return {Kind::CONFIG, {}};
    const std::string_view mac = after(registryPrefix());
    if (!mac.empty()) return {Kind::REGISTRY, mac};
    return {};
}

}  // namespace RdnTopics
