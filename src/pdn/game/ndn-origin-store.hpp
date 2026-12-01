#pragma once

#include <mbedtls/entropy.h>

#include "checkin/origin-key.hpp"
#include "device/drivers/logger.hpp"
#include "device/drivers/storage-interface.hpp"
#include "game/ndn-match-store.hpp"
#include "game/ndn-origin-object.hpp"

/** Persists each lane's offered object before the radio may see it. */
class NdnOriginStore {
public:
    /** Storage and the staffed check-in key outlive this object. */
    NdnOriginStore(StorageInterface& storage, OriginCheckin::OriginKey& key)
        : storage(storage)
        , key(key) {}

    /** Reopens a previously signed object or signs and commits the new pending head. */
    template <size_t Size>
    bool prepare(NdnOrigin::Frame<Size>& frame, SavedRecordKind kind, uint32_t number,
                 const UUIDBytes& event, const uint8_t* origin, const uint8_t (&content)[Size]) {
        const char* slot = kind == SavedRecordKind::MATCH ? "offer_match" : "offer_crash";
        const std::string persisted = storage.read(NDN_MATCH_NAMESPACE, slot, "!");
        OriginCheckin::Identity identity;
        if (!key.getIdentity(identity)) return false;
        if (persisted != "!") {
            if (!decode(persisted, reinterpret_cast<uint8_t*>(&frame) + 1, frame.SIGNED_SIZE) ||
                frame.kind != static_cast<uint8_t>(kind) || frame.getNumber() > number ||
                frame.signatureLength == 0 || frame.signatureLength > sizeof(frame.signature)) {
                LOG_E("NDN_ORIGIN", "Invalid saved offer; retaining record");
                return false;
            }
            if (frame.getNumber() == number) {
                // Never re-sign an outstanding number, even across staff configuration changes.
                return frame.context.role == NdnOrigin::RECORD_ROLE &&
                       std::memcmp(frame.context.event, event.bytes, sizeof(event.bytes)) == 0 &&
                       std::memcmp(frame.context.inventory, identity.inventoryId.data(), 16) == 0 &&
                       frame.context.labelBigEndian[0] ==
                       static_cast<uint8_t>(identity.label >> 8) &&
                       frame.context.labelBigEndian[1] == static_cast<uint8_t>(identity.label) &&
                       std::memcmp(frame.context.originMac, origin, 6) == 0 &&
                       std::memcmp(frame.content, content, Size) == 0;
            }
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
        const std::string encoded = encode(frame.canonicalBytes(), frame.SIGNED_SIZE);
        if (storage.write(NDN_MATCH_NAMESPACE, slot, encoded) != encoded.size()) {
            LOG_E("NDN_ORIGIN", "Could not commit signed offer");
            return false;
        }
        return true;
    }

private:
    static unsigned nibble(char digit) {
        if (digit >= '0' && digit <= '9') return digit - '0';
        if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
        return 16;
    }

    static bool decode(const std::string& text, uint8_t* bytes, size_t count) {
        if (text.size() != 2 * count) return false;
        for (size_t i = 0; i < count; ++i) {
            const unsigned high = nibble(text[2 * i]);
            const unsigned low = nibble(text[2 * i + 1]);
            if (high > 15 || low > 15) return false;
            bytes[i] = static_cast<uint8_t>((high << 4) | low);
        }
        return true;
    }

    static std::string encode(const uint8_t* bytes, size_t count) {
        constexpr char hex[] = "0123456789abcdef";
        std::string text(2 * count, '0');
        for (size_t i = 0; i < count; ++i) {
            text[2 * i] = hex[bytes[i] >> 4];
            text[2 * i + 1] = hex[bytes[i] & 15];
        }
        return text;
    }

    StorageInterface& storage;
    OriginCheckin::OriginKey& key;
};
