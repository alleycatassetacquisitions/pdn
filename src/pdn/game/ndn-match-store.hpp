#pragma once

#include <algorithm>
#include <array>
#include <charconv>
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
        if (queue.newest == UINT32_MAX || queue.newest - queue.saved >= CAPACITY) {
            LOG_E("NDN_MATCH", "Match queue cannot accept another record");
            return false;
        }
        // Seal a legacy orphan before repairing its index. A new reservation
        // is not recoverable unless the exact new payload also survives.
        if (queue.newest != queue.indexed && ((!queue.hasReservation && !reserve(queue.newest)) ||
                                              !writeIndex("seq", queue.newest))) {
            return false;
        }
        const uint32_t number = queue.newest + 1;
        if (!reserve(number)) return false;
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

    /** Returns the known queue extent and optionally the receipt mark, or reports read failure. */
    bool readNewest(uint32_t& number, uint32_t* saved = nullptr) {
        Queue queue{};
        if (!readQueue(queue)) return false;
        number = queue.newest;
        if (saved != nullptr) *saved = queue.saved;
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
        return (queue.hasReservation || reserve(queue.newest)) && writeIndex("saved", number);
    }

private:
    static constexpr std::array<const char*, 2> RESERVATION_KEYS{"queue_a", "queue_b"};

    struct Queue {
        uint32_t indexed = 0;
        uint32_t newest = 0;
        uint32_t saved = 0;
        bool hasReservation = false;
    };

    bool readQueue(Queue& queue, NdnMatchRecord* head = nullptr) {
        uint32_t reserved = 0;
        if (!readReservation(reserved) || !readIndex("seq", queue.indexed) ||
            !readIndex("saved", queue.saved)) {
            return false;
        }
        queue.hasReservation = reserved != 0;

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
        if ((queue.hasReservation && queue.newest != reserved) || queue.saved > queue.newest ||
            queue.newest - queue.saved > CAPACITY) {
            LOG_E("NDN_MATCH", "Inconsistent match reservation, sequence or receipt index");
            return false;
        }
        NdnCustodyGuard::OfferReplicas replicas;
        const StorageReadResult guard =
        NdnCustodyGuard::readOffer(storage, SavedRecordKind::MATCH, replicas);
        if (guard == StorageReadResult::ERROR ||
            (guard == StorageReadResult::FOUND &&
             queue.newest < std::max(replicas.latest.number, replicas.latest.legacyNewest))) {
            LOG_E("NDN_MATCH", "Queue extent does not cover retained custody intent");
            return false;
        }
        return true;
    }

    bool readReservation(uint32_t& reserved) {
        std::string payload;
        uint32_t copies[2]{};
        for (size_t i = 0; i < RESERVATION_KEYS.size(); ++i) {
            const StorageReadResult result =
            NdnCustodyGuard::read(storage, RESERVATION_KEYS[i], payload);
            if (result == StorageReadResult::NOT_FOUND) continue;
            if (result != StorageReadResult::FOUND) {
                LOG_E("NDN_MATCH", "Cannot read match reservation");
                return false;
            }
            const char* end = payload.data() + payload.size();
            const std::from_chars_result parsed = std::from_chars(payload.data(), end, copies[i]);
            if (parsed.ec != std::errc{} || parsed.ptr != end || payload.front() == '0') {
                LOG_E("NDN_MATCH", "Invalid match reservation");
                return false;
            }
        }
        if (copies[0] != copies[1]) {
            LOG_E("NDN_MATCH", "Incomplete match reservation; recovery required");
            return false;
        }
        reserved = copies[0];
        return true;
    }

    bool reserve(uint32_t number) {
        const std::string payload = std::to_string(number);
        uint32_t verified = 0;
        if (!NdnCustodyGuard::write(storage, RESERVATION_KEYS[0], payload) ||
            !NdnCustodyGuard::write(storage, RESERVATION_KEYS[1], payload) ||
            !readReservation(verified) || verified != number) {
            LOG_E("NDN_MATCH", "Could not commit both match reservation copies");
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
