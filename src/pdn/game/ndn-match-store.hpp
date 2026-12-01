#pragma once

#include <algorithm>
#include <cstdio>

#include "device/drivers/logger.hpp"
#include "device/drivers/storage-interface.hpp"
#include "game/ndn-custody-guard.hpp"

/** An independent queue for representable matches; never modifies the legacy queue. */
class NdnMatchStore {
public:
    static constexpr uint32_t CAPACITY = 32;

    /** Storage must outlive the queue. */
    explicit NdnMatchStore(StorageInterface& storage)
        : storage(storage) {}

    /** Persists without overwriting an unconfirmed record. */
    bool append(const NdnMatchRecord& record) {
        Queue queue{};
        if (!readQueue(queue)) return false;
        NdnCustodyGuard::OfferReplicas replicas;
        const StorageReadResult guard =
        NdnCustodyGuard::readOffer(storage, SavedRecordKind::MATCH, replicas);
        if (guard == StorageReadResult::ERROR ||
            (guard == StorageReadResult::FOUND &&
             queue.newest < std::max(replicas.latest.number, replicas.latest.legacyNewest))) {
            LOG_E("NDN_MATCH", "Cannot append behind retained custody intent");
            return false;
        }
        if (queue.newest == UINT32_MAX || queue.newest - queue.saved >= CAPACITY) {
            LOG_E("NDN_MATCH", "Match queue cannot accept another record");
            return false;
        }
        if (queue.newest != queue.indexed && !writeIndex("seq", queue.newest)) return false;
        const uint32_t number = queue.newest + 1;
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

    /** Returns the known queue extent, distinguishing recovery failure from an empty queue. */
    bool readNewest(uint32_t& number) {
        Queue queue{};
        if (!readQueue(queue)) return false;
        number = queue.newest;
        return true;
    }

    /** Only the oldest unconfirmed record may be offered or confirmed. */
    bool readPending(uint32_t& number, NdnMatchRecord& record) {
        Queue queue{};
        NdnMatchRecord pending{};
        if (!readQueue(queue, &pending) || queue.saved == queue.newest) return false;
        number = queue.saved + 1;
        record = pending;
        return true;
    }

    /** Commits a receipt-confirmed head; a failed write leaves the slot unavailable for reuse. */
    bool markSaved(uint32_t number) {
        Queue queue{};
        if (!readQueue(queue) || queue.saved == queue.newest || number != queue.saved + 1) {
            return false;
        }
        return writeIndex("saved", number);
    }

private:
    struct Queue {
        uint32_t indexed = 0;
        uint32_t newest = 0;
        uint32_t saved = 0;
    };

    bool readQueue(Queue& queue, NdnMatchRecord* head = nullptr) {
        if (!readIndex("seq", queue.indexed) || !readIndex("saved", queue.saved)) return false;

        queue.newest = queue.indexed;
        const uint32_t orphan = queue.indexed == UINT32_MAX ? 0 : queue.indexed + 1;
        std::string encoded;
        // A payload may commit before its index, but a second append must first
        // repair that index. Validate every slot against this one-orphan layout
        // rather than treating an unreadable or future slot as free.
        for (uint32_t slot = 1; slot <= CAPACITY; ++slot) {
            const uint32_t expected =
            queue.indexed < slot ? 0 : queue.indexed - (queue.indexed - slot) % CAPACITY;
            char key[10];
            slotKey(key, slot);
            const StorageReadResult result = storage.readString(NDN_MATCH_NAMESPACE, key, encoded);
            if (result == StorageReadResult::NOT_FOUND && expected <= queue.saved) continue;

            uint32_t number = 0;
            if (result != StorageReadResult::FOUND ||
                !decodeEntry(encoded, number, queue.saved, head) || number == 0 ||
                (number - 1) % CAPACITY != slot - 1 || (number != expected && number != orphan)) {
                LOG_E("NDN_MATCH", "Uncertain match slot %s", key);
                return false;
            }
            if (number == orphan) queue.newest = orphan;
        }
        if (queue.saved > queue.newest || queue.newest - queue.saved > CAPACITY) {
            LOG_E("NDN_MATCH", "Inconsistent match sequence and receipt index");
            return false;
        }
        return true;
    }

    static void slotKey(char (&key)[10], uint32_t number) {
        std::snprintf(key, sizeof(key), "m_%u", static_cast<unsigned>((number - 1) % CAPACITY));
    }

    static bool decodeEntry(const std::string& encoded, uint32_t& number, uint32_t saved,
                            NdnMatchRecord* head) {
        uint8_t bytes[sizeof(number) + sizeof(NdnMatchRecord)];
        if (encoded.size() != 2 * sizeof(bytes)) return false;
        for (size_t i = 0; i < sizeof(bytes); ++i) {
            const unsigned high = hexDigit(encoded[2 * i]);
            const unsigned low = hexDigit(encoded[2 * i + 1]);
            if (high > 15 || low > 15) return false;
            bytes[i] = static_cast<uint8_t>(high * 16 + low);
        }
        std::memcpy(&number, bytes, sizeof(number));
        if (head != nullptr && saved != UINT32_MAX && number == saved + 1) {
            std::memcpy(head, bytes + sizeof(number), sizeof(*head));
        }
        return true;
    }

    static unsigned hexDigit(char digit) {
        if (digit >= '0' && digit <= '9') return digit - '0';
        if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
        return 16;
    }

    bool readIndex(const char* key, uint32_t& number) {
        const StorageReadResult result = storage.readUInt32String(NDN_MATCH_NAMESPACE, key, number);
        if (result == StorageReadResult::ERROR ||
            (result == StorageReadResult::FOUND && number == 0)) {
            LOG_E("NDN_MATCH", "Invalid match index: %s", key);
            return false;
        }
        return true;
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
