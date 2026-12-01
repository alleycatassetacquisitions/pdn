#pragma once

#include "checkin/origin-key.hpp"

#include <charconv>
#include <string_view>

namespace OriginCheckin {

inline constexpr std::string_view COMMAND = "ORIGIN-CHECKIN";
inline constexpr size_t MAX_COMMAND = 128;
inline constexpr size_t MAX_RESPONSE = 345;
using Response = std::array<char, MAX_RESPONSE>;

namespace Detail {
inline int nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

template <size_t Size> bool decodeHex(std::string_view value, std::array<uint8_t, Size>& bytes) {
    if (value.size() != Size * 2) return false;
    for (size_t index = 0; index < Size; ++index) {
        const int high = nibble(value[index * 2]);
        const int low = nibble(value[index * 2 + 1]);
        if (high < 0 || low < 0) return false;
        bytes[index] = static_cast<uint8_t>((high << 4) | low);
    }
    return true;
}

inline char* encodeHex(const uint8_t* bytes, size_t length, char* output) {
    constexpr char HEX[] = "0123456789abcdef";
    for (size_t index = 0; index < length; ++index) {
        *output++ = HEX[bytes[index] >> 4];
        *output++ = HEX[bytes[index] & 15];
    }
    return output;
}
}  // namespace Detail

/// Handles only the physical desk command. Response contains public data or a refusal.
inline bool handleCommand(OriginKey& key, std::string_view line, Response& response) {
    const size_t commandEnd = line.find(' ');
    if (line.substr(0, commandEnd) != COMMAND) return false;
    constexpr char REFUSAL[] = "\nORIGIN-REFUSED\n";
    memcpy(response.data(), REFUSAL, sizeof(REFUSAL));
    if (commandEnd == std::string_view::npos || line.size() > MAX_COMMAND) return true;
    line.remove_prefix(commandEnd + 1);
    std::array<std::string_view, 4> fields{};
    for (size_t index = 0; index < fields.size() - 1; ++index) {
        const size_t end = line.find(' ');
        if (end == std::string_view::npos) return true;
        fields[index] = line.substr(0, end);
        line.remove_prefix(end + 1);
    }
    fields.back() = line;
    Identity identity{};
    Challenge challenge{};
    const std::from_chars_result label =
    std::from_chars(fields[1].data(), fields[1].data() + fields[1].size(), identity.label);
    if (!Detail::decodeHex(fields[0], identity.inventoryId) || label.ec != std::errc{} ||
        label.ptr != fields[1].data() + fields[1].size() ||
        !Detail::decodeHex(fields[2], challenge) || (fields[3] != "new" && fields[3] != "known"))
        return true;

    PublicProof proof{};
    if (!key.checkIn(identity, challenge, fields[3] == "new", proof)) return true;
    constexpr char PREFIX[] = "\nORIGIN-PROOF ";
    static_assert(sizeof(PREFIX) + 2 * (PublicProof{}.publicDer.size() + Signature{}.der.size()) +
                  2 <=
                  MAX_RESPONSE);
    char* output = std::copy_n(PREFIX, sizeof(PREFIX) - 1, response.data());
    output = Detail::encodeHex(proof.publicDer.data(), proof.publicDer.size(), output);
    *output++ = ' ';
    output = Detail::encodeHex(proof.signature.der.data(), proof.signature.length, output);
    *output++ = '\n';
    *output = '\0';
    return true;
}

}  // namespace OriginCheckin
