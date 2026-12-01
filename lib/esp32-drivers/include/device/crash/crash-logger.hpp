#pragma once

#include <string>
#include <optional>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <strings.h>
#include <cstdlib>
#include <cstdarg>
#include <esp_system.h>
#include <esp_core_dump.h>
#include <driver/usb_serial_jtag.h>
#include "device/crash/crash-record-store.hpp"
#include "device/drivers/logger.hpp"

#ifndef FIRMWARE_COMMIT_HASH
#define FIRMWARE_COMMIT_HASH "unknown"
#endif

/** USB serial command (line-terminated) to dump the crash log via flushToSerial(). */
inline constexpr const char CRASH_LOG_SERIAL_COMMAND[] = "CRASHLOG";

/** Captures abnormal resets into local flash and exposes them over USB. */
class CrashLogger {
public:
    /** Storage must outlive the logger. */
    explicit CrashLogger(StorageInterface& storage) : crashRecordStore(storage) {}

    /** Call first in setup(): returns the uptime the last boot noted, and clears it. */
    static uint32_t takeCrashedBootUptime();

    /** Call every loop() pass. */
    static void noteUptime();

    /**
     * Records the last reset if it was not a clean one. Runs once; safe to
     * call before the radio exists, since it only touches storage.
     * `crashedBootUptimeMs` comes from takeCrashedBootUptime().
     */
    void capture(uint32_t crashedBootUptimeMs) {
        if (hasCaptured) return;
        hasCaptured = true;

        esp_reset_reason_t reason = esp_reset_reason();

        bool hadCoreDumpSummary = false;
        esp_core_dump_summary_t summary{};
        if (esp_core_dump_get_summary(&summary) == ESP_OK) {
            hadCoreDumpSummary = true;
        }

        if (!shouldCaptureReset(reason, hadCoreDumpSummary)) {
            LOG_I(CRASH_LOG_TAG, "Reset reason %u (%s) — not recording crash",
                  static_cast<unsigned>(reason), resetReasonName(static_cast<uint8_t>(reason)));
            return;
        }

        CrashRecord rec{};
        rec.resetReason = static_cast<uint8_t>(reason);
        rec.timestamp = crashedBootUptimeMs;

        // A summary can hold placeholders: no task when the dump stopped before the
        // note pointing at the crashed task or skipped that task's TCB, and a fake PC
        // with an invalid cause when the crashed task's stack was unusable.
        if (hadCoreDumpSummary && summary.exc_task[0] != '\0' &&
            summary.ex_info.exc_cause != CORE_DUMP_INVALID_CAUSE) {
            CoreDumpDetails& details = rec.coreDumpDetails.emplace();
            details.programCounter = summary.exc_pc;
            // A task watchdog panic hands the core dump the running task's interrupt
            // frame, and interrupt entry never stores an exception cause in it.
            if (reason != ESP_RST_TASK_WDT) {
                details.exceptionCause = summary.ex_info.exc_cause;
            }
            strncpy(details.taskName, summary.exc_task, TASK_NAME_LENGTH - 1);
            details.taskName[TASK_NAME_LENGTH - 1] = '\0';
        }

        copyBuildCommitHash(rec.commitHash);

        if (!crashRecordStore.append(rec)) {
            LOG_E(CRASH_LOG_TAG, "Crash record not committed; keeping any core dump");
            return;
        }
        LOG_I(CRASH_LOG_TAG, "Captured crash #%lu: reason=%u %s commit=%s",
              static_cast<unsigned long>(rec.crashNumber), rec.resetReason, describeCoreDump(rec.coreDumpDetails).c_str(),
              rec.commitHash);

        eraseCoreDumpAfterCapture(hadCoreDumpSummary);
    }

    /** Dumps every stored record to the USB monitor, for a device on a bench. */
    void flushToSerial() const {
        const uint32_t crashSeq = crashRecordStore.getCrashSequence();
        const uint32_t sentSeq = crashRecordStore.getSentSequence();

        usbMonitorWrite("\n=== CRASH LOG ===\n");

        if (crashSeq == 0) {
            usbMonitorWrite("No crash records stored.\n=================\n\n");
            return;
        }

        usbMonitorPrintf("Device crash count: %lu (%lu beyond historical sent mark)\n",
                         static_cast<unsigned long>(crashSeq),
                         static_cast<unsigned long>(sentSeq < crashSeq ? crashSeq - sentSeq : 0));

        const uint32_t firstToShow = crashSeq > MAX_CRASH_ENTRIES
            ? crashSeq - MAX_CRASH_ENTRIES + 1
            : 1;

        for (uint32_t n = firstToShow; n != 0 && n <= crashSeq; n++) {
            CrashRecord rec{};
            if (!crashRecordStore.readRecord(n, rec)) {
                usbMonitorPrintf("[#%lu] <not retained in ring buffer>\n", static_cast<unsigned long>(n));
                continue;
            }

            const char* status = n <= sentSeq ? "historical" : "local";

            usbMonitorPrintf("[#%lu][%s] reason=%-2u %-12s | ts=%ums | %s | commit=%s\n",
                             static_cast<unsigned long>(rec.crashNumber),
                             status,
                             rec.resetReason,
                             resetReasonName(rec.resetReason),
                             rec.timestamp,
                             describeCoreDump(rec.coreDumpDetails).c_str(),
                             rec.commitHash[0] != '\0' ? rec.commitHash : "unknown");
        }

        usbMonitorWrite("=================\n\n");
    }

    /**
     * Poll the USB Serial/JTAG port for CRASHLOG or an optional local-only command.
     */
    using LocalCommand = void (*)(const char*, void (*)(const char*));
    void pollSerialCommand(LocalCommand localCommand = nullptr) {
        // A failed install (it allocates from internal RAM) leaves the driver's
        // state null, and reading through it then faults.
        if (!ensureUsbSerialJtagDriver()) {
            return;
        }

        uint8_t chunk[16];
        const int bytesRead = usb_serial_jtag_read_bytes(chunk, sizeof(chunk), 0);
        if (bytesRead <= 0) {
            return;
        }

        for (int i = 0; i < bytesRead; i++) {
            processSerialInputChar(static_cast<char>(chunk[i]), localCommand);
        }
    }

private:
    void processSerialInputChar(char c, LocalCommand localCommand) {
        if (c == '\n' || c == '\r') {
            if (!serialCommandOverflowed) tryExecuteSerialCommand(localCommand);
            serialCommandOverflowed = false;
            serialCommandLength = 0;
            return;
        }
        if (serialCommandOverflowed) return;

        if (c == 127 || c == 8) {
            if (serialCommandLength > 0) {
                serialCommandLength--;
            }
            return;
        }

        if (c == 3) {
            serialCommandLength = 0;
            return;
        }

        if (c < 32) {
            return;
        }

        if (serialCommandLength >= sizeof(serialCommandBuffer) - 1) {
            serialCommandOverflowed = true;
            return;
        }

        serialCommandBuffer[serialCommandLength++] = c;
        serialCommandBuffer[serialCommandLength] = '\0';

        if (isCrashLogSerialCommand(serialCommandBuffer)) {
            tryExecuteSerialCommand(localCommand);
            serialCommandLength = 0;
        }
    }

    void tryExecuteSerialCommand(LocalCommand localCommand) {
        if (serialCommandLength == 0) return;

        serialCommandBuffer[serialCommandLength] = '\0';
        trimSerialCommandBuffer();

        if (isCrashLogSerialCommand(serialCommandBuffer)) {
            flushToSerial();
            usbMonitorWrite("(crash log dump complete)\n");
        } else if (localCommand != nullptr) {
            localCommand(serialCommandBuffer, usbMonitorWrite);
        }
    }

    static bool ensureUsbSerialJtagDriver() {
        static bool driverReady = false;
        if (driverReady) {
            return true;
        }
        usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
        // A public check-in proof must fit as one write, without an interleaved log line.
        cfg.tx_buffer_size = 512;
        esp_err_t err = usb_serial_jtag_driver_install(&cfg);
        if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
            driverReady = true;
        }
        return driverReady;
    }

    static void usbMonitorWrite(const char* text) {
        if (text == nullptr) {
            return;
        }
        ensureUsbSerialJtagDriver();
        const size_t len = strlen(text);
        if (len == 0) {
            return;
        }
        usb_serial_jtag_write_bytes(reinterpret_cast<const uint8_t*>(text), len, pdMS_TO_TICKS(200));
    }

    static void usbMonitorPrintf(const char* format, ...) {
        char buffer[280];
        va_list args;
        va_start(args, format);
        vsnprintf(buffer, sizeof(buffer), format, args);
        va_end(args);
        usbMonitorWrite(buffer);
    }

    static void trimSerialCommandBuffer(char* buf, size_t& length) {
        while (length > 0 && (buf[length - 1] == ' ' || buf[length - 1] == '\t')) {
            buf[--length] = '\0';
        }
        size_t start = 0;
        while (start < length && (buf[start] == ' ' || buf[start] == '\t')) {
            start++;
        }
        if (start > 0) {
            size_t newLen = length - start;
            memmove(buf, buf + start, newLen);
            length = newLen;
            buf[length] = '\0';
        }
    }

    void trimSerialCommandBuffer() {
        trimSerialCommandBuffer(serialCommandBuffer, serialCommandLength);
    }

    // IDF's COREDUMP_INVALID_CAUSE_VALUE, which espcoredump does not export.
    static constexpr uint32_t CORE_DUMP_INVALID_CAUSE = 0xFFFF;
    /**
     * Panics often reboot as ESP_RST_SW; capture when a core dump exists or the
     * reset reason is an explicit fault (not a deliberate esp_restart()).
     */
    bool shouldCaptureReset(esp_reset_reason_t reason, bool hasCoreDumpSummary) const {
        if (hasCoreDumpSummary) {
            return true;
        }
        switch (reason) {
            case ESP_RST_PANIC:
            case ESP_RST_INT_WDT:
            case ESP_RST_TASK_WDT:
            case ESP_RST_WDT:
            case ESP_RST_BROWNOUT:
            case ESP_RST_CPU_LOCKUP:
                return true;
            default:
                return false;
        }
    }

    static void copyBuildCommitHash(char* dest) {
        strncpy(dest, FIRMWARE_COMMIT_HASH, COMMIT_HASH_LENGTH - 1);
        dest[COMMIT_HASH_LENGTH - 1] = '\0';
    }

    void eraseCoreDumpAfterCapture(bool hadCoreDumpSummary) {
        if (esp_core_dump_image_erase() == ESP_OK) {
            LOG_I(CRASH_LOG_TAG, "Erased core dump partition after capture");
        } else if (hadCoreDumpSummary) {
            LOG_W(CRASH_LOG_TAG, "Core dump summary was read but erase failed");
        }
    }

    static bool isCrashLogSerialCommand(const char* line) {
        if (line == nullptr) return false;
        return strcasecmp(line, CRASH_LOG_SERIAL_COMMAND) == 0;
    }

    CrashRecordStore crashRecordStore;
    bool hasCaptured = false;
    char serialCommandBuffer[129]{};
    bool serialCommandOverflowed = false;
    size_t serialCommandLength = 0;

    static const char* const CRASH_LOG_TAG;

    static std::string describeCoreDump(const std::optional<CoreDumpDetails>& details) {
        if (!details) {
            return "no core dump details";
        }
        char cause[40] = "ec=-";
        if (details->exceptionCause.has_value()) {
            snprintf(cause, sizeof(cause), "ec=%-2u %s", static_cast<unsigned>(*details->exceptionCause),
                     exceptionCauseName(*details->exceptionCause));
        }
        char text[80];
        snprintf(text, sizeof(text), "pc=0x%08X | %-24s | task=%s", static_cast<unsigned>(details->programCounter),
                 cause, details->taskName);
        return text;
    }

    static const char* resetReasonName(uint8_t reason) {
        switch (static_cast<esp_reset_reason_t>(reason)) {
            case ESP_RST_UNKNOWN:    return "UNKNOWN";
            case ESP_RST_POWERON:    return "POWER_ON";
            case ESP_RST_EXT:        return "EXT_PIN";
            case ESP_RST_SW:         return "SW_RESET";
            case ESP_RST_PANIC:      return "PANIC";
            case ESP_RST_INT_WDT:    return "INT_WDT";
            case ESP_RST_TASK_WDT:   return "TASK_WDT";
            case ESP_RST_WDT:        return "WDT";
            case ESP_RST_DEEPSLEEP:  return "DEEP_SLEEP";
            case ESP_RST_BROWNOUT:   return "BROWNOUT";
            case ESP_RST_SDIO:       return "SDIO";
            case ESP_RST_USB:        return "USB";
            case ESP_RST_JTAG:       return "JTAG";
            case ESP_RST_EFUSE:      return "EFUSE";
            case ESP_RST_PWR_GLITCH: return "PWR_GLITCH";
            case ESP_RST_CPU_LOCKUP: return "CPU_LOCKUP";
            default:                 return "?";
        }
    }

    static const char* exceptionCauseName(uint32_t cause) {
        switch (cause) {
            case 0:  return "IllegalInstruction";
            case 5:  return "Alloca";
            case 6:  return "DivideByZero";
            case 9:  return "LoadAlignment";
            case 25: return "Unhandled";
            case 28: return "LoadProhibited";
            case 29: return "StoreProhibited";
            default: return "?";
        }
    }
};

inline const char* const CrashLogger::CRASH_LOG_TAG = "CrashLogger";
