#include "device/crash/crash-logger.hpp"

#include <esp_app_desc.h>
#include <esp_attr.h>
#include <esp_core_dump.h>
#include <esp_partition.h>
#include <esp_timer.h>

#ifndef FIRMWARE_COMMIT_HASH
#define FIRMWARE_COMMIT_HASH "unknown"
#endif

namespace {

// Flash can retain a dump across more boots than RTC memory retains uptime.
// Only a boot that proved the partition empty can vouch for the next dump.
struct CrashedBoot {
    uint32_t uptimeMarker;
    uint32_t uptimeMs;
    uint32_t emptyCoreDumpMarker;
};
constexpr uint32_t CRASHED_BOOT_UPTIME_MARKER = 0x55505449;
constexpr uint32_t EMPTY_CORE_DUMP_MARKER = 0x4543444D;
RTC_NOINIT_ATTR CrashedBoot crashedBoot;
bool previousBootHadEmptyCoreDump = false;

// IDF's COREDUMP_INVALID_CAUSE_VALUE, which espcoredump does not export.
constexpr uint32_t CORE_DUMP_INVALID_CAUSE = 0xFFFF;

bool isCoreDumpPartitionEmpty() {
    const esp_partition_t* partition =
    esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, nullptr);
    // IDF stores the dump length in the first word; an all-ones length denotes an empty partition.
    uint32_t imageSize = 0;
    return partition != nullptr &&
           esp_partition_read(partition, 0, &imageSize, sizeof(imageSize)) == ESP_OK &&
           imageSize == UINT32_MAX;
}

bool isFaultReset(esp_reset_reason_t reason) {
    switch (reason) {
        case ESP_RST_PANIC:
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT:
        case ESP_RST_BROWNOUT:
        case ESP_RST_CPU_LOCKUP: return true;
        default: return false;
    }
}

}  // namespace

uint32_t CrashLogger::takeCrashedBootUptime() {
    const uint32_t uptimeMs =
    crashedBoot.uptimeMarker == CRASHED_BOOT_UPTIME_MARKER ? crashedBoot.uptimeMs : 0;
    previousBootHadEmptyCoreDump = crashedBoot.emptyCoreDumpMarker == EMPTY_CORE_DUMP_MARKER;
    crashedBoot.uptimeMarker = 0;
    crashedBoot.emptyCoreDumpMarker = 0;
    return uptimeMs;
}

void CrashLogger::noteUptime() {
    crashedBoot.uptimeMs = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    crashedBoot.uptimeMarker = CRASHED_BOOT_UPTIME_MARKER;
}

void CrashLogger::capture(uint32_t crashedBootUptimeMs) {
    if (hasCaptured) return;
    hasCaptured = true;

    const esp_reset_reason_t reason = esp_reset_reason();
    esp_core_dump_summary_t summary{};
    const bool hasCoreDumpSummary = esp_core_dump_get_summary(&summary) == ESP_OK;
    if (!hasCoreDumpSummary && isCoreDumpPartitionEmpty()) {
        crashedBoot.emptyCoreDumpMarker = EMPTY_CORE_DUMP_MARKER;
    }
    if (!hasCoreDumpSummary && !isFaultReset(reason)) {
        LOG_I(CRASH_LOG_TAG, "Reset reason %u (%s) — not recording crash",
              static_cast<unsigned>(reason), resetReasonName(static_cast<uint8_t>(reason)));
        return;
    }

    CrashRecord record{};
    // A panic can report SW_RESET. Neither a cold boot nor a boot after a retained
    // dump proves that the current reset reason and uptime belong to the dump.
    const bool resetMatchesRecord =
    !hasCoreDumpSummary ||
    (previousBootHadEmptyCoreDump &&
     (reason == ESP_RST_SW || (isFaultReset(reason) && reason != ESP_RST_BROWNOUT)));
    record.resetReason = static_cast<uint8_t>(resetMatchesRecord ? reason : ESP_RST_UNKNOWN);
    record.timestamp = resetMatchesRecord ? crashedBootUptimeMs : 0;

    // Placeholder PC/cause values can come from a dump that lacked the crashed task or a usable
    // stack.
    if (hasCoreDumpSummary && summary.exc_task[0] != '\0' &&
        summary.ex_info.exc_cause != CORE_DUMP_INVALID_CAUSE) {
        CoreDumpDetails& details = record.coreDumpDetails.emplace();
        details.programCounter = summary.exc_pc;
        // A task watchdog saves an interrupt frame, which does not initialize its exception cause.
        if (resetMatchesRecord && reason != ESP_RST_TASK_WDT) {
            details.exceptionCause = summary.ex_info.exc_cause;
        }
        strncpy(details.taskName, summary.exc_task, TASK_NAME_LENGTH - 1);
        details.taskName[TASK_NAME_LENGTH - 1] = '\0';
    }

    // A dump can survive an OTA (including rollback), so don't label it with an unrelated build.
    if (!hasCoreDumpSummary || memcmp(summary.app_elf_sha256, esp_app_get_elf_sha256_str(),
                                      sizeof(summary.app_elf_sha256) - 1) == 0) {
        strncpy(record.commitHash, FIRMWARE_COMMIT_HASH, COMMIT_HASH_LENGTH - 1);
        record.commitHash[COMMIT_HASH_LENGTH - 1] = '\0';
    }

    if (!crashRecordStore.append(record)) {
        LOG_E(CRASH_LOG_TAG, "Crash record not committed; keeping any core dump");
        return;
    }
    LOG_I(CRASH_LOG_TAG, "Captured crash #%lu: reason=%u %s commit=%s",
          static_cast<unsigned long>(record.crashNumber), record.resetReason,
          describeCoreDump(record.coreDumpDetails).c_str(),
          record.commitHash[0] != '\0' ? record.commitHash : "unknown");
    if (hasCoreDumpSummary) {
        if (esp_core_dump_image_erase() == ESP_OK) {
            crashedBoot.emptyCoreDumpMarker = EMPTY_CORE_DUMP_MARKER;
            LOG_I(CRASH_LOG_TAG, "Erased core dump partition after capture");
        } else {
            LOG_W(CRASH_LOG_TAG, "Core dump summary was read but erase failed");
        }
    }
}
