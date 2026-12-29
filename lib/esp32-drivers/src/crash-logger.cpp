#include "device/crash/crash-logger.hpp"

#include <esp_attr.h>
#include <esp_timer.h>

namespace {

// RTC memory survives a panic restart; the marker tells a written value from the
// random contents a power-on leaves.
struct CrashedBootUptime {
    uint32_t marker;
    uint32_t uptimeMs;
    esp_reset_reason_t reason;
};
constexpr uint32_t CRASHED_BOOT_UPTIME_MARKER = 0x55505449;
constexpr uint32_t RECOVERY_RESTART_MARKER = 0x52454356;
RTC_NOINIT_ATTR CrashedBootUptime crashedBootUptime;

}  // namespace

CrashLogger::BootContext CrashLogger::takeBootContext() {
    BootContext boot{esp_reset_reason(), 0};
    if (crashedBootUptime.marker == CRASHED_BOOT_UPTIME_MARKER) {
        boot.uptimeMs = crashedBootUptime.uptimeMs;
    } else if (crashedBootUptime.marker == RECOVERY_RESTART_MARKER && boot.reason == ESP_RST_SW) {
        boot = {crashedBootUptime.reason, crashedBootUptime.uptimeMs};
    }
    crashedBootUptime.marker = 0;
    return boot;
}

void CrashLogger::BootContext::restartBeforeCapture() const {
    crashedBootUptime.uptimeMs = uptimeMs;
    crashedBootUptime.reason = reason;
    crashedBootUptime.marker = RECOVERY_RESTART_MARKER;
    esp_restart();
}

void CrashLogger::noteUptime() {
    crashedBootUptime.uptimeMs = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    crashedBootUptime.marker = CRASHED_BOOT_UPTIME_MARKER;
}
