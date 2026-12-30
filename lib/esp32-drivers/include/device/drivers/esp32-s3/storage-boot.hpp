#pragma once

#include <esp_log.h>
#include <nvs_flash.h>

#include "device/storage-recovery.hpp"

namespace StorageBoot {

/** Preferences and the radio both require default NVS before driver setup. */
[[nodiscard]] inline bool initialize() {
    const esp_err_t status = initializeStorage(
    nvs_flash_init, nvs_flash_erase, ESP_ERR_NVS_NO_FREE_PAGES, ESP_ERR_NVS_NEW_VERSION_FOUND);
    if (status == ESP_OK) return true;
    ESP_LOGE("NVS", "Storage startup failed: %s", esp_err_to_name(status));
    return false;
}

}  // namespace StorageBoot
