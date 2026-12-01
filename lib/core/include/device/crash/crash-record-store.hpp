#pragma once

#include <ArduinoJson.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "device/crash/crash-record.hpp"
#include "device/drivers/storage-interface.hpp"
#include "device/drivers/logger.hpp"

inline constexpr const char CRASH_LOG_NAMESPACE[] = "crashlog";

/** Local crash history in the existing JSON/NVS layout. No transport owns this store. */
class CrashRecordStore {
public:
    /** Storage must outlive this history. */
    explicit CrashRecordStore(StorageInterface& storage)
        : storage(storage) {}

    /** Last recorded crash number. */
    uint32_t getCrashSequence() const { return recoverSequence(readSequence("seq")); }

    /** Historic reporting mark, retained for diagnostics; never advanced here. */
    uint32_t getSentSequence() const { return readSequence("sentSeq"); }

    /** Writes a local crash; the sequence is a compatibility index, not a custody mark. */
    bool append(CrashRecord& record) {
        const uint32_t indexed = readSequence("seq");
        const uint32_t newest = recoverSequence(indexed);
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
        char key[12];
        formatSlotKey(key, number);
        JsonDocument document;
        if (deserializeJson(document, storage.read(CRASH_LOG_NAMESPACE, key, "")) ||
            (document["id"] | 0u) != number || number == 0) {
            return false;
        }
        output = {};
        output.crashNumber = number;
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
        return true;
    }

    /** Finds the oldest retained crash not covered by a signed NDN receipt. */
    bool readPending(uint32_t& number, CrashRecord& record) const {
        const uint32_t newest = getCrashSequence();
        const uint32_t saved = readSequence("ndnSaved");
        if (saved >= newest) return false;
        const uint32_t oldest = newest >= MAX_CRASH_ENTRIES ? newest - MAX_CRASH_ENTRIES + 1 : 1;
        for (uint32_t candidate = saved + 1 > oldest ? saved + 1 : oldest;
             candidate != 0 && candidate <= newest; ++candidate) {
            if (readRecord(candidate, record)) {
                number = candidate;
                return true;
            }
        }
        return false;
    }

    /** Persists NDN custody separately from the historic HTTP sent mark. */
    bool markNdnSaved(uint32_t number) {
        uint32_t pending = 0;
        CrashRecord record{};
        if (!readPending(pending, record) || pending != number) return false;
        const std::string value = std::to_string(number);
        if (storage.write(CRASH_LOG_NAMESPACE, "ndnSaved", value) != value.size()) {
            LOG_E("NDN_CRASH", "Crash receipt mark write failed");
            return false;
        }
        return true;
    }

private:
    uint32_t recoverSequence(uint32_t indexed) const {
        CrashRecord candidate{};
        return indexed != UINT32_MAX && readRecord(indexed + 1, candidate) ? indexed + 1 : indexed;
    }

    bool writeSequence(uint32_t number) {
        const std::string value = std::to_string(number);
        if (storage.write(CRASH_LOG_NAMESPACE, "seq", value) != value.size()) {
            LOG_E("CrashRecordStore", "Crash sequence index write failed");
            return false;
        }
        return true;
    }

    uint32_t readSequence(const char* key) const {
        const std::string value = storage.read(CRASH_LOG_NAMESPACE, key, "0");
        return static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
    }

    static void formatSlotKey(char (&key)[12], uint32_t number) {
        std::snprintf(key, sizeof(key), "rec_%u",
                      static_cast<unsigned>(number % MAX_CRASH_ENTRIES));
    }

    StorageInterface& storage;
};
