#pragma once

#include <cstdint>
#include <string>
#include <string_view>

/**
 * A node's MQTT topics, on Mission Control's `mc/{kind}/…` scheme with kind `rdn`
 * or `ldn`. Every topic string is built here so none is spelled out elsewhere.
 */
namespace RdnTopics {

/** Which device a node is to Mission Control. Both kinds run this firmware and join one tree, so
 * a node id is still used only once across the two. */
enum class NodeKind : uint8_t { RDN, LDN };

/** The kind segment, also the client id's prefix: `rdn` or `ldn`. */
const char* kindSegment(NodeKind nodeKind);

/** The id segment: the node id as two digits, e.g. `07`. */
std::string idSegment(uint8_t nodeId);

/** Retained presence: `online`, and `offline` as the session's Last Will. */
std::string status(NodeKind nodeKind, uint8_t nodeId);

/** Retained status report beside the presence topic: an encoded alleycat.rdn.RdnStatus. */
std::string statusReport(NodeKind nodeKind, uint8_t nodeId);

/**
 * Subscription for commands addressed to this node. An LDN's are on Mission Control's
 * `cmd/device/{id}/`; an RDN's are still on the older `cmd/{id}/`.
 */
std::string commandsForNode(NodeKind nodeKind, uint8_t nodeId);

/** Subscription for commands addressed to every node of this kind. */
std::string commandsForAll(NodeKind nodeKind);

/** Retained: this node's settings, an encoded alleycat.rdn.RdnConfig. */
std::string desiredConfig(NodeKind nodeKind, uint8_t nodeId);

/** Prefix of the retained per-PDN registry entries; the PDN's MAC follows it. */
std::string registryPrefix(NodeKind nodeKind);

/** Subscription for every registry entry. */
std::string registryAll(NodeKind nodeKind);

/** Where this node forwards a record frame: kind is `match` or `crash`. */
std::string record(NodeKind nodeKind, uint8_t nodeId, std::string_view kind);

/** Where an LDN reports the band on its reader. */
std::string registrationScan(uint8_t nodeId);

/** Where an LDN reports how an apply went. */
std::string registrationResult(uint8_t nodeId);

/** The command action that carries a RegistrationApply. */
inline constexpr char REGISTRATION_ACTION[] = "registration";

/** What an inbound topic is to this node. */
enum class Kind : uint8_t { OTHER, COMMAND, CONFIG, REGISTRY };

struct Inbound {
    Kind kind = Kind::OTHER;
    /** The action of a COMMAND (`freeze`), or the PDN MAC of a REGISTRY entry. */
    std::string_view detail;
};

/**
 * Classifies an inbound topic: a command for this node or for all, this node's
 * config, a registry entry, or none of them. The one place the inbound scheme is read.
 * `detail` points into `topic`.
 */
Inbound classify(std::string_view topic, NodeKind nodeKind, uint8_t nodeId);

}  // namespace RdnTopics
