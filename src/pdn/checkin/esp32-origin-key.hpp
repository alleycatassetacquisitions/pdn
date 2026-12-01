#pragma once

#include <nvs.h>

#include "checkin/checkin-command.hpp"

namespace OriginCheckin {

class NvsKeyStore final : public KeyStore {
public:
    /** Distinguishes absent keys from NVS errors or corrupt lengths. */
    Read read(const char* name, uint8_t* bytes, size_t length) override {
        nvs_handle_t handle;
        const esp_err_t opened = nvs_open(NAMESPACE, NVS_READONLY, &handle);
        if (opened == ESP_ERR_NVS_NOT_FOUND) return Read::ABSENT;
        if (opened != ESP_OK) return Read::ERROR;
        size_t storedLength = length;
        const esp_err_t result = nvs_get_blob(handle, name, bytes, &storedLength);
        nvs_close(handle);
        if (result == ESP_ERR_NVS_NOT_FOUND) return Read::ABSENT;
        return result == ESP_OK && storedLength == length ? Read::PRESENT : Read::ERROR;
    }

    /** Reports success only after NVS commit. */
    bool write(const char* name, const uint8_t* bytes, size_t length) override {
        nvs_handle_t handle;
        if (nvs_open(NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) return false;
        const bool committed =
        nvs_set_blob(handle, name, bytes, length) == ESP_OK && nvs_commit(handle) == ESP_OK;
        nvs_close(handle);
        return committed;
    }

private:
    static constexpr char NAMESPACE[] = "pdn_origin";
};

/// True when the running PDN has an active radio entropy source.
bool isDeviceEntropyReady();

/// The PDN main task owns check-in and signing; no radio code can create keys.
inline OriginKey& deviceKey() {
    static NvsKeyStore store;
    static OriginKey key(store, isDeviceEntropyReady);
    return key;
}

/// Entry point for the local USB console only.
inline void handleUsbCommand(const char* line, void (*write)(const char*)) {
    Response response{};
    if (handleCommand(deviceKey(), line, response)) write(response.data());
}

}  // namespace OriginCheckin
