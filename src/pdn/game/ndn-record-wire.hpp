#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "device/crash/crash-record.hpp"
#include "utils/uuid-bytes.hpp"

// The retained ESP-NOW payloads are little-endian, including on the native simulator.
enum class SavedRecordKind : uint8_t { CRASH = 1, MATCH = 2 };

struct NdnMatchRecord {
    UUIDBytes matchId;
    uint32_t hunterDrawTimeMs;
    uint32_t bountyDrawTimeMs;
    UUIDBytes hunterId;
    UUIDBytes bountyId;
    UUIDBytes hunterTeamId;
    UUIDBytes bountyTeamId;
    UUIDBytes winnerId;
    int64_t occurredAtUnixMs;
};
static_assert(sizeof(NdnMatchRecord) == 112 && offsetof(NdnMatchRecord, occurredAtUnixMs) == 104);

struct NdnCrashRecord {
    uint32_t crashNumber;
    uint32_t timestamp;
    uint8_t resetReason;
    uint32_t programCounter;
    uint32_t exceptionCause;
    char taskName[TASK_NAME_LENGTH];
    char commitHash[COMMIT_HASH_LENGTH];
} __attribute__((packed));
static_assert(sizeof(NdnCrashRecord) == 42);

/** Encodes the retained crash layout, including the original optional-field sentinels. */
inline NdnCrashRecord encodeNdnCrashRecord(const CrashRecord& record) {
    NdnCrashRecord packet{};
    packet.crashNumber = record.crashNumber;
    packet.timestamp = record.timestamp;
    packet.resetReason = record.resetReason;
    if (record.coreDumpDetails) {
        packet.programCounter = record.coreDumpDetails->programCounter;
        packet.exceptionCause = record.coreDumpDetails->exceptionCause.value_or(0xFFFF);
        std::memcpy(packet.taskName, record.coreDumpDetails->taskName, sizeof(packet.taskName));
    }
    std::memcpy(packet.commitHash, record.commitHash, sizeof(packet.commitHash));
    return packet;
}

template <size_t Size> struct NdnRecordFrame {
    uint8_t seqId;
    uint8_t kind;
    uint32_t recordNumber;
    uint8_t content[Size];
} __attribute__((packed));

using NdnMatchFrame = NdnRecordFrame<sizeof(NdnMatchRecord)>;
using NdnCrashFrame = NdnRecordFrame<sizeof(NdnCrashRecord)>;
static_assert(sizeof(NdnMatchFrame) == 118 && sizeof(NdnCrashFrame) == 48);

struct NdnSavedReceipt {
    uint8_t seqId;
    uint8_t kind;
    uint32_t recordNumber;
    uint16_t contentCrc;
    uint8_t signature[64];
} __attribute__((packed));
static_assert(sizeof(NdnSavedReceipt) == 72);
