#pragma once

#include <algorithm>
#include <array>
#include <cstring>

#include "device/remote-device-coordinator.hpp"
#include "game/player-types.hpp"
#include "game/record-key.hpp"
#include "utils/secure-wipe.hpp"

namespace DeskTransaction {

/** Control and data share the cabled queue; nothing is accepted from ESP-NOW. */
enum class Message : uint8_t { JOIN, LEAVE, OFFER, ACCEPT, READY, PULL, DATA, FAILED, CONFIRM };

// A join identifies one PDN screen tenure. A transaction identifies one tap.
// All peer builds use the same little-endian packed layout for the cable.
struct Header {
    Message message;
    uint32_t join;
    uint32_t transaction;
    uint16_t offset;
} __attribute__((packed));
static_assert(sizeof(Header) == 11);
constexpr size_t CHUNK_SIZE = APPLICATION_PAYLOAD_MAX_LEN - sizeof(Header);
constexpr size_t DELIVERY_SIZE = RECORD_KEY_SIZE + sizeof(PlayerProvisionPacket);
constexpr unsigned long DELIVERY_TIMEOUT_MS = 10000;

/** Copies the short header out of an unaligned serial buffer. */
inline bool read(const uint8_t* bytes, size_t length, Header& header) {
    if (length < sizeof(Header) || length > APPLICATION_PAYLOAD_MAX_LEN) return false;
    memcpy(&header, bytes, sizeof(header));
    return header.join != 0;
}

/** Queues exactly one bounded cable frame. Wipes the stack copy if it held a key. */
inline bool send(RemoteDeviceCoordinator& coordinator, SerialIdentifier jack, Header header,
                 const uint8_t* data = nullptr, size_t length = 0, unsigned long deadline = 0) {
    std::array<uint8_t, APPLICATION_PAYLOAD_MAX_LEN> bytes;
    memcpy(bytes.data(), &header, sizeof(header));
    if (length != 0) memcpy(bytes.data() + sizeof(header), data, length);
    const bool queued =
    header.message == Message::DATA
    ? coordinator.sendDeskData(jack, bytes.data(), sizeof(header) + length, deadline)
    : coordinator.sendApplicationFrame(jack, ApplicationFrameKind::DESK_TRANSACTION, bytes.data(),
                                       sizeof(header) + length);
    if (length != 0) secureWipe(bytes.data() + sizeof(header), length);
    return queued;
}

/** Returns the expected length for the next exact offset, or zero beyond the delivery. */
inline size_t chunkLength(size_t offset) {
    return offset < DELIVERY_SIZE ? std::min(CHUNK_SIZE, DELIVERY_SIZE - offset) : 0;
}

}  // namespace DeskTransaction
