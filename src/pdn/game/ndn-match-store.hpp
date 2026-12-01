#pragma once

#include <cstdio>
#include <cstdlib>

#include "device/drivers/logger.hpp"
#include "device/drivers/storage-interface.hpp"
#include "game/ndn-record-wire.hpp"

inline constexpr char NDN_MATCH_NAMESPACE[] = "ndn_matches";

/** An independent queue for representable matches; never modifies the legacy queue. */
class NdnMatchStore {
public:
    static constexpr uint32_t CAPACITY = 32;

    /** Storage must outlive the queue. */
    explicit NdnMatchStore(StorageInterface& storage)
        : storage(storage) {}

    /** Persists without overwriting an unconfirmed record. */
    bool append(const NdnMatchRecord& record) {
        const uint32_t indexed = readIndex("seq");
        const uint32_t newest = recoverSequence(indexed);
        const uint32_t saved = readIndex("saved");
        if (saved > newest || newest == UINT32_MAX || newest - saved >= CAPACITY) {
            LOG_E("NDN_MATCH", "Match queue cannot accept another record");
            return false;
        }
        if (newest != indexed && !writeIndex("seq", newest)) return false;
        const uint32_t number = newest + 1;
        uint8_t bytes[sizeof(number) + sizeof(record)];
        std::memcpy(bytes, &number, sizeof(number));
        std::memcpy(bytes + sizeof(number), &record, sizeof(record));
        std::string value(2 * sizeof(bytes), '0');
        constexpr char DIGITS[] = "0123456789abcdef";
        for (size_t i = 0; i < sizeof(bytes); ++i) {
            value[2 * i] = DIGITS[bytes[i] >> 4];
            value[2 * i + 1] = DIGITS[bytes[i] & 15];
        }
        char key[10];
        slotKey(key, number);
        if (storage.write(NDN_MATCH_NAMESPACE, key, value) != value.size()) {
            LOG_E("NDN_MATCH", "Match payload write failed");
            return false;
        }
        writeIndex("seq", number);
        return true;
    }

    /** Only the oldest unconfirmed record may be offered or confirmed. */
    bool readPending(uint32_t& number, NdnMatchRecord& record) {
        const uint32_t saved = readIndex("saved");
        if (saved >= recoverSequence(readIndex("seq"))) return false;
        return readEntry(saved + 1, record) ? (number = saved + 1, true) : false;
    }

    /** Commits a receipt-confirmed head; a failed write leaves the slot unavailable for reuse. */
    bool markSaved(uint32_t number) {
        const uint32_t saved = readIndex("saved");
        return saved != UINT32_MAX && number == saved + 1 &&
               number <= recoverSequence(readIndex("seq")) && writeIndex("saved", number);
    }

private:
    uint32_t recoverSequence(uint32_t indexed) {
        NdnMatchRecord candidate{};
        return indexed != UINT32_MAX && readEntry(indexed + 1, candidate) ? indexed + 1 : indexed;
    }

    static void slotKey(char (&key)[10], uint32_t number) {
        std::snprintf(key, sizeof(key), "m_%u", static_cast<unsigned>((number - 1) % CAPACITY));
    }

    bool readEntry(uint32_t number, NdnMatchRecord& record) {
        char key[10];
        slotKey(key, number);
        const std::string encoded = storage.read(NDN_MATCH_NAMESPACE, key, "");
        if (encoded.size() != 2 * (sizeof(number) + sizeof(record))) return false;
        uint8_t bytes[sizeof(number) + sizeof(record)];
        for (size_t i = 0; i < sizeof(bytes); ++i) {
            const unsigned high = hexDigit(encoded[2 * i]);
            const unsigned low = hexDigit(encoded[2 * i + 1]);
            if (high > 15 || low > 15) return false;
            bytes[i] = static_cast<uint8_t>(high * 16 + low);
        }
        uint32_t storedNumber;
        std::memcpy(&storedNumber, bytes, sizeof(storedNumber));
        if (storedNumber != number) return false;
        std::memcpy(&record, bytes + sizeof(storedNumber), sizeof(record));
        return true;
    }

    static unsigned hexDigit(char digit) {
        if (digit >= '0' && digit <= '9') return digit - '0';
        if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
        return 16;
    }

    uint32_t readIndex(const char* key) {
        const std::string value = storage.read(NDN_MATCH_NAMESPACE, key, "0");
        return static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
    }

    bool writeIndex(const char* key, uint32_t number) {
        const std::string value = std::to_string(number);
        if (storage.write(NDN_MATCH_NAMESPACE, key, value) != value.size()) {
            LOG_E("NDN_MATCH", "Match index write failed: %s", key);
            return false;
        }
        return true;
    }

    StorageInterface& storage;
};
