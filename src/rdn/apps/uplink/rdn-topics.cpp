#include "apps/uplink/rdn-topics.hpp"

#include <cstdio>

namespace RdnTopics {

namespace {

std::string root(NodeKind nodeKind) { return std::string("mc/") + kindSegment(nodeKind); }

/** What comes before the action in a command for this node. */
std::string commandPrefix(NodeKind nodeKind, uint8_t nodeId) {
    const char* scope = nodeKind == NodeKind::LDN ? "/cmd/device/" : "/cmd/";
    return root(nodeKind) + scope + idSegment(nodeId) + "/";
}

}  // namespace

const char* kindSegment(NodeKind nodeKind) { return nodeKind == NodeKind::LDN ? "ldn" : "rdn"; }

std::string idSegment(uint8_t nodeId) {
    char text[4];
    std::snprintf(text, sizeof(text), "%02u", static_cast<unsigned>(nodeId % 100));
    return text;
}

std::string status(NodeKind nodeKind, uint8_t nodeId) {
    return root(nodeKind) + "/status/" + idSegment(nodeId);
}

std::string statusReport(NodeKind nodeKind, uint8_t nodeId) {
    return status(nodeKind, nodeId) + "/pb";
}

std::string commandsForNode(NodeKind nodeKind, uint8_t nodeId) {
    return commandPrefix(nodeKind, nodeId) + "#";
}

std::string commandsForAll(NodeKind nodeKind) { return root(nodeKind) + "/cmd/all/#"; }

std::string desiredConfig(NodeKind nodeKind, uint8_t nodeId) {
    return root(nodeKind) + "/desired/device/" + idSegment(nodeId) + "/config";
}

std::string registryPrefix(NodeKind nodeKind) { return root(nodeKind) + "/desired/registry/"; }

std::string registryAll(NodeKind nodeKind) { return registryPrefix(nodeKind) + "#"; }

std::string record(NodeKind nodeKind, uint8_t nodeId, std::string_view kind) {
    return root(nodeKind) + "/record/" + idSegment(nodeId) + "/" + std::string(kind);
}

std::string registrationScan(uint8_t nodeId) {
    return root(NodeKind::LDN) + "/registration/" + idSegment(nodeId) + "/scan";
}

std::string registrationResult(uint8_t nodeId) {
    return root(NodeKind::LDN) + "/registration/" + idSegment(nodeId) + "/result";
}

Inbound classify(std::string_view topic, NodeKind nodeKind, uint8_t nodeId) {
    const auto after = [&](const std::string& prefix) -> std::string_view {
        if (topic.size() > prefix.size() && topic.substr(0, prefix.size()) == prefix) {
            return topic.substr(prefix.size());
        }
        return {};
    };
    for (const std::string& prefix :
         {root(nodeKind) + "/cmd/all/", commandPrefix(nodeKind, nodeId)}) {
        const std::string_view action = after(prefix);
        if (!action.empty()) return {Kind::COMMAND, action};
    }
    if (topic == desiredConfig(nodeKind, nodeId)) return {Kind::CONFIG, {}};
    const std::string_view mac = after(registryPrefix(nodeKind));
    if (!mac.empty()) return {Kind::REGISTRY, mac};
    return {};
}

}  // namespace RdnTopics
