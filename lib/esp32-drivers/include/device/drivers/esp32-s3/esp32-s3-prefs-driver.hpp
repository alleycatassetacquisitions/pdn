#pragma once

#include <charconv>
#include <map>
#include <string>
#include <vector>
#include "device/drivers/driver-interface.hpp"
#include "device/drivers/logger.hpp"
#include "device/drivers/unknown-storage-namespace-exception.hpp"

#include <nvs.h>

/**
 * NVS-backed storage driver for ESP32-S3.
 *
 * Constructed with a list of namespace names; each opens a separate NVS partition
 * namespace on initialize(). All read/write operations require an explicit namespace
 * argument. Using a namespace not passed to the constructor throws
 * UnknownStorageNamespaceException.
 *
 * Usage:
 *   new Esp32S3PrefsDriver(STORAGE_DRIVER_NAME, {MATCH_RING_PREFS_NAMESPACE, CRASH_LOG_NAMESPACE})
 */
class Esp32S3PrefsDriver : public StorageDriverInterface {
public:
    /** Registers one NVS handle slot per namespace; any other name throws. */
    Esp32S3PrefsDriver(const std::string& name, std::initializer_list<const char*> namespaces)
        : StorageDriverInterface(name) {
        for (const char* ns : namespaces) {
            namespaceHandles.try_emplace(std::string(ns), 0);
        }
    }

    /** Closes every namespace handle this driver opened. */
    ~Esp32S3PrefsDriver() override {
        endAllNamespaces();
    }

    /** Begins each namespace read-write. Non-zero when one refuses to open. */
    int initialize() override {
        // nvs_flash_init() is the platform's job, in main before any driver. It
        // is idempotent, so the cost of calling it twice is nil; the reason it
        // belongs upstairs is that the radio needs NVS too and neither driver
        // owns it.
        for (auto& entry : namespaceHandles) {
            if (nvs_open(entry.first.c_str(), NVS_READWRITE, &entry.second) != ESP_OK) {
                LOG_E(name.c_str(), "nvs_open failed for namespace %s", entry.first.c_str());
                return 1;
            }
        }
        return 0;
    }

    /** No periodic work. */
    void exec() override {}

    /** Stores a string under `ns`; returns the number of bytes written. */
    size_t write(const std::string& ns, const std::string& key, const std::string& value) override {
        nvs_handle_t handle = requireHandle(ns);
        if (nvs_set_str(handle, key.c_str(), value.c_str()) != ESP_OK) {
            return 0;
        }
        // Committed on every put: callers depend on a write being durable as soon
        // as it returns.
        if (nvs_commit(handle) != ESP_OK) {
            return 0;
        }
        return value.size();
    }

    /** Reads a string back, or `defaultValue` when the key is unset. */
    std::string read(const std::string& ns, const std::string& key, const std::string& defaultValue) override {
        nvs_handle_t handle = requireHandle(ns);
        size_t length = 0;
        if (nvs_get_str(handle, key.c_str(), nullptr, &length) != ESP_OK || length == 0) {
            return defaultValue;
        }
        std::vector<char> buffer(length);
        if (nvs_get_str(handle, key.c_str(), buffer.data(), &length) != ESP_OK) {
            return defaultValue;
        }
        return std::string(buffer.data());
    }

    /** Missing counters default to zero. Invalid strings and read errors return nullopt. */
    std::optional<uint32_t> readDecimalCounter(const std::string& ns, const char* key) {
        char text[11]{};
        size_t length = sizeof(text);
        const esp_err_t status = nvs_get_str(requireHandle(ns), key, text, &length);
        if (status == ESP_ERR_NVS_NOT_FOUND) return 0;
        if (status != ESP_OK || length < 2 || length > sizeof(text)) return std::nullopt;
        uint32_t value = 0;
        const char* end = text + length - 1;
        const std::from_chars_result parsed = std::from_chars(text, end, value);
        if (parsed.ec != std::errc{} || parsed.ptr != end) return std::nullopt;
        return value;
    }

    /** Keep the original decimal string format for existing crash logs. */
    bool writeDecimalCounter(const std::string& ns, const char* key, uint32_t value) {
        const std::string text = std::to_string(value);
        return write(ns, key, text) == text.size();
    }

    /** Closes every namespace handle; the driver is unusable afterwards. */
    void end() override {
        endAllNamespaces();
    }

    /** Reads one byte back, or `defaultValue` when the key is unset. */
    uint8_t readUChar(const std::string& ns, const std::string& key, uint8_t defaultValue) override {
        nvs_handle_t handle = requireHandle(ns);
        uint8_t value = 0;
        if (nvs_get_u8(handle, key.c_str(), &value) != ESP_OK) {
            return defaultValue;
        }
        return value;
    }

    /** Stores one byte under `ns`. */
    size_t writeUChar(const std::string& ns, const std::string& key, uint8_t value) override {
        nvs_handle_t handle = requireHandle(ns);
        if (nvs_set_u8(handle, key.c_str(), value) != ESP_OK) {
            return 0;
        }
        if (nvs_commit(handle) != ESP_OK) {
            return 0;
        }
        return sizeof(value);
    }

    /** Returns defaultValue for an absent key and nullopt for a storage error. */
    std::optional<uint32_t> readUInt(const std::string& ns, const std::string& key,
                                     uint32_t defaultValue) override {
        nvs_handle_t handle = requireHandle(ns);
        uint32_t value = 0;
        const esp_err_t status = nvs_get_u32(handle, key.c_str(), &value);
        if (status == ESP_ERR_NVS_NOT_FOUND) return defaultValue;
        if (status != ESP_OK) return std::nullopt;
        return value;
    }

    /** Stores a 32-bit unsigned integer under `ns`. */
    size_t writeUInt(const std::string& ns, const std::string& key, uint32_t value) override {
        nvs_handle_t handle = requireHandle(ns);
        if (nvs_set_u32(handle, key.c_str(), value) != ESP_OK) {
            return 0;
        }
        if (nvs_commit(handle) != ESP_OK) {
            return 0;
        }
        return sizeof(value);
    }

    /** Stores `length` raw bytes under `ns`; returns `length` on success or 0 on failure. */
    size_t writeBytes(const std::string& ns, const std::string& key, const uint8_t* data,
                      size_t length) override {
        nvs_handle_t handle = requireHandle(ns);
        if (data == nullptr || length == 0) {
            return 0;
        }
        if (nvs_set_blob(handle, key.c_str(), data, length) != ESP_OK) {
            return 0;
        }
        if (nvs_commit(handle) != ESP_OK) {
            return 0;
        }
        return length;
    }

    /** Reads up to `maxLength` raw bytes into `buffer`; returns bytes read or 0. */
    size_t readBytes(const std::string& ns, const std::string& key, uint8_t* buffer,
                     size_t maxLength) override {
        nvs_handle_t handle = requireHandle(ns);
        if (buffer == nullptr || maxLength == 0) {
            return 0;
        }
        size_t length = 0;
        if (nvs_get_blob(handle, key.c_str(), nullptr, &length) != ESP_OK || length == 0 ||
            length > maxLength) {
            return 0;
        }
        if (nvs_get_blob(handle, key.c_str(), buffer, &length) != ESP_OK) {
            return 0;
        }
        return length;
    }

private:
    nvs_handle_t requireHandle(const std::string& ns) {
        auto it = namespaceHandles.find(ns);
        if (it == namespaceHandles.end()) {
            throw UnknownStorageNamespaceException(ns);  // catastrophic: caller used an unregistered namespace
        }
        return it->second;
    }

    void endAllNamespaces() {
        for (auto& entry : namespaceHandles) {
            if (entry.second != 0) {
                nvs_close(entry.second);
                entry.second = 0;
            }
        }
    }

    std::map<std::string, nvs_handle_t> namespaceHandles;
};
