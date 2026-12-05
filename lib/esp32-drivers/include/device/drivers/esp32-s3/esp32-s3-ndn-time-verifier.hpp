#pragma once

#include <array>
#include <string_view>

#include <mbedtls/ecdsa.h>

#include "wireless/ndn-pin-time.hpp"

/** Verifies the proposed time reply using only a separately provisioned P-256 public point. */
class Esp32S3NdnTimeVerifier {
public:
    /** An empty or invalid SEC1 point leaves the verifier unavailable. */
    explicit Esp32S3NdnTimeVerifier(std::string_view hex) {
        mbedtls_ecp_group_init(&group);
        mbedtls_ecp_point_init(&point);
        std::array<uint8_t, 65> bytes{};
        if (hex.size() != bytes.size() * 2) return;
        for (size_t i = 0; i < bytes.size(); ++i) {
            const int high = nibble(hex[2 * i]);
            const int low = nibble(hex[2 * i + 1]);
            if (high < 0 || low < 0) return;
            bytes[i] = static_cast<uint8_t>((high << 4) | low);
        }
        ready = bytes[0] == 4 && mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
                mbedtls_ecp_point_read_binary(&group, &point, bytes.data(), bytes.size()) == 0 &&
                mbedtls_ecp_check_pubkey(&group, &point) == 0;
    }
    /** Releases the public curve and point. */
    ~Esp32S3NdnTimeVerifier() {
        mbedtls_ecp_point_free(&point);
        mbedtls_ecp_group_free(&group);
    }
    /** The mbedTLS group and point cannot be shared by copying their storage. */
    Esp32S3NdnTimeVerifier(const Esp32S3NdnTimeVerifier&) = delete;
    /** The mbedTLS group and point cannot be reassigned by copying their storage. */
    Esp32S3NdnTimeVerifier& operator=(const Esp32S3NdnTimeVerifier&) = delete;

    /** Returns an empty verifier without a valid, provisioned point. */
    NdnPinTime::Verify getVerifier() {
        if (!ready) return {};
        return [this](const NdnPinTime::Digest& digest, const uint8_t* signature) {
            mbedtls_mpi r;
            mbedtls_mpi s;
            mbedtls_mpi_init(&r);
            mbedtls_mpi_init(&s);
            const bool valid =
            mbedtls_mpi_read_binary(&r, signature, 32) == 0 &&
            mbedtls_mpi_read_binary(&s, signature + 32, 32) == 0 &&
            mbedtls_ecdsa_verify(&group, digest.data(), digest.size(), &point, &r, &s) == 0;
            mbedtls_mpi_free(&s);
            mbedtls_mpi_free(&r);
            return valid;
        };
    }

private:
    static int nibble(char digit) {
        if (digit >= '0' && digit <= '9') return digit - '0';
        if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
        if (digit >= 'A' && digit <= 'F') return digit - 'A' + 10;
        return -1;
    }

    mbedtls_ecp_group group{};
    mbedtls_ecp_point point{};
    bool ready = false;
};
