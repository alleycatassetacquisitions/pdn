#pragma once

#include <esp_log.h>
#include <nvs_flash.h>

namespace StorageBoot {

/** Preferences and the radio both require default NVS before driver setup. */
[[nodiscard]] inline bool initialize() {
    esp_err_t status = nvs_flash_init();
    if (status == ESP_ERR_NVS_NO_FREE_PAGES || status == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        status = nvs_flash_erase();
        if (status == ESP_OK) status = nvs_flash_init();
    }
    if (status == ESP_OK) return true;
    ESP_LOGE("NVS", "Storage startup failed: %s", esp_err_to_name(status));
    return false;
}

}  // namespace StorageBoot
