#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "device/drivers/nfc-interface.hpp"

/** The PN532's host frames, with no hardware in them (PN532 user manual, 6.2.1 and 7.3). */
namespace Pn532Frame {

constexpr uint8_t HOST_TO_READER = 0xD4;
constexpr uint8_t READER_TO_HOST = 0xD5;
constexpr size_t ACK_SIZE = 6;
constexpr uint8_t ACK[ACK_SIZE] = {0x00, 0x00, 0xFF, 0x00, 0xFF, 0x00};
/** Preamble, start code, length and its checksum before the body; checksum and postamble after. */
constexpr size_t OVERHEAD = 7;

/** Frames a command: its code, then its parameters. At most 254 bytes. */
inline std::vector<uint8_t> encode(const std::vector<uint8_t>& command) {
    const uint8_t length = static_cast<uint8_t>(command.size() + 1);
    std::vector<uint8_t> frame = {
    0x00, 0x00, 0xFF, length, static_cast<uint8_t>(0x100 - length), HOST_TO_READER};
    uint8_t sum = HOST_TO_READER;
    for (uint8_t byte : command) {
        frame.push_back(byte);
        sum = static_cast<uint8_t>(sum + byte);
    }
    frame.push_back(static_cast<uint8_t>(0x100 - sum));
    frame.push_back(0x00);
    return frame;
}

/** True when `bytes` starts with an acknowledgement. */
inline bool isAck(const std::vector<uint8_t>& bytes) {
    if (bytes.size() < ACK_SIZE) return false;
    for (size_t i = 0; i < ACK_SIZE; i++) {
        if (bytes[i] != ACK[i]) return false;
    }
    return true;
}

/** Unpacks the reply to `command` into `payload`, without the reply code. False when it is
 * damaged, cut short or answers something else. Bytes after the frame are ignored. */
inline bool decode(const std::vector<uint8_t>& bytes, uint8_t command,
                   std::vector<uint8_t>& payload) {
    if (bytes.size() < OVERHEAD) return false;
    if (bytes[0] != 0x00 || bytes[1] != 0x00 || bytes[2] != 0xFF) return false;
    const size_t length = bytes[3];
    if (static_cast<uint8_t>(bytes[3] + bytes[4]) != 0) return false;
    if (length < 2 || bytes.size() < length + OVERHEAD) return false;
    uint8_t sum = 0;
    for (size_t i = 0; i <= length; i++) sum = static_cast<uint8_t>(sum + bytes[5 + i]);
    if (sum != 0) return false;
    if (bytes[5] != READER_TO_HOST || bytes[6] != static_cast<uint8_t>(command + 1)) return false;
    payload.assign(bytes.begin() + 7, bytes.begin() + 5 + static_cast<std::ptrdiff_t>(length));
    return true;
}

/** Reads the tag out of an InListPassiveTarget reply; no tag when it lists none or is malformed. */
inline NfcTag tagFromListReply(const std::vector<uint8_t>& payload) {
    // Count, target number, two bytes of SENS_RES, SEL_RES, UID length, UID.
    constexpr size_t UID_AT = 6;
    NfcTag tag;
    if (payload.size() < UID_AT || payload[0] == 0) return tag;
    const size_t length = payload[UID_AT - 1];
    if (length > tag.uid.size() || payload.size() < UID_AT + length) return tag;
    for (size_t i = 0; i < length; i++) tag.uid[i] = payload[UID_AT + i];
    tag.uidLength = static_cast<uint8_t>(length);
    tag.sak = payload[4];
    return tag;
}

}  // namespace Pn532Frame
