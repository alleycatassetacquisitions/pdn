#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include "device/drivers/nfc-interface.hpp"
#include "wireless/crc16.hpp"

/**
 * What a band holds: a player's code and the event it was written for, in one
 * MIFARE Classic block, so the two are never written apart. The layout is in
 * openspec/changes/registration-station/design.md.
 */
struct BandRecord {
    static constexpr size_t CODE_LENGTH = 4;
    static constexpr size_t EVENT_TAG_LENGTH = 6;
    using EventTag = std::array<uint8_t, EVENT_TAG_LENGTH>;

    /** The block it lives in: the first of sector 31, which only a 4K band has. */
    static constexpr uint8_t BLOCK = 31 * 4;
    static_assert(NfcInterface::isClassicDataBlock(BLOCK), "a band's keys must not be written");

    /** Four digits; empty for a band with no player. */
    std::string code;
    /** The first bytes of the event's UUID. */
    EventTag eventTag = {};

    /** True when both hold the same player and event. */
    bool operator==(const BandRecord& other) const {
        return code == other.code && eventTag == other.eventTag;
    }

    /** The tag of the event with this UUID. */
    static EventTag tagOf(const std::array<uint8_t, 16>& eventId) {
        EventTag tag;
        std::copy_n(eventId.begin(), tag.size(), tag.begin());
        return tag;
    }

    /** True for exactly four ASCII digits. */
    static bool isCode(const std::string& text) {
        return text.size() == CODE_LENGTH &&
               std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
    }

    /** The block to write. `code` must pass isCode. */
    NfcInterface::PageData encode() const {
        NfcInterface::PageData block = {MAGIC_0, MAGIC_1, VERSION};
        std::copy_n(code.begin(), CODE_LENGTH, block.begin() + CODE_AT);
        std::copy(eventTag.begin(), eventTag.end(), block.begin() + EVENT_TAG_AT);
        const uint16_t crc = crc16(block.data(), CRC_AT);
        block[CRC_AT] = static_cast<uint8_t>(crc & 0xFF);
        block[CRC_AT + 1] = static_cast<uint8_t>(crc >> 8);
        return block;
    }

    /** Reads a block. A blank, foreign or half-written one is a band with no player. */
    static BandRecord decode(const NfcInterface::PageData& block) {
        const uint16_t crc = static_cast<uint16_t>(block[CRC_AT] | (block[CRC_AT + 1] << 8));
        if (block[0] != MAGIC_0 || block[1] != MAGIC_1 || block[2] != VERSION ||
            crc != crc16(block.data(), CRC_AT)) {
            return {};
        }
        BandRecord record;
        record.code.assign(block.begin() + CODE_AT, block.begin() + CODE_AT + CODE_LENGTH);
        if (!isCode(record.code)) return {};
        std::copy_n(block.begin() + EVENT_TAG_AT, EVENT_TAG_LENGTH, record.eventTag.begin());
        return record;
    }

private:
    static constexpr uint8_t MAGIC_0 = 'A';
    static constexpr uint8_t MAGIC_1 = 'C';
    static constexpr uint8_t VERSION = 1;
    static constexpr size_t CODE_AT = 3;
    static constexpr size_t EVENT_TAG_AT = 7;
    static constexpr size_t CRC_AT = 14;
};
