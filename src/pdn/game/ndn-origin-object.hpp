#pragma once

#include <array>
#include <cstdint>
#include <cstring>

#include "game/ndn-record-wire.hpp"

namespace NdnOrigin {
inline constexpr uint8_t RECORD_ROLE = 1;  // PDN origin, not an NDN receipt signer.
inline constexpr size_t DER_CAPACITY = 72;
using Nonce = std::array<uint8_t, 16>;

struct Context {
    uint8_t role;
    uint8_t event[16];
    uint8_t inventory[16];
    uint8_t labelBigEndian[2];
    uint8_t originMac[6];
    uint8_t nonce[16];
};
static_assert(sizeof(Context) == 57);

// seqId is transport metadata. The rest is the persisted, exact signed object.
template <size_t Size> struct Frame {
    uint8_t seqId;
    uint8_t kind;
    uint8_t recordNumber[4];
    Context context;
    uint8_t content[Size];
    uint8_t signatureLength;
    uint8_t signature[DER_CAPACITY];  // Canonical DER, then zero padding.

    /// The first byte covered by the origin key (after its own domain separator).
    const uint8_t* canonicalBytes() const { return reinterpret_cast<const uint8_t*>(this) + 1; }
    static constexpr size_t CANONICAL_SIZE = 1 + 4 + sizeof(Context) + Size;
    static constexpr size_t SIGNED_SIZE = CANONICAL_SIZE + 1 + DER_CAPACITY;

    /// Writes the retained record number in little-endian form.
    void setNumber(uint32_t number) {
        for (unsigned byte = 0; byte < 4; ++byte) {
            recordNumber[byte] = static_cast<uint8_t>(number >> (byte * 8));
        }
    }

    /// Reads the retained record number from its canonical representation.
    uint32_t getNumber() const {
        uint32_t number = 0;
        for (unsigned byte = 0; byte < 4; ++byte) {
            number |= static_cast<uint32_t>(recordNumber[byte]) << (byte * 8);
        }
        return number;
    }
};

using MatchFrame = Frame<sizeof(NdnMatchRecord)>;
using CrashFrame = Frame<sizeof(NdnCrashRecord)>;
static_assert(sizeof(MatchFrame) == 248 && sizeof(CrashFrame) == 178);
static_assert(offsetof(MatchFrame, signatureLength) == 1 + MatchFrame::CANONICAL_SIZE);
static_assert(offsetof(CrashFrame, signatureLength) == 1 + CrashFrame::CANONICAL_SIZE);

// The receipt key has its own role and domain. CRC remains the old prefix check.
inline constexpr char SAVED_DOMAIN[] = "PDN-NDN-SAVED-v2";
inline constexpr size_t RECEIPT_PREIMAGE_SIZE = sizeof(SAVED_DOMAIN) - 1 + 6 + 32;
using ReceiptPreimage = std::array<uint8_t, RECEIPT_PREIMAGE_SIZE>;

/// Binds the designated NDN and SHA-256 of the exact origin-signed object.
inline ReceiptPreimage receiptPreimage(const uint8_t* ndnMac, const uint8_t* signedDigest) {
    ReceiptPreimage result{};
    size_t offset = sizeof(SAVED_DOMAIN) - 1;
    std::memcpy(result.data(), SAVED_DOMAIN, offset);
    std::memcpy(result.data() + offset, ndnMac, 6);
    std::memcpy(result.data() + offset + 6, signedDigest, 32);
    return result;
}
}  // namespace NdnOrigin
