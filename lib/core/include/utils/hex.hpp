#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

/** Hex text to and from bytes. Decoding takes either case; encoding writes lower case. */
namespace Hex {

/** The value of one hex digit, or -1 when `digit` is not one. */
inline int nibble(char digit) {
    if (digit >= '0' && digit <= '9') return digit - '0';
    if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
    if (digit >= 'A' && digit <= 'F') return digit - 'A' + 10;
    return -1;
}

/** Fills `bytes`; false unless `text` is exactly `count` bytes of hex. */
inline bool decode(std::string_view text, uint8_t* bytes, size_t count) {
    if (text.size() != count * 2) return false;
    for (size_t index = 0; index < count; ++index) {
        const int high = nibble(text[2 * index]);
        const int low = nibble(text[2 * index + 1]);
        if (high < 0 || low < 0) return false;
        bytes[index] = static_cast<uint8_t>((high << 4) | low);
    }
    return true;
}

/** `count` bytes as lower-case hex. */
inline std::string encode(const uint8_t* bytes, size_t count) {
    static constexpr char DIGITS[] = "0123456789abcdef";
    std::string text;
    text.reserve(count * 2);
    for (size_t index = 0; index < count; ++index) {
        text.push_back(DIGITS[bytes[index] >> 4]);
        text.push_back(DIGITS[bytes[index] & 15]);
    }
    return text;
}

}  // namespace Hex
