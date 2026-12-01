#pragma once

#include <mbedtls/entropy.h>
#include <mbedtls/sha256.h>

#include <algorithm>

#include "checkin/origin-key.hpp"
#include "device/drivers/logger.hpp"
#include "device/drivers/storage-interface.hpp"
#include "game/ndn-custody-guard.hpp"
#include "game/ndn-origin-object.hpp"

/** Persists each lane's offered object before the radio may see it. */
class NdnOriginStore {
public:
    /** Storage and the staffed check-in key outlive this object. */
    NdnOriginStore(StorageInterface& storage, OriginCheckin::OriginKey& key)
        : storage(storage)
        , key(key) {}

    /** Validates a pending offer and seals the pre-guard extent before admitting new heads. */
    bool initializeLane(SavedRecordKind kind, uint32_t legacyNewest, uint32_t savedMatch = 0) {
        NdnCustodyGuard::OfferReplicas replicas;
        const StorageReadResult result = NdnCustodyGuard::readOffer(storage, kind, replicas);
        if (result == StorageReadResult::ERROR) return false;
        if (result == StorageReadResult::FOUND) {
            if (kind == SavedRecordKind::MATCH) {
                if (!validateMatchOffer(replicas.latest, legacyNewest, savedMatch)) return false;
            } else if (replicas.latest.number < replicas.latest.legacyNewest) {
                uint32_t witness = 0;
                uint32_t artifact = 0;
                if (!readLegacyNumber(kind, witness) || !readArtifactNumber(kind, artifact) ||
                    !validateLegacyOffer(replicas.latest, witness, artifact)) {
                    return false;
                }
            }
            return replicas.committed() || replicas.latest.number != 0 ||
                   NdnCustodyGuard::writeOffer(storage, kind, replicas, replicas.latest);
        }
        uint32_t legacy = 0;
        uint32_t artifact = 0;
        if (!readLegacyNumber(kind, legacy) || !readArtifactNumber(kind, artifact)) return false;
        if (legacy != 0 || artifact != 0) {
            LOG_E("NDN_ORIGIN", "Legacy offer lacks an exact intent; recovery required");
            return false;
        }
        if (kind == SavedRecordKind::MATCH && savedMatch < legacyNewest) {
            LOG_E("NDN_ORIGIN", "Cannot establish exact legacy match head; recovery required");
            return false;
        }
        NdnCustodyGuard::Intent initial;
        initial.legacyNewest = legacyNewest;
        if (initial.legacyNewest == 0) {
            std::string legacyRoute;
            const StorageReadResult route =
            storage.readString(NDN_MATCH_NAMESPACE, "route_v1", legacyRoute);
            const StorageReadResult witness =
            storage.readString(NDN_MATCH_NAMESPACE, "route_set", legacyRoute);
            if (route != StorageReadResult::NOT_FOUND || witness != StorageReadResult::NOT_FOUND) {
                // With prior routing evidence, an empty old lane may be a
                // lost page, not a fresh counter. Do not assign a new identity.
                LOG_E("NDN_ORIGIN", "Cannot establish empty legacy lane; recovery required");
                return false;
            }
        }
        return NdnCustodyGuard::writeOffer(storage, kind, replicas, initial);
    }

    /** Read-only admission check for a sealed match lane. */
    bool canResumeMatch(uint32_t newest, uint32_t saved) {
        NdnCustodyGuard::OfferReplicas replicas;
        if (NdnCustodyGuard::readOffer(storage, SavedRecordKind::MATCH, replicas) !=
            StorageReadResult::FOUND ||
            (!replicas.committed() && replicas.latest.number == 0)) {
            LOG_E("NDN_ORIGIN", "Match offer guard is not ready");
            return false;
        }
        return validateMatchOffer(replicas.latest, newest, saved);
    }

    /** Reads the latest crash offer and the sealed extent of the pre-guard crash ring. */
    bool readCrashPendingBounds(uint32_t& protectedOffer, uint32_t& legacyNewest) {
        NdnCustodyGuard::OfferReplicas replicas;
        uint32_t legacy = 0;
        if (NdnCustodyGuard::readOffer(storage, SavedRecordKind::CRASH, replicas) !=
            StorageReadResult::FOUND ||
            !readLegacyNumber(SavedRecordKind::CRASH, legacy)) {
            LOG_E("NDN_ORIGIN", "Cannot establish crash custody bounds");
            return false;
        }
        protectedOffer = std::max(legacy, replicas.latest.number);
        legacyNewest = replicas.latest.legacyNewest;
        return true;
    }

    /** Revalidates both durable intent copies and the exact on-air bytes, without signing. */
    bool hasCommittedOffer(SavedRecordKind kind, uint32_t number,
                           const uint8_t (&signedDigest)[32]) {
        NdnCustodyGuard::OfferReplicas replicas;
        if (number == 0 ||
            NdnCustodyGuard::readOffer(storage, kind, replicas) != StorageReadResult::FOUND ||
            !replicas.committed() || replicas.latest.number != number ||
            std::memcmp(replicas.latest.digest.data(), signedDigest, sizeof(signedDigest)) != 0) {
            LOG_E("NDN_ORIGIN", "Receipt has no matching committed intent");
            return false;
        }
        if (kind == SavedRecordKind::MATCH) {
            return hasSignedDigest<NdnOrigin::MatchFrame>(kind, number, signedDigest);
        }
        return hasSignedDigest<NdnOrigin::CrashFrame>(kind, number, signedDigest);
    }

    /** Reopens an exact signed offer or commits a new offer for a proven new head. */
    template <size_t Size>
    bool prepare(NdnOrigin::Frame<Size>& frame, SavedRecordKind kind, uint32_t number,
                 const UUIDBytes& event, const uint8_t* origin, const uint8_t (&content)[Size]) {
        NdnCustodyGuard::OfferReplicas replicas;
        uint32_t legacy = 0;
        if (number == 0 ||
            NdnCustodyGuard::readOffer(storage, kind, replicas) != StorageReadResult::FOUND ||
            number < replicas.latest.number || !readLegacyNumber(kind, legacy) || legacy > number) {
            LOG_E("NDN_ORIGIN", "Uncertain offer intent; retaining record");
            return false;
        }
        std::string persisted;
        const StorageReadResult result =
        storage.readString(NDN_MATCH_NAMESPACE, offerSlot(kind), persisted);
        if (result == StorageReadResult::ERROR) {
            LOG_E("NDN_ORIGIN", "Cannot read saved offer; retaining record");
            return false;
        }
        OriginCheckin::Identity identity;
        if (!key.getIdentity(identity)) return false;
        if (result == StorageReadResult::FOUND) {
            if (!decodeOffer(persisted, kind, frame) || frame.getNumber() < legacy ||
                frame.getNumber() < replicas.latest.number || frame.getNumber() > number) {
                LOG_E("NDN_ORIGIN", "Invalid saved offer; retaining record");
                return false;
            }
            if (frame.getNumber() == number) {
                // Never re-sign an outstanding number, even across staff configuration changes.
                const bool sameContext =
                std::memcmp(frame.context.event, event.bytes, sizeof(event.bytes)) == 0 &&
                std::memcmp(frame.context.inventory, identity.inventoryId.data(), 16) == 0 &&
                frame.context.labelBigEndian[0] == static_cast<uint8_t>(identity.label >> 8) &&
                frame.context.labelBigEndian[1] == static_cast<uint8_t>(identity.label) &&
                std::memcmp(frame.context.originMac, origin, 6) == 0 &&
                std::memcmp(frame.content, content, Size) == 0;
                if (!sameContext) {
                    LOG_E("NDN_ORIGIN", "Saved offer does not match pending context");
                    return false;
                }
                if (number <= replicas.latest.legacyNewest && replicas.latest.number < number) {
                    LOG_E("NDN_ORIGIN", "Legacy offer lacks an exact intent; recovery required");
                    return false;
                }
                return commitIntent(frame, kind, legacy, replicas);
            }
        }
        if (!replicas.committed() || number <= replicas.latest.legacyNewest ||
            replicas.latest.number == number || legacy == number) {
            LOG_E("NDN_ORIGIN", "Missing or ambiguous signed offer; retaining record");
            return false;
        }
        frame = {};
        frame.kind = static_cast<uint8_t>(kind);
        frame.setNumber(number);
        frame.context.role = NdnOrigin::RECORD_ROLE;
        std::memcpy(frame.context.event, event.bytes, sizeof(event.bytes));
        std::memcpy(frame.context.inventory, identity.inventoryId.data(), 16);
        frame.context.labelBigEndian[0] = static_cast<uint8_t>(identity.label >> 8);
        frame.context.labelBigEndian[1] = static_cast<uint8_t>(identity.label);
        std::memcpy(frame.context.originMac, origin, 6);
        std::memcpy(frame.content, content, Size);
        mbedtls_entropy_context entropy;
        mbedtls_entropy_init(&entropy);
        const int random =
        mbedtls_entropy_func(&entropy, frame.context.nonce, sizeof(frame.context.nonce));
        mbedtls_entropy_free(&entropy);
        OriginCheckin::Signature signature;
        if (random != 0 ||
            !key.signRecord(frame.canonicalBytes(), frame.CANONICAL_SIZE, signature) ||
            signature.length == 0 || signature.length > sizeof(frame.signature)) {
            LOG_E("NDN_ORIGIN", "Could not sign record; keeping it pending");
            return false;
        }
        frame.signatureLength = static_cast<uint8_t>(signature.length);
        std::memcpy(frame.signature, signature.der.data(), signature.length);
        std::string encoded;
        encoded.reserve(2 * frame.SIGNED_SIZE);
        NdnCustodyGuard::appendHex(encoded, frame.canonicalBytes(), frame.SIGNED_SIZE);
        if (storage.write(NDN_MATCH_NAMESPACE, offerSlot(kind), encoded) != encoded.size()) {
            LOG_E("NDN_ORIGIN", "Could not commit signed offer bytes");
            return false;
        }
        return commitIntent(frame, kind, legacy, replicas);
    }

private:
    static const char* offerSlot(SavedRecordKind kind) {
        return kind == SavedRecordKind::MATCH ? "offer_match" : "offer_crash";
    }

    static const char* legacyIndex(SavedRecordKind kind) {
        return kind == SavedRecordKind::MATCH ? "offer_m_seq" : "offer_c_seq";
    }

    bool readLegacyNumber(SavedRecordKind kind, uint32_t& number) {
        const StorageReadResult result =
        storage.readUInt32String(NDN_MATCH_NAMESPACE, legacyIndex(kind), number);
        return result == StorageReadResult::NOT_FOUND ||
               (result == StorageReadResult::FOUND && number != 0);
    }

    bool validateMatchOffer(const NdnCustodyGuard::Intent& intent, uint32_t newest,
                            uint32_t saved) {
        constexpr SavedRecordKind KIND = SavedRecordKind::MATCH;
        if (saved < intent.legacyNewest && intent.number <= saved) {
            LOG_E("NDN_ORIGIN", "Cannot establish exact legacy match head; recovery required");
            return false;
        }
        uint32_t witness = 0;
        uint32_t artifact = 0;
        if (!readLegacyNumber(KIND, witness)) return false;
        if (intent.number > saved) {
            if (!hasSignedDigest<NdnOrigin::MatchFrame>(KIND, intent.number,
                                                        intent.digest.data())) {
                LOG_E("NDN_ORIGIN", "Pending match is missing its exact signed artifact");
                return false;
            }
            artifact = intent.number;
        } else if (!readArtifactNumber(KIND, artifact)) {
            return false;
        }
        if (!validateLegacyOffer(intent, witness, artifact)) return false;
        if ((witness > saved && witness != artifact) || witness > newest || artifact > newest ||
            (artifact > saved && artifact - saved != 1)) {
            LOG_E("NDN_ORIGIN", "Retained offer does not fit the pending match head");
            return false;
        }
        return true;
    }

    static bool validateLegacyOffer(const NdnCustodyGuard::Intent& intent, uint32_t witness,
                                    uint32_t artifact) {
        if ((witness > intent.number && witness <= intent.legacyNewest) ||
            (artifact > intent.number && artifact <= intent.legacyNewest)) {
            LOG_E("NDN_ORIGIN", "Legacy offer lacks an exact intent; recovery required");
            return false;
        }
        return true;
    }

    bool readArtifactNumber(SavedRecordKind kind, uint32_t& number) {
        std::string persisted;
        const StorageReadResult result =
        storage.readString(NDN_MATCH_NAMESPACE, offerSlot(kind), persisted);
        if (result == StorageReadResult::NOT_FOUND) return true;
        if (result == StorageReadResult::FOUND) {
            if (kind == SavedRecordKind::MATCH) {
                NdnOrigin::MatchFrame frame{};
                if (decodeOffer(persisted, kind, frame)) {
                    number = frame.getNumber();
                    return true;
                }
            } else {
                NdnOrigin::CrashFrame frame{};
                if (decodeOffer(persisted, kind, frame)) {
                    number = frame.getNumber();
                    return true;
                }
            }
        }
        LOG_E("NDN_ORIGIN", "Cannot read retained offer artifact");
        return false;
    }

    template <class Frame>
    static bool decodeOffer(std::string_view text, SavedRecordKind kind, Frame& frame) {
        return NdnCustodyGuard::decodeHex(text, reinterpret_cast<uint8_t*>(&frame) + 1,
                                          frame.SIGNED_SIZE) &&
               frame.kind == static_cast<uint8_t>(kind) && frame.getNumber() != 0 &&
               frame.context.role == NdnOrigin::RECORD_ROLE && frame.signatureLength != 0 &&
               frame.signatureLength <= sizeof(frame.signature);
    }

    template <class Frame>
    bool hasSignedDigest(SavedRecordKind kind, uint32_t number, const uint8_t* digest) {
        std::string persisted;
        Frame frame{};
        uint8_t actual[32];
        return storage.readString(NDN_MATCH_NAMESPACE, offerSlot(kind), persisted) ==
               StorageReadResult::FOUND &&
               decodeOffer(persisted, kind, frame) && frame.getNumber() == number &&
               mbedtls_sha256(frame.canonicalBytes(), frame.SIGNED_SIZE, actual, 0) == 0 &&
               std::memcmp(actual, digest, sizeof(actual)) == 0;
    }

    template <class Frame>
    bool commitIntent(const Frame& frame, SavedRecordKind kind, uint32_t legacy,
                      const NdnCustodyGuard::OfferReplicas& replicas) {
        NdnCustodyGuard::Intent intent;
        intent.legacyNewest = replicas.latest.legacyNewest;
        intent.number = frame.getNumber();
        if (mbedtls_sha256(frame.canonicalBytes(), frame.SIGNED_SIZE, intent.digest.data(), 0) !=
            0 ||
            (replicas.latest.number == intent.number && !(replicas.latest == intent))) {
            LOG_E("NDN_ORIGIN", "Signed offer does not match committed intent");
            return false;
        }
        if (replicas.committed() && replicas.latest == intent) return true;

        // Keep the old index readable by older firmware. The radio is gated
        // on both new copies, which cannot reside on the same NVS page.
        const std::string sequence = std::to_string(intent.number);
        if ((legacy != intent.number &&
             storage.write(NDN_MATCH_NAMESPACE, legacyIndex(kind), sequence) != sequence.size()) ||
            !NdnCustodyGuard::writeOffer(storage, kind, replicas, intent)) {
            LOG_E("NDN_ORIGIN", "Could not commit signed offer intent");
            return false;
        }
        return hasSignedDigest<Frame>(kind, intent.number, intent.digest.data());
    }

    StorageInterface& storage;
    OriginCheckin::OriginKey& key;
};
