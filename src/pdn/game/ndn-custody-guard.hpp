#pragma once

#include <array>
#include <charconv>
#include <string_view>

#include "device/drivers/storage-interface.hpp"
#include "game/ndn-record-wire.hpp"

inline constexpr char NDN_MATCH_NAMESPACE[] = "ndn_matches";

namespace NdnCustodyGuard {
// IDF NVS strings cannot span pages. Including the string entry and trailing
// NUL, each copy takes 66 of a page's 126 entries, even after garbage collection.
inline constexpr size_t WIDE_SIZE = 2048;
inline constexpr size_t NVS_ENTRIES_PER_PAGE = 126;
inline constexpr size_t NVS_ENTRY_SIZE = 32;
inline constexpr size_t NVS_GUARD_ENTRIES = 1 + (WIDE_SIZE + NVS_ENTRY_SIZE) / NVS_ENTRY_SIZE;
static_assert(NVS_GUARD_ENTRIES * 2 > NVS_ENTRIES_PER_PAGE);
inline constexpr char PADDING = '!';

/// Reads a guard without interpreting absent, malformed and empty as equivalent.
inline StorageReadResult read(StorageInterface& storage, const char* key, std::string& payload) {
    const StorageReadResult result = storage.readString(NDN_MATCH_NAMESPACE, key, payload);
    if (result != StorageReadResult::FOUND) return result;
    if (payload.size() != WIDE_SIZE) return StorageReadResult::ERROR;
    const size_t end = payload.find(PADDING);
    if (end == 0 || end == std::string::npos ||
        payload.find_first_not_of(PADDING, end) != std::string::npos) {
        return StorageReadResult::ERROR;
    }
    payload.resize(end);
    return StorageReadResult::FOUND;
}

/// Commits one page-majority copy and checks the value through the read path.
inline bool write(StorageInterface& storage, const char* key, std::string_view payload) {
    if (payload.empty() || payload.size() >= WIDE_SIZE ||
        payload.find(PADDING) != std::string_view::npos) {
        return false;
    }
    std::string encoded(payload);
    encoded.resize(WIDE_SIZE, PADDING);
    if (storage.write(NDN_MATCH_NAMESPACE, key, encoded) != encoded.size()) return false;
    return read(storage, key, encoded) == StorageReadResult::FOUND && encoded == payload;
}

struct Intent {
    uint32_t legacyNewest = 0;
    uint32_t number = 0;
    std::array<uint8_t, 32> digest{};

    /** Compares both the record identity and the signed-object digest. */
    bool operator==(const Intent& other) const {
        return legacyNewest == other.legacyNewest && number == other.number &&
               digest == other.digest;
    }
};

struct OfferReplicas {
    // A missing replica is not permission to create a new offer. A surviving
    // nonzero intent can repair its peer only against the exact signed bytes.
    Intent latest;
    std::array<Intent, 2> copies{};
    std::array<bool, 2> present{};

    /** True only when the independently stored intents agree. */
    bool committed() const { return present[0] && present[1] && copies[0] == copies[1]; }
};

inline const std::array<const char*, 2>& offerKeys(SavedRecordKind kind) {
    static constexpr std::array<const char*, 2> MATCH{"guard_match_a", "guard_match_b"};
    static constexpr std::array<const char*, 2> CRASH{"guard_crash_a", "guard_crash_b"};
    return kind == SavedRecordKind::MATCH ? MATCH : CRASH;
}

inline unsigned hexDigit(char digit) {
    if (digit >= '0' && digit <= '9') return digit - '0';
    if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
    return 16;
}

inline bool decodeHex(std::string_view text, uint8_t* bytes, size_t count) {
    if (text.size() != 2 * count) return false;
    for (size_t i = 0; i < count; ++i) {
        const unsigned high = hexDigit(text[2 * i]);
        const unsigned low = hexDigit(text[2 * i + 1]);
        if (high > 15 || low > 15) return false;
        bytes[i] = static_cast<uint8_t>((high << 4) | low);
    }
    return true;
}

inline void appendHex(std::string& text, const uint8_t* bytes, size_t count) {
    constexpr char HEX[] = "0123456789abcdef";
    for (size_t i = 0; i < count; ++i) {
        text += HEX[bytes[i] >> 4];
        text += HEX[bytes[i] & 15];
    }
}

inline bool decodeIntent(std::string_view payload, Intent& intent) {
    const size_t first = payload.find('/');
    if (first == std::string_view::npos) return false;
    const size_t second = payload.find('/', first + 1);
    if (second == std::string_view::npos) return false;
    const char* start = payload.data();
    const char* cutoffEnd = start + first;
    const char* numberEnd = start + second;
    const std::from_chars_result cutoff = std::from_chars(start, cutoffEnd, intent.legacyNewest);
    const std::from_chars_result number = std::from_chars(cutoffEnd + 1, numberEnd, intent.number);
    return cutoff.ec == std::errc{} && cutoff.ptr == cutoffEnd && number.ec == std::errc{} &&
           number.ptr == numberEnd &&
           decodeHex(payload.substr(second + 1), intent.digest.data(), intent.digest.size()) &&
           (intent.number != 0 || intent.digest == std::array<uint8_t, 32>{});
}

/// Reads both independent copies and rejects incomparable or malformed intent.
inline StorageReadResult readOffer(StorageInterface& storage, SavedRecordKind kind,
                                   OfferReplicas& replicas) {
    const std::array<const char*, 2>& keys = offerKeys(kind);
    std::string payload;
    for (size_t i = 0; i < keys.size(); ++i) {
        const StorageReadResult result = read(storage, keys[i], payload);
        if (result == StorageReadResult::NOT_FOUND) continue;
        if (result != StorageReadResult::FOUND || !decodeIntent(payload, replicas.copies[i])) {
            return StorageReadResult::ERROR;
        }
        replicas.present[i] = true;
    }
    if (!replicas.present[0] && !replicas.present[1]) return StorageReadResult::NOT_FOUND;
    const Intent& first = replicas.copies[0];
    const Intent& second = replicas.copies[1];
    if (replicas.present[0] && replicas.present[1] &&
        (first.legacyNewest != second.legacyNewest ||
         (first.number == second.number && first.digest != second.digest))) {
        return StorageReadResult::ERROR;
    }
    replicas.latest =
    !replicas.present[1] || (replicas.present[0] && first.number >= second.number) ? first : second;
    return StorageReadResult::FOUND;
}

/// Advances or repairs copies without rewriting one that already holds this intent.
inline bool writeOffer(StorageInterface& storage, SavedRecordKind kind,
                       const OfferReplicas& replicas, const Intent& intent) {
    std::string payload =
    std::to_string(intent.legacyNewest) + '/' + std::to_string(intent.number) + '/';
    appendHex(payload, intent.digest.data(), intent.digest.size());
    const std::array<const char*, 2>& keys = offerKeys(kind);
    for (size_t i = 0; i < keys.size(); ++i) {
        if ((!replicas.present[i] || !(replicas.copies[i] == intent)) &&
            !write(storage, keys[i], payload)) {
            return false;
        }
    }
    OfferReplicas verified;
    return readOffer(storage, kind, verified) == StorageReadResult::FOUND && verified.committed() &&
           verified.latest == intent;
}
}  // namespace NdnCustodyGuard
