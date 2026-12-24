#pragma once

#include <cstdint>
#include <string>
#include <string_view>

/**
 * The RDN's MQTT topics, on Mission Control's `mc/{kind}/…` scheme with kind
 * `rdn`. Every topic string is built here so none is spelled out elsewhere.
 */
namespace RdnTopics {

inline constexpr char ROOT[] = "mc/rdn";

/** The id segment: the node id as two digits, e.g. `07`. */
std::string idSegment(uint8_t nodeId);

/** Retained presence: `online`, and `offline` as the session's Last Will. */
std::string status(uint8_t nodeId);

/** Retained status report beside the presence topic: an encoded alleycat.rdn.RdnStatus. */
std::string statusReport(uint8_t nodeId);

/** Subscription for commands addressed to this node. */
std::string commandsForNode(uint8_t nodeId);

/** Subscription for commands addressed to every RDN. */
std::string commandsForAll();

/** Retained: the active event's UUID. */
std::string desiredEvent();

/** Prefix of the retained per-PDN registry entries; the PDN's MAC follows it. */
std::string registryPrefix();

/** Subscription for every registry entry. */
std::string registryAll();

/** Where this node forwards a record frame: kind is `match` or `crash`. */
std::string record(uint8_t nodeId, std::string_view kind);

/** What an inbound topic is to this node. */
enum class Kind : uint8_t { OTHER, COMMAND, EVENT, REGISTRY };

struct Inbound {
    Kind kind = Kind::OTHER;
    /** The action of a COMMAND (`freeze`), or the PDN MAC of a REGISTRY entry. */
    std::string_view detail;
};

/**
 * Classifies an inbound topic: a command for this node or for all, the event,
 * a registry entry, or none of them. The one place the inbound scheme is read.
 * `detail` points into `topic`.
 */
Inbound classify(std::string_view topic, uint8_t nodeId);

}  // namespace RdnTopics
