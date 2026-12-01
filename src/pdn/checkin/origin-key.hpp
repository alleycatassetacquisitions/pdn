#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/ecp.h>
#include <mbedtls/entropy.h>
#include <mbedtls/pk.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha256.h>

namespace OriginCheckin {

using InventoryId = std::array<uint8_t, 16>;
using Challenge = std::array<uint8_t, 32>;

struct Identity {
    InventoryId inventoryId{};
    uint16_t label{};

    /** Compares both parts of the local inventory binding. */
    bool operator==(const Identity& other) const {
        return inventoryId == other.inventoryId && label == other.label;
    }

    /** Rejects a nil inventory UUID or a label outside the desk's supported range. */
    bool isValid() const {
        return label >= 1 && label <= 9999 &&
               std::any_of(inventoryId.begin(), inventoryId.end(),
                           [](uint8_t byte) { return byte != 0; });
    }
};

struct Signature {
    std::array<uint8_t, 72> der{};  // Maximum ASN.1 DER size for ECDSA P-256.
    size_t length{};
};

struct PublicProof {
    std::array<uint8_t, 91> publicDer{};  // P-256 SubjectPublicKeyInfo, uncompressed point.
    Signature signature;
};

inline constexpr char PROOF_DOMAIN[] = "PDN-ORIGIN-CHECKIN-V1";
inline constexpr char RECORD_DOMAIN[] = "PDN-ORIGIN-RECORD-V1";

/// Backend must distinguish an absent item from every I/O error and commit each write.
class KeyStore {
public:
    /** ABSENT permits first enrollment; ERROR never does. */
    enum class Read { PRESENT, ABSENT, ERROR };
    /** Allows platform stores to be destroyed through the shared interface. */
    virtual ~KeyStore() = default;
    /** Reads a single item, rejecting any size other than length. */
    virtual Read read(const char* name, uint8_t* bytes, size_t length) = 0;
    /** Writes one item and reports success only after commit. */
    virtual bool write(const char* name, const uint8_t* bytes, size_t length) = 0;
};

/// Call from one device task; USB check-in is the only call that can create a key.
class OriginKey {
public:
    /** Borrows the store and optionally gates operations on platform entropy readiness. */
    explicit OriginKey(KeyStore& store, bool (*entropyReady)() = nullptr)
        : store(store)
        , entropyReady(entropyReady) {}

    /** Binds the first local enrollment to an inventory identity. Repeats must match. */
    bool checkIn(const Identity& identity, const Challenge& challenge, bool allowCreate,
                 PublicProof& proof) {
        if (!identity.isValid() || !hasEntropy()) return false;
        Saved saved;
        const KeyStore::Read state = readSaved(saved);
        if (state == KeyStore::Read::ERROR || (state == KeyStore::Read::ABSENT && !allowCreate))
            return false;
        if (state == KeyStore::Read::PRESENT && !(decodeIdentity(saved) == identity)) return false;
        Crypto crypto;
        if (!crypto.seed()) return false;
        if (state == KeyStore::Read::ABSENT) {
            if (!create(saved, identity, crypto)) return false;
        } else if (!loadKey(saved, crypto)) {
            return false;
        }
        if (mbedtls_pk_write_pubkey_der(&crypto.key, proof.publicDer.data(),
                                        proof.publicDer.size()) !=
            static_cast<int>(proof.publicDer.size()))
            return false;
        std::array<uint8_t, IDENTITY_SIZE + Challenge{}.size()> context{};
        std::copy_n(saved.bytes.begin(), IDENTITY_SIZE, context.begin());
        std::copy(challenge.begin(), challenge.end(), context.begin() + IDENTITY_SIZE);
        return sign(crypto, PROOF_DOMAIN, sizeof(PROOF_DOMAIN), context.data(), context.size(),
                    proof.signature);
    }

    /** One owner of the local key binding. */
    OriginKey(const OriginKey&) = delete;
    /** A live key handle cannot be replaced by assignment. */
    OriginKey& operator=(const OriginKey&) = delete;

    /** Gets the locally bound inventory identity; never generates or replaces a key. */
    bool getIdentity(Identity& identity) {
        Saved saved;
        if (readSaved(saved) != KeyStore::Read::PRESENT) return false;
        identity = decodeIdentity(saved);
        return identity.isValid();
    }

    /** Signs the caller's canonical bytes, which must include the bound inventory identity. */
    bool signRecord(const uint8_t* bytes, size_t length, Signature& signature) {
        signature.length = 0;
        if (bytes == nullptr || length == 0 || !hasEntropy()) return false;
        Saved saved;
        Crypto crypto;
        return readSaved(saved) == KeyStore::Read::PRESENT && crypto.seed() &&
               loadKey(saved, crypto) &&
               sign(crypto, RECORD_DOMAIN, sizeof(RECORD_DOMAIN), bytes, length, signature);
    }

private:
    bool hasEntropy() const { return entropyReady == nullptr || entropyReady(); }

    static constexpr size_t IDENTITY_SIZE = 18;
    static constexpr size_t PRIVATE_DER_CAPACITY = 128;
    using Digest = std::array<uint8_t, 32>;

    struct Saved {
        // Inventory UUID, big-endian label, DER length, right-aligned private DER.
        std::array<uint8_t, IDENTITY_SIZE + 1 + PRIVATE_DER_CAPACITY> bytes{};
        /** Clears the transient private DER bytes when they leave scope. */
        ~Saved() { mbedtls_platform_zeroize(bytes.data(), bytes.size()); }
    };

    struct Crypto {
        mbedtls_entropy_context entropy;
        mbedtls_ctr_drbg_context random;
        mbedtls_pk_context key;
        /** Establishes empty mbedTLS contexts before seeding or loading a key. */
        Crypto() {
            mbedtls_entropy_init(&entropy);
            mbedtls_ctr_drbg_init(&random);
            mbedtls_pk_init(&key);
        }
        /** Releases all mbedTLS contexts, including on an early error. */
        ~Crypto() {
            mbedtls_pk_free(&key);
            mbedtls_ctr_drbg_free(&random);
            mbedtls_entropy_free(&entropy);
        }
        /** Seeds the DRBG from the platform entropy source. */
        bool seed() {
            return mbedtls_ctr_drbg_seed(&random, mbedtls_entropy_func, &entropy, nullptr, 0) == 0;
        }
    };

    static Identity decodeIdentity(const Saved& saved) {
        Identity identity{};
        std::copy_n(saved.bytes.begin(), identity.inventoryId.size(), identity.inventoryId.begin());
        identity.label = static_cast<uint16_t>((saved.bytes[16] << 8) | saved.bytes[17]);
        return identity;
    }

    KeyStore::Read readSaved(Saved& saved) {
        Digest guard{};
        Digest digest{};
        const KeyStore::Read header = store.read("guard_v1", guard.data(), guard.size());
        const KeyStore::Read payload = store.read("key_v1", saved.bytes.data(), saved.bytes.size());
        if (header == KeyStore::Read::ABSENT && payload == KeyStore::Read::ABSENT) return header;
        if (header != KeyStore::Read::PRESENT || payload != KeyStore::Read::PRESENT ||
            mbedtls_sha256(saved.bytes.data(), saved.bytes.size(), digest.data(), 0) != 0 ||
            guard != digest)
            return KeyStore::Read::ERROR;
        return KeyStore::Read::PRESENT;
    }

    bool create(Saved& saved, const Identity& identity, Crypto& crypto) {
        if (mbedtls_pk_setup(&crypto.key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY)) != 0 ||
            mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(crypto.key),
                                mbedtls_ctr_drbg_random, &crypto.random) != 0)
            return false;
        std::copy(identity.inventoryId.begin(), identity.inventoryId.end(), saved.bytes.begin());
        saved.bytes[16] = static_cast<uint8_t>(identity.label >> 8);
        saved.bytes[17] = static_cast<uint8_t>(identity.label);
        const int size = mbedtls_pk_write_key_der(
        &crypto.key, saved.bytes.data() + IDENTITY_SIZE + 1, PRIVATE_DER_CAPACITY);
        if (size <= 0 || size > static_cast<int>(PRIVATE_DER_CAPACITY)) return false;
        saved.bytes[IDENTITY_SIZE] = static_cast<uint8_t>(size);
        Digest digest{};
        // Commit the guard first. An interrupted enrollment fails closed, never rekeys.
        if (mbedtls_sha256(saved.bytes.data(), saved.bytes.size(), digest.data(), 0) != 0 ||
            !store.write("guard_v1", digest.data(), digest.size()) ||
            !store.write("key_v1", saved.bytes.data(), saved.bytes.size()))
            return false;
        Saved persisted;
        return readSaved(persisted) == KeyStore::Read::PRESENT && persisted.bytes == saved.bytes;
    }

    static bool loadKey(const Saved& saved, Crypto& crypto) {
        const size_t size = saved.bytes[IDENTITY_SIZE];
        return size > 0 && size <= PRIVATE_DER_CAPACITY && decodeIdentity(saved).isValid() &&
               mbedtls_pk_parse_key(&crypto.key, saved.bytes.data() + saved.bytes.size() - size,
                                    size, nullptr, 0, mbedtls_ctr_drbg_random,
                                    &crypto.random) == 0 &&
               mbedtls_pk_can_do(&crypto.key, MBEDTLS_PK_ECKEY) &&
               mbedtls_ecp_keypair_get_group_id(mbedtls_pk_ec(crypto.key)) ==
               MBEDTLS_ECP_DP_SECP256R1;
    }

    static bool sign(Crypto& crypto, const char* domain, size_t domainLength, const uint8_t* bytes,
                     size_t length, Signature& signature) {
        Digest digest{};
        mbedtls_sha256_context hash;
        mbedtls_sha256_init(&hash);
        const bool hashed =
        mbedtls_sha256_starts(&hash, 0) == 0 &&
        mbedtls_sha256_update(&hash, reinterpret_cast<const uint8_t*>(domain), domainLength) == 0 &&
        mbedtls_sha256_update(&hash, bytes, length) == 0 &&
        mbedtls_sha256_finish(&hash, digest.data()) == 0;
        mbedtls_sha256_free(&hash);
        signature.length = 0;
        return hashed &&
               mbedtls_pk_sign(&crypto.key, MBEDTLS_MD_SHA256, digest.data(), digest.size(),
                               signature.der.data(), signature.der.size(), &signature.length,
                               mbedtls_ctr_drbg_random, &crypto.random) == 0;
    }

    KeyStore& store;
    bool (*entropyReady)();
};

}  // namespace OriginCheckin
