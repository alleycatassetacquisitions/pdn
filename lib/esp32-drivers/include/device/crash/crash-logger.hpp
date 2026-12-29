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
#include <ArduinoJson.h>
#include "device/drivers/esp32-s3/esp32-s3-prefs-driver.hpp"
#include "device/drivers/esp32-s3/esp-now-driver.hpp"
#include "device/crash/crash-record.hpp"
#include "device/wireless-manager.hpp"
#include "utils/simple-timer.hpp"
#include "alleycat-server/crash-api.hpp"

#ifndef FIRMWARE_COMMIT_HASH
#define FIRMWARE_COMMIT_HASH "unknown"
#endif

/** NVS namespace for persisted crash records (shared with Esp32S3PrefsDriver registration). */
inline constexpr const char CRASH_LOG_NAMESPACE[] = "crashlog";

/** USB serial command (line-terminated) to dump the crash log via flushToSerial(). */
inline constexpr const char CRASH_LOG_SERIAL_COMMAND[] = "CRASHLOG";

struct CrashPacket {
    uint32_t crashNumber;
    uint32_t timestamp;
    uint8_t  resetReason;
    uint32_t programCounter;
    uint32_t exceptionCause;
    char     taskName[TASK_NAME_LENGTH];
    char     commitHash[COMMIT_HASH_LENGTH];
} __attribute__((packed));

/**
 * Captures and persists crash records across reboots, then transmits them.
 * Register CRASH_LOG_NAMESPACE on the shared Esp32S3PrefsDriver; call capture() after
 * storage is initialized; poll serial and call transmitPending() in loop(), which waits
 * for the radio itself and offers each pending record once per boot.
 */
class CrashLogger {
public:
    /** Reports over HTTP. Capture still works before the radio is up. */
    explicit CrashLogger(Esp32S3PrefsDriver* prefsDriver, WirelessManager* wirelessManager)
        : prefsDriver(prefsDriver)
        , wirelessManager(wirelessManager)
        , espNowDriver(nullptr)
        , hasCaptured(false)
        , useHttp(true)
        , serialCommandLength(0) {
        serialCommandBuffer[0] = '\0';
    }

    /** Reports over ESP-NOW, for devices with no route to the server. */
    explicit CrashLogger(Esp32S3PrefsDriver* prefsDriver, EspNowDriver* espNowDriver)
        : prefsDriver(prefsDriver)
        , wirelessManager(nullptr)
        , espNowDriver(espNowDriver)
        , hasCaptured(false)
        , useHttp(false)
        , serialCommandLength(0) {
        serialCommandBuffer[0] = '\0';
        // A record counts as sent when the radio reports its frame, not when the
        // frame is offered. A queued frame can still be discarded — a WiFi excursion
        // drops the driver's queue — so marking records as they are queued would
        // retire ones that never reached the air.
        espNowDriver->setSendStatusHandler(
        PktType::kCrashLog,
        [](const uint8_t*, const uint8_t* data, const size_t length, bool success, void* ctx) {
            if (!success || ctx == nullptr || length != sizeof(CrashPacket)) return;
            CrashPacket reported{};
            memcpy(&reported, data, sizeof(reported));
            CrashLogger* self = static_cast<CrashLogger*>(ctx);
            // sentSeq is a high-water mark, so only ever move it forward.
            if (reported.crashNumber > self->readSentSeq()) {
                self->writeSentSeq(reported.crashNumber);
            }
        },
        this);
    }

    struct BootContext {
        esp_reset_reason_t reason;
        uint32_t uptimeMs;

        /** Pass the interrupted boot's evidence through an operator-requested software restart. */
        [[noreturn]] void restartBeforeCapture() const;
    };

    /** Call first in setup() to consume the previous boot's RTC marker. */
    static BootContext takeBootContext();

    /** Call every loop() pass. */
    static void noteUptime();

    /**
     * Records the last reset if it was not a clean one. Runs once; safe to
     * call before the radio exists, since it only touches storage.
     */
    void capture(const BootContext& boot) {
        if (hasCaptured) return;
        hasCaptured = true;

        const esp_reset_reason_t reason = boot.reason;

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
        rec.timestamp = boot.uptimeMs;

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

        persistRecord(rec);
        LOG_I(CRASH_LOG_TAG, "Captured crash #%lu: reason=%u %s commit=%s",
              static_cast<unsigned long>(rec.crashNumber), rec.resetReason, describeCoreDump(rec.coreDumpDetails).c_str(),
              rec.commitHash);

        eraseCoreDumpAfterCapture(hadCoreDumpSummary);
    }

    /** True while a recorded crash has not been reported yet. */
    bool hasPending() const {
        return readSentSeq() < readCrashSeq();
    }

    /**
     * Offers every unreported record once per boot. Call each tick: nothing can
     * add a record after capture(), so the first pass with the radio up is the
     * only one that has anything to do. A record the radio never reports stays
     * pending and goes out on the next boot, which is the retry.
     */
    void transmitPending() {
        if (offeredThisBoot) return;
        // A send offered while ESP-NOW is down is accepted by the driver's queue and
        // then dropped with no report, so the one pass has to wait for ESP-NOW rather
        // than be spent against it.
        if (!useHttp && espNowDriver != nullptr &&
            espNowDriver->getPeerCommsState() != PeerCommsState::ENABLED) {
            return;
        }
        offeredThisBoot = true;
        if (!hasPending()) return;
        useHttp ? transmitHttp() : transmitEspNow();
    }

    /**
     * Call every loop() pass: returns the radio to ESP-NOW once the uploads end and
     * no other HTTP request is queued, or after UPLOAD_TIMEOUT_MS.
     */
    void restoreEspNowAfterUploads() {
        if (!uploadTimer.isRunning()) {
            return;
        }
        if (wirelessManager->hasQueuedHttpRequests()) {
            if (!uploadTimer.expired()) {
                return;
            }
            LOG_W(CRASH_LOG_TAG, "Crash uploads timed out");
        }
        uploadTimer.invalidate();
        wirelessManager->enablePeerCommsMode();
    }
    /** Dumps every stored record to the USB monitor, for a device on a bench. */
    void flushToSerial() const {
        const uint32_t crashSeq = readCrashSeq();
        const uint32_t sentSeq  = readSentSeq();

        usbMonitorWrite("\n=== CRASH LOG ===\n");

        if (crashSeq == 0) {
            usbMonitorWrite("No crash records stored.\n=================\n\n");
            return;
        }

        usbMonitorPrintf("Device crash count: %lu (%lu pending transmission)\n",
                         static_cast<unsigned long>(crashSeq),
                         static_cast<unsigned long>(crashSeq - sentSeq));

        const uint32_t firstToShow = crashSeq > MAX_CRASH_ENTRIES
            ? crashSeq - MAX_CRASH_ENTRIES + 1
            : 1;

        for (uint32_t n = firstToShow; n <= crashSeq; n++) {
            CrashRecord rec{};
            if (!loadRecordByNumber(n, rec)) {
                usbMonitorPrintf("[#%lu] <not retained in ring buffer>\n", static_cast<unsigned long>(n));
                continue;
            }

            const char* status = (n <= sentSeq) ? "sent   " : "pending";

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
     * Poll the USB Serial/JTAG port (same link as esp_log) for the CRASHLOG command.
     */
    void pollSerialCommand() {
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
            processSerialInputChar(static_cast<char>(chunk[i]));
        }
    }

private:
    void processSerialInputChar(char c) {
        if (c == '\n' || c == '\r') {
            tryExecuteSerialCommand();
            serialCommandLength = 0;
            return;
        }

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
            serialCommandLength = 0;
            return;
        }

        serialCommandBuffer[serialCommandLength++] = c;
        serialCommandBuffer[serialCommandLength] = '\0';

        if (isCrashLogSerialCommand(serialCommandBuffer)) {
            tryExecuteSerialCommand();
            serialCommandLength = 0;
        }
    }

    void tryExecuteSerialCommand() {
        if (serialCommandLength == 0) return;

        serialCommandBuffer[serialCommandLength] = '\0';
        trimSerialCommandBuffer();

        if (isCrashLogSerialCommand(serialCommandBuffer)) {
            flushToSerial();
            usbMonitorWrite("(crash log dump complete)\n");
        }
    }

    static bool ensureUsbSerialJtagDriver() {
        static bool driverReady = false;
        if (driverReady) {
            return true;
        }
        usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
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
    static constexpr const char* SEQ_KEY     = "seq";
    static constexpr const char* SENT_SEQ_KEY = "sentSeq";
    bool offeredThisBoot = false;
    SimpleTimer uploadTimer;
    // With no AP in range, a queued HTTP request never fails.
    static constexpr unsigned long UPLOAD_TIMEOUT_MS = 15000;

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

    uint32_t readCrashSeq() const { return readUint32Pref(SEQ_KEY); }

    uint32_t readSentSeq() const { return readUint32Pref(SENT_SEQ_KEY); }

    void writeCrashSeq(uint32_t value) { writeUint32Pref(SEQ_KEY, value); }

    void writeSentSeq(uint32_t value) { writeUint32Pref(SENT_SEQ_KEY, value); }

    uint32_t readUint32Pref(const char* key) const {
        std::string s = prefsDriver->read(CRASH_LOG_NAMESPACE, std::string(key), "0");
        return static_cast<uint32_t>(strtoul(s.c_str(), nullptr, 10));
    }

    void writeUint32Pref(const char* key, uint32_t value) {
        char buf[11];
        snprintf(buf, sizeof(buf), "%lu", static_cast<unsigned long>(value));
        prefsDriver->write(CRASH_LOG_NAMESPACE, std::string(key), std::string(buf));
    }

    void persistRecord(CrashRecord& rec) {
        const uint32_t crashNumber = readCrashSeq() + 1;
        rec.crashNumber = crashNumber;

        char slotKey[12];
        snprintf(slotKey, sizeof(slotKey), "rec_%u", static_cast<unsigned>(crashNumber % MAX_CRASH_ENTRIES));

        char jsonBuf[360];
        serializeRecord(rec, jsonBuf, sizeof(jsonBuf));
        prefsDriver->write(CRASH_LOG_NAMESPACE, std::string(slotKey), std::string(jsonBuf));
        writeCrashSeq(crashNumber);
    }

    bool loadRecordByNumber(uint32_t crashNumber, CrashRecord& out) const {
        char slotKey[12];
        snprintf(slotKey, sizeof(slotKey), "rec_%u", static_cast<unsigned>(crashNumber % MAX_CRASH_ENTRIES));
        std::string json = prefsDriver->read(CRASH_LOG_NAMESPACE, std::string(slotKey), "");
        if (json.empty()) return false;
        if (!deserializeRecord(json, out)) return false;
        return out.crashNumber == crashNumber;
    }

    void serializeRecord(const CrashRecord& rec, char* buf, size_t bufSize) const {
        JsonDocument doc;
        doc["id"]              = rec.crashNumber;
        doc["timestamp"]       = rec.timestamp;
        doc["resetReason"]     = rec.resetReason;
        if (rec.coreDumpDetails) {
            JsonObject details = doc["coreDumpDetails"].to<JsonObject>();
            details["programCounter"] = rec.coreDumpDetails->programCounter;
            if (rec.coreDumpDetails->exceptionCause.has_value()) {
                details["exceptionCause"] = *rec.coreDumpDetails->exceptionCause;
            }
            details["task"] = rec.coreDumpDetails->taskName;
        }
        doc["commitHash"]  = rec.commitHash;
        serializeJson(doc, buf, bufSize);
    }

    bool deserializeRecord(const std::string& jsonStr, CrashRecord& out) const {
        JsonDocument doc;
        DeserializationError err = deserializeJson(doc, jsonStr.c_str());
        if (err) return false;

        out.crashNumber    = doc["id"] | 0u;
        out.timestamp      = doc["timestamp"] | doc["ts"] | 0u;
        out.resetReason    = doc["resetReason"] | doc["rr"] | static_cast<uint8_t>(0);
        out.coreDumpDetails.reset();
        if (doc["coreDumpDetails"].is<JsonObject>()) {
            JsonObject stored = doc["coreDumpDetails"];
            CoreDumpDetails& details = out.coreDumpDetails.emplace();
            details.programCounter = stored["programCounter"] | 0u;
            if (stored["exceptionCause"].is<uint32_t>()) {
                details.exceptionCause = stored["exceptionCause"].as<uint32_t>();
            }
            const char* task = stored["task"] | "";
            strncpy(details.taskName, task, TASK_NAME_LENGTH - 1);
            details.taskName[TASK_NAME_LENGTH - 1] = '\0';
        }
        const char* commitHash = doc["commitHash"] | "";
        strncpy(out.commitHash, commitHash, COMMIT_HASH_LENGTH - 1);
        out.commitHash[COMMIT_HASH_LENGTH - 1] = '\0';
        return true;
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

    void transmitHttp() {
        if (!wirelessManager) return;
        uploadTimer.setTimer(UPLOAD_TIMEOUT_MS);
        uploadFrom(readSentSeq() + 1);
    }

    // One at a time, since sentSeq is a high-water mark.
    void uploadFrom(uint32_t first) {
        const uint32_t crashSeq = readCrashSeq();
        uint8_t* mac = wirelessManager->getMacAddress();

        for (uint32_t n = first; n <= crashSeq; n++) {
            CrashRecord rec{};
            if (!loadRecordByNumber(n, rec)) {
                LOG_W(CRASH_LOG_TAG, "Crash #%lu not in ring buffer — skipping",
                      static_cast<unsigned long>(n));
                writeSentSeq(n);
                continue;
            }

            CrashApi::uploadCrash(
                wirelessManager,
                rec,
                mac,
                [this, n](const std::string&) {
                    LOG_I(CRASH_LOG_TAG, "Uploaded crash #%lu",
                          static_cast<unsigned long>(n));
                    writeSentSeq(n);
                    uploadFrom(n + 1);
                },
                [n](const WirelessErrorInfo& err) {
                    LOG_E(CRASH_LOG_TAG, "Failed to upload crash #%lu: %s — will retry on next boot",
                          static_cast<unsigned long>(n), err.message.c_str());
                });
            return;
        }
    }

    void transmitEspNow() {
        if (!espNowDriver) return;

        const uint32_t crashSeq = readCrashSeq();
        uint32_t sentSeq = readSentSeq();

        for (uint32_t n = sentSeq + 1; n <= crashSeq; n++) {
            CrashRecord rec{};
            if (!loadRecordByNumber(n, rec)) {
                LOG_W(CRASH_LOG_TAG, "Crash #%lu not in ring buffer — skipping", static_cast<unsigned long>(n));
                writeSentSeq(n);
                continue;
            }

            CrashPacket pkt{};
            pkt.crashNumber    = rec.crashNumber;
            pkt.timestamp      = rec.timestamp;
            pkt.resetReason    = rec.resetReason;
            // CrashPacket has no presence flags: an empty task name marks a record
            // without details, and CORE_DUMP_INVALID_CAUSE one with details but no cause.
            if (rec.coreDumpDetails) {
                pkt.programCounter = rec.coreDumpDetails->programCounter;
                pkt.exceptionCause = rec.coreDumpDetails->exceptionCause.value_or(CORE_DUMP_INVALID_CAUSE);
                memcpy(pkt.taskName, rec.coreDumpDetails->taskName, TASK_NAME_LENGTH);
            }
            memcpy(pkt.commitHash, rec.commitHash, COMMIT_HASH_LENGTH);

            const int result = espNowDriver->sendData(
                PEER_BROADCAST_ADDR,
                PktType::kCrashLog,
                reinterpret_cast<const uint8_t*>(&pkt),
                sizeof(CrashPacket)
            );

            if (result == 0) {
                LOG_I(CRASH_LOG_TAG, "Queued crash #%lu for broadcast", static_cast<unsigned long>(n));
            } else {
                LOG_E(CRASH_LOG_TAG, "Failed to queue crash #%lu — will retry on next boot",
                      static_cast<unsigned long>(n));
                break;
            }
        }
    }

    static bool isCrashLogSerialCommand(const char* line) {
        if (line == nullptr) return false;
        return strcasecmp(line, CRASH_LOG_SERIAL_COMMAND) == 0;
    }

    Esp32S3PrefsDriver* prefsDriver;
    WirelessManager*    wirelessManager;
    EspNowDriver*       espNowDriver;
    bool                hasCaptured;
    bool                useHttp;

    char   serialCommandBuffer[32];
    size_t serialCommandLength;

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
