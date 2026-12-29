#pragma once

#include <driver/gpio.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs_flash.h>

#include "device/drivers/esp32-s3/u8g2-display-driver.hpp"
#include "device/storage-recovery.hpp"

namespace StorageBoot {

inline uint32_t milliseconds() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

/** Returns only when both the preferences and radio drivers can start with initialized NVS. */
inline void initialize(U8g2DisplayDriver& display, uint8_t primaryPin, uint8_t secondaryPin) {
    const esp_err_t status = nvs_flash_init();
    if (status == ESP_OK) return;
    LOG_E("NVS", "nvs_flash_init failed: %s", esp_err_to_name(status));

    // This boot never mounts the apps. Only the screen and two active-low inputs are needed.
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
    bool resetAllowed =
    status == ESP_ERR_NVS_NO_FREE_PAGES || status == ESP_ERR_NVS_NEW_VERSION_FOUND;
    bool confirming = false;
    const char* title = "Storage error";
    for (;;) {
        display.invalidateScreen()->drawCenteredText(confirming ? "Wipe data?" : title, 12);
        if (!inputReady) {
            display.drawCenteredText("Power cycle", 42);
        } else if (confirming) {
            display.drawCenteredText("Release 1+2", 28);
            display.drawCenteredText("Hold 2s: yes", 44);
            display.drawCenteredText("Tap: cancel", 60);
        } else {
            display.drawCenteredText("Tap: reboot", 28);
            if (resetAllowed) {
                display.drawCenteredText("Reset NVS:", 44);
                display.drawCenteredText("1+2: hold 10s", 60);
            }
        }
        display.render();
        if (display.hasTransferError()) resetAllowed = false;

        StorageRecovery prompt(confirming, milliseconds());
        StorageRecovery::Action action;
        do {
            vTaskDelay(pdMS_TO_TICKS(10));
            if (watched) esp_task_wdt_reset();
            const unsigned pressed =
            inputReady ? !gpio_get_level(primary) + !gpio_get_level(secondary) : 0;
            action = prompt.sample(pressed, milliseconds());
        } while (action == StorageRecovery::Action::WAIT);

        if (action == StorageRecovery::Action::RESTART) esp_restart();
        confirming = resetAllowed && action == StorageRecovery::Action::CONFIRM;
        if (resetAllowed && action == StorageRecovery::Action::ERASE) {
            const esp_err_t result = nvs_flash_erase();
            if (result == ESP_OK) esp_restart();
            LOG_E("NVS", "nvs_flash_erase failed: %s", esp_err_to_name(result));
            title = "Erase failed";
            resetAllowed = false;
        }
    }
}

}  // namespace StorageBoot
