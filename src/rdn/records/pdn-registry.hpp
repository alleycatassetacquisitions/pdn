#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

/** One PDN the event lists, as its retained registry entry carries it. */
struct PdnRegistryEntry {
    std::array<uint8_t, 16> inventory{};
    uint16_t label = 0;
    /** Uncompressed P-256 point: 0x04, X, Y. Held as published; nothing here verifies with it. */
    std::array<uint8_t, 65> publicKey{};
};

/**
 * The event's registry of PDNs, as Mission Control publishes it: one retained
 * entry per PDN MAC. Mission Control is the intended writer;
 * nothing authenticates it yet (docs/rdn-threat-model.md). The record forwarder
 * reads it to drop frames from addresses it does not list. Written and read on
 * the main loop only.
 */
class PdnRegistry {
public:
    using Mac = std::array<uint8_t, 6>;
    /** Entries held at most. Past this a new PDN is refused; a held one can still be updated. */
    static constexpr size_t MAX_ENTRIES = 1024;

    /**
     * Applies one registry message: `macHex` is the topic's last segment, `json`
     * its payload (`{"inventory": uuid, "label": n, "key": 130 hex digits}`). An
     * empty payload removes the PDN. False when the message is malformed or the
     * registry is full, which leaves any existing entry as it was.
     */
    bool apply(std::string_view macHex, const std::string& json);

    /** The entry for `mac` (6 bytes), or null when the registry does not list it. */
    const PdnRegistryEntry* find(const uint8_t* mac) const;

    /** PDNs currently registered. */
    size_t size() const { return entries.size(); }

private:
    std::map<Mac, PdnRegistryEntry> entries;
};
