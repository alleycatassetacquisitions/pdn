#pragma once

#include <driver/gpio.h>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs_flash.h>

#include "device/crash/crash-logger.hpp"
#include "device/drivers/esp32-s3/u8g2-display-driver.hpp"
#include "device/storage-recovery.hpp"
#include "utils/simple-timer.hpp"

namespace StorageBoot {

/** Returns only after default NVS initialization succeeds. */
inline void initialize(U8g2DisplayDriver& display, uint8_t primaryPin, uint8_t secondaryPin,
                       const CrashLogger::BootContext& boot) {
    const esp_err_t status = nvs_flash_init();
    if (status == ESP_OK) return;
    LOG_E("NVS", "nvs_flash_init failed: %s", esp_err_to_name(status));

    const gpio_num_t primary = static_cast<gpio_num_t>(primaryPin);
    const gpio_num_t secondary = static_cast<gpio_num_t>(secondaryPin);
    gpio_config_t buttons = {};
    buttons.pin_bit_mask = (1ULL << primaryPin) | (1ULL << secondaryPin);
    buttons.mode = GPIO_MODE_INPUT;
    buttons.pull_up_en = GPIO_PULLUP_ENABLE;
    const bool inputReady = gpio_config(&buttons) == ESP_OK;
    if (!inputReady) LOG_E("NVS", "Recovery buttons unavailable");
    display.initialize();
    display.setGlyphMode(FontMode::TEXT_INVERTED_SMALL);

    // Keep a pending OTA image watched without running the normal loop that confirms it.
    const bool watched = esp_task_wdt_status(nullptr) == ESP_OK;
    PlatformClock* clock = SimpleTimer::getPlatformClock();
    enum class Screen { REBOOT_ONLY, OFFER_RESET, CONFIRM };
    Screen screen = Screen::REBOOT_ONLY;
    if (status == ESP_ERR_NVS_NO_FREE_PAGES || status == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        screen = Screen::OFFER_RESET;
    }
    const char* title = "Storage error";
    for (;;) {
        const bool confirming = screen == Screen::CONFIRM;
        display.invalidateScreen()->drawCenteredText(confirming ? "Wipe data?" : title, 12);
        if (!inputReady) {
            display.drawCenteredText("Power cycle", 42);
        } else if (confirming) {
            display.drawCenteredText("Release 1+2", 28);
            display.drawCenteredText("Hold 2s: yes", 44);
            display.drawCenteredText("Tap: cancel", 60);
        } else {
            display.drawCenteredText("Tap: reboot", 28);
            if (screen == Screen::OFFER_RESET) {
                display.drawCenteredText("Reset NVS:", 44);
                display.drawCenteredText("1+2: hold 10s", 60);
            }
        }
        display.render();
        if (screen != Screen::REBOOT_ONLY && display.hasTransferError()) {
            screen = Screen::REBOOT_ONLY;
            continue;
        }

        StorageRecovery prompt(confirming, clock->milliseconds());
        StorageRecovery::Action action;
        do {
            vTaskDelay(pdMS_TO_TICKS(10));
            if (watched) esp_task_wdt_reset();
            const unsigned pressed =
            inputReady ? !gpio_get_level(primary) + !gpio_get_level(secondary) : 0;
            action = prompt.sample(pressed, clock->milliseconds());
        } while (action == StorageRecovery::Action::WAIT);

        if (action == StorageRecovery::Action::RESTART) boot.restartBeforeCapture();
        if (screen == Screen::REBOOT_ONLY) continue;
        if (action == StorageRecovery::Action::ERASE) {
            const esp_err_t result = nvs_flash_erase();
            if (result == ESP_OK) boot.restartBeforeCapture();
            LOG_E("NVS", "nvs_flash_erase failed: %s", esp_err_to_name(result));
            title = "Erase failed";
            screen = Screen::REBOOT_ONLY;
        } else {
            screen = confirming ? Screen::OFFER_RESET : Screen::CONFIRM;
        }
    }
}

}  // namespace StorageBoot
