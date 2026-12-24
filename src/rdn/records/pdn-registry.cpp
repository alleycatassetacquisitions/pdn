#include "records/pdn-registry.hpp"

#include <cstring>

#include <ArduinoJson.h>

#include "utils/hex.hpp"
#include "utils/uuid-bytes.hpp"

void PdnRegistry::setEvent(const uint8_t* uuid) {
    hasEvent = false;
    if (uuid == nullptr) return;
    for (size_t index = 0; index < event.size(); ++index) {
        if (uuid[index] != 0) hasEvent = true;
    }
    if (hasEvent) std::memcpy(event.data(), uuid, event.size());
}

bool PdnRegistry::apply(std::string_view macHex, const std::string& json) {
    Mac mac;
    if (!Hex::decode(macHex, mac.data(), mac.size())) return false;
    if (json.empty()) {
        entries.erase(mac);
        return true;
    }
    JsonDocument document;
    if (deserializeJson(document, json) != DeserializationError::Ok) return false;
    const char* inventory = document["inventory"] | "";
    const char* key = document["key"] | "";
    const int label = document["label"] | 0;
    PdnRegistryEntry entry;
    UUIDBytes parsed;
    if (std::strlen(inventory) != UUIDBytes::TEXT_LENGTH || !UUIDBytes::parse(inventory, parsed) ||
        parsed.isZero() || label < 1 || label > 9999 ||
        !Hex::decode(key, entry.publicKey.data(), entry.publicKey.size()) ||
        entry.publicKey[0] != 0x04) {
        return false;
    }
    std::memcpy(entry.inventory.data(), parsed.bytes, entry.inventory.size());
    entry.label = static_cast<uint16_t>(label);
    if (entries.size() >= MAX_ENTRIES && entries.find(mac) == entries.end()) return false;
    entries[mac] = entry;
    return true;
}

const PdnRegistryEntry* PdnRegistry::find(const uint8_t* mac) const {
    Mac key;
    std::memcpy(key.data(), mac, key.size());
    const auto found = entries.find(key);
    return found != entries.end() ? &found->second : nullptr;
}

bool PdnRegistry::getEvent(std::array<uint8_t, 16>& out) const {
    if (hasEvent) out = event;
    return hasEvent;
}
