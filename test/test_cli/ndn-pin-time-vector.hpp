#pragma once

#include <algorithm>
#include <string_view>

#include "wireless/ndn-pin-time.hpp"

#ifdef PDN_TEST_NDN_MBEDTLS
#include PDN_TEST_NDN_MBEDTLS
#endif

namespace PinTimeVector {
constexpr int64_t UTC_MS = 1792359000000LL;
constexpr char VERIFICATION_POINT[] =
"04009d1b1bc2641d26976dc7b49d29760d6976f38adc2263b5f4092e56ba5a73fc"
"a04def3e67867eb1e2336fad05ed5bcef90df8cc8b74a22b3d16d2c57090979c";
constexpr char DIGEST[] = "2fe40181ad19641c17a2f39f55f0367df96994c780578911dc53d1c79a27fe46";
constexpr char SIGNATURE[] = "13f5a4e1fa472823ae50eb1e01c7fe4fd3537ba5857c4eb9731a1a9edc1892e77"
                             "60bb84ee41bdb43ea668a5aa7badc35e6a23f28791110ccfbd90b01ef5cdba5";
constexpr char WRONG_SIGNATURE[] =
"e16afabb539c655130da037ebbb5b5a959b82d04e8d244a2ed3a666fa658026511"
"dfa2b0950d66bfab6a6453625af69392a2c2d463d0cc54e64e15cc7a7b91de";

inline void fromHex(std::string_view hex, uint8_t* bytes) {
    const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < hex.size() / 2; ++i) {
        bytes[i] = static_cast<uint8_t>((std::find(digits, digits + 16, hex[2 * i]) - digits) * 16 +
                                        (std::find(digits, digits + 16, hex[2 * i + 1]) - digits));
    }
}

/** Deterministic nonsecret reply for 32 bytes of 0x01. */
inline std::array<uint8_t, NdnPinTime::REPLY_SIZE> reply(bool wrongSigner = false) {
    std::array<uint8_t, NdnPinTime::REPLY_SIZE> bytes{};
    std::fill_n(bytes.data(), NdnPinTime::CHALLENGE_SIZE, 1);
    fromHex("000001a150ebe7c0", bytes.data() + NdnPinTime::CHALLENGE_SIZE);
    fromHex(wrongSigner ? WRONG_SIGNATURE : SIGNATURE,
            bytes.data() + NdnPinTime::CHALLENGE_SIZE + NdnPinTime::UTC_SIZE);
    return bytes;
}

/** Native CI compares the exact vector boundary; with the host SDK library it runs target crypto.
 */
inline NdnPinTime::Verify verifier() {
#ifdef PDN_TEST_NDN_MBEDTLS
    static Esp32S3NdnTimeVerifier verifier(VERIFICATION_POINT);
    return verifier.getVerifier();
#else
    return [](const NdnPinTime::Digest& digest, const uint8_t* signature) {
        NdnPinTime::Digest expectedDigest;
        uint8_t expectedSignature[NdnPinTime::SIGNATURE_SIZE];
        fromHex(DIGEST, expectedDigest.data());
        fromHex(SIGNATURE, expectedSignature);
        return digest == expectedDigest &&
               std::equal(expectedSignature, expectedSignature + sizeof(expectedSignature),
                          signature);
    };
#endif
}
}  // namespace PinTimeVector
