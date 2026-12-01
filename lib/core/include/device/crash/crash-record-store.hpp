#pragma once

#include <ArduinoJson.h>
#include <cstdio>
#include <cstring>

#include "device/crash/crash-record.hpp"
#include "device/drivers/storage-interface.hpp"
#include "device/drivers/logger.hpp"

inline constexpr const char CRASH_LOG_NAMESPACE[] = "crashlog";

/** Local crash history in the existing JSON/NVS layout. No transport owns this store. */
class CrashRecordStore {
public:
    /** Storage must outlive this history. */
    explicit CrashRecordStore(StorageInterface& storage,
                              const char* custodyNamespace = CRASH_LOG_NAMESPACE)
        : storage(storage)
        , custodyNamespace(custodyNamespace) {}

    /** Last recorded crash number. */
    uint32_t getCrashSequence() const {
        uint32_t newest = 0;
        return readNewest(newest) ? newest : 0;
    }

    /** Returns the crash extent separately from storage failure. */
    bool readNewest(uint32_t& number) const {
        uint32_t indexed = 0;
        uint32_t newest = 0;
        if (!readNewest(indexed, newest)) return false;
        number = newest;
        return true;
    }

    /** Historic reporting mark, retained for diagnostics; never advanced here. */
    uint32_t getSentSequence() const {
        uint32_t sent = 0;
        storage.readUInt32String(CRASH_LOG_NAMESPACE, "sentSeq", sent);
        return sent;
    }

    /** Writes a local crash; the sequence is a compatibility index, not a custody mark. */
    bool append(CrashRecord& record) {
        uint32_t indexed = 0;
        uint32_t newest = 0;
        if (!readNewest(indexed, newest)) return false;
        if (newest == UINT32_MAX) {
            LOG_E("CrashRecordStore", "Crash sequence exhausted");
            return false;
        }
        // Repair a stale index before writing another slot so there can be at most one orphan.
        if (indexed != newest && !writeSequence(newest)) return false;
        record.crashNumber = newest + 1;
        JsonDocument document;
        document["id"] = record.crashNumber;
        document["timestamp"] = record.timestamp;
        document["resetReason"] = record.resetReason;
        document["commitHash"] = record.commitHash;
        if (record.coreDumpDetails) {
            JsonObject detail = document["coreDumpDetails"].to<JsonObject>();
            detail["programCounter"] = record.coreDumpDetails->programCounter;
            if (record.coreDumpDetails->exceptionCause) {
                detail["exceptionCause"] = *record.coreDumpDetails->exceptionCause;
            }
            detail["task"] = record.coreDumpDetails->taskName;
        }
        char key[12];
        formatSlotKey(key, record.crashNumber);
        std::string payload;
        serializeJson(document, payload);
        if (storage.write(CRASH_LOG_NAMESPACE, key, payload) != payload.size()) {
            LOG_E("CrashRecordStore", "Crash payload write failed");
            return false;
        }
        writeSequence(record.crashNumber);
        return true;
    }

    /** Loads only the requested identity, not a later crash that reused the slot. */
    bool readRecord(uint32_t number, CrashRecord& output) const {
        CrashRecord stored{};
        if (readSlot(number, stored) != StorageReadResult::FOUND || stored.crashNumber != number) {
            return false;
        }
        output = stored;
        return true;
    }

    /** Finds the oldest retained crash, skipping only proven gaps within the sealed legacy extent.
     */
    bool readPending(uint32_t& number, CrashRecord& record, uint32_t protectedOffer = 0,
                     uint32_t legacyNewest = 0) const {
        uint32_t indexed = 0;
        uint32_t newest = 0;
        uint32_t saved = 0;
        if (!readNewest(indexed, newest) || !readSaved(saved) || saved >= newest ||
            protectedOffer > newest) {
            return false;
        }
        const uint32_t oldest = newest >= MAX_CRASH_ENTRIES ? newest - MAX_CRASH_ENTRIES + 1 : 1;
        uint32_t candidate = saved + 1 > oldest ? saved + 1 : oldest;
        for (;;) {
            CrashRecord stored{};
            const StorageReadResult result = readSlot(candidate, stored);
            if (result == StorageReadResult::FOUND && stored.crashNumber == candidate) {
                number = candidate;
                record = stored;
                return true;
            }
            // A missing key is not evidence of an old failed slot write: NVS
            // can erase a damaged record during the read that discovers it.
            const bool gap = candidate <= legacyNewest && candidate > MAX_CRASH_ENTRIES &&
                             result == StorageReadResult::FOUND &&
                             stored.crashNumber == candidate - MAX_CRASH_ENTRIES;
            if (!gap || candidate == protectedOffer) {
                LOG_E("NDN_CRASH", "Cannot establish the oldest pending crash");
                return false;
            }
            if (candidate == newest) return false;
            ++candidate;
        }
    }

    /** Persists NDN custody separately from the historic HTTP sent mark. */
    bool markNdnSaved(uint32_t number, uint32_t legacyNewest = 0) {
        uint32_t pending = 0;
        CrashRecord record{};
        if (!readPending(pending, record, number, legacyNewest) || pending != number) return false;
        const std::string value = std::to_string(number);
        if (storage.write(custodyNamespace, "ndnSaved", value) != value.size()) {
            LOG_E("NDN_CRASH", "Crash receipt mark write failed");
            return false;
        }
        return true;
    }

private:
    bool readNewest(uint32_t& indexed, uint32_t& newest) const {
        if (storage.readUInt32String(CRASH_LOG_NAMESPACE, "seq", indexed) ==
            StorageReadResult::ERROR) {
            LOG_E("CrashRecordStore", "Cannot read crash sequence");
            return false;
        }
        newest = indexed;
        if (indexed == UINT32_MAX) return true;

        const uint32_t next = indexed + 1;
        CrashRecord record{};
        const StorageReadResult result = readSlot(next, record);
        if (result == StorageReadResult::NOT_FOUND) return true;
        if (result == StorageReadResult::FOUND) {
            if (record.crashNumber == next) {
                newest = next;
                return true;
            }
            // A legacy write failure can leave more than one cycle of lag
            // in this slot. That establishes no orphan, not a custody gap.
            if (record.crashNumber < next && (next - record.crashNumber) % MAX_CRASH_ENTRIES == 0) {
                return true;
            }
        }
        LOG_E("CrashRecordStore", "Uncertain next crash slot");
        return false;
    }

    bool readSaved(uint32_t& saved) const {
        const StorageReadResult result =
        storage.readUInt32String(custodyNamespace, "ndnSaved", saved);
        if (result == StorageReadResult::ERROR) {
            LOG_E("NDN_CRASH", "Cannot read crash receipt mark");
            return false;
        }
        return true;
    }

    StorageReadResult readSlot(uint32_t number, CrashRecord& output) const {
        char key[12];
        formatSlotKey(key, number);
        std::string value;
        const StorageReadResult result = storage.readString(CRASH_LOG_NAMESPACE, key, value);
        if (result != StorageReadResult::FOUND) return result;
        JsonDocument document;
        if (deserializeJson(document, value) || !document["id"].is<uint32_t>() ||
            document["id"].as<uint32_t>() == 0) {
            return StorageReadResult::ERROR;
        }
        output = {};
        output.crashNumber = document["id"].as<uint32_t>();
        output.timestamp = document["timestamp"] | document["ts"] | 0u;
        output.resetReason = document["resetReason"] | document["rr"] | static_cast<uint8_t>(0);
        if (document["coreDumpDetails"].is<JsonObject>()) {
            JsonObject detail = document["coreDumpDetails"];
            CoreDumpDetails& values = output.coreDumpDetails.emplace();
            values.programCounter = detail["programCounter"] | 0u;
            if (detail["exceptionCause"].is<uint32_t>()) {
                values.exceptionCause = detail["exceptionCause"].as<uint32_t>();
            }
            std::strncpy(values.taskName, detail["task"] | "", sizeof(values.taskName) - 1);
        }
        std::strncpy(output.commitHash, document["commitHash"] | "", sizeof(output.commitHash) - 1);
        return StorageReadResult::FOUND;
    }

    bool writeSequence(uint32_t number) {
        const std::string value = std::to_string(number);
        if (storage.write(CRASH_LOG_NAMESPACE, "seq", value) != value.size()) {
            LOG_E("CrashRecordStore", "Crash sequence index write failed");
            return false;
        }
        return true;
    }

    static void formatSlotKey(char (&key)[12], uint32_t number) {
        std::snprintf(key, sizeof(key), "rec_%u",
                      static_cast<unsigned>(number % MAX_CRASH_ENTRIES));
    }

    StorageInterface& storage;
    std::string custodyNamespace;
};
