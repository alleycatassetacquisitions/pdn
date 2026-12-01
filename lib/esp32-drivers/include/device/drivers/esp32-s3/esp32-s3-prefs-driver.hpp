#pragma once

#include <map>
#include <string>
#include "device/drivers/driver-interface.hpp"
#include "device/drivers/logger.hpp"
#include "device/drivers/unknown-storage-namespace-exception.hpp"

#include <esp_partition.h>
#include <nvs.h>
#include <nvs_flash.h>

/**
 * NVS-backed storage driver for ESP32-S3.
 *
 * Each registered namespace gets an NVS handle. An unregistered name throws
 * UnknownStorageNamespaceException. Signed custody explicitly opens its own
 * partition after firmware confirmation.
 *
 * Usage:
 *   new Esp32S3PrefsDriver(STORAGE_DRIVER_NAME, {MATCHES_PREFS_NAMESPACE, CRASH_LOG_NAMESPACE})
 */
class Esp32S3PrefsDriver : public StorageDriverInterface {
public:
    /** Registers one NVS handle slot per namespace; any other name throws. */
    Esp32S3PrefsDriver(const std::string& name, std::initializer_list<const char*> namespaces,
                       const char* isolatedNamespace = nullptr)
        : StorageDriverInterface(name)
        , custodyNamespace(isolatedNamespace != nullptr ? isolatedNamespace : "") {
        for (const char* ns : namespaces) {
            namespaceHandles.try_emplace(std::string(ns), 0);
        }
        if (!custodyNamespace.empty()) namespaceHandles.try_emplace(custodyNamespace, 0);
    }

    /** Closes every namespace handle this driver opened. */
    ~Esp32S3PrefsDriver() override {
        endAllNamespaces();
    }

    /** Begins the shared namespaces read-write; leaves custody untouched. */
    int initialize() override {
        int result = 0;
        for (std::pair<const std::string, nvs_handle_t>& entry : namespaceHandles) {
            if (entry.first == custodyNamespace) continue;
            if (nvs_open(entry.first.c_str(), NVS_READWRITE, &entry.second) != ESP_OK) {
                LOG_E(name.c_str(), "nvs_open failed for namespace %s", entry.first.c_str());
                result = 1;
            }
        }
        return result;
    }

    /** Enables the isolated partition without overlaying potentially stale shared keys. */
    bool openCustody() {
        if (custodyNamespace.empty()) return false;
        nvs_handle_t& handle = namespaceHandles.at(custodyNamespace);
        if (handle != 0) return true;

        // Neither absence nor damage of an isolated key authorizes substituting
        // a formerly shared key. Preserve the older store for staff recovery.
        nvs_iterator_t legacy = nullptr;
        esp_err_t status = nvs_entry_find("nvs", custodyNamespace.c_str(), NVS_TYPE_ANY, &legacy);
        nvs_release_iterator(legacy);
        if (status != ESP_ERR_NVS_NOT_FOUND) {
            LOG_E(name.c_str(), "Former shared custody needs reconciliation: %s",
                  esp_err_to_name(status));
            return false;
        }

        // OTA does not rewrite partition tables. External registration checks
        // physical flash size and rejects overlap with an installed partition.
        status = esp_partition_register_external(nullptr, CUSTODY_OFFSET, CUSTODY_SIZE,
                                                 CUSTODY_PARTITION, ESP_PARTITION_TYPE_DATA,
                                                 ESP_PARTITION_SUBTYPE_DATA_NVS, nullptr);
        if (status == ESP_OK) status = nvs_flash_init_partition(CUSTODY_PARTITION);
        if (status == ESP_OK) {
            status = nvs_open_from_partition(CUSTODY_PARTITION, custodyNamespace.c_str(),
                                             NVS_READWRITE, &handle);
        }
        if (status != ESP_OK) {
            LOG_E(name.c_str(), "Custody storage unavailable: %s", esp_err_to_name(status));
            return false;
        }
        return true;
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
        std::string value;
        if (readString(ns, key, value) == StorageReadResult::FOUND) return value;
        return defaultValue;
    }

    /** Reports typed read errors without writing a tombstone or substituting shared data. */
    StorageReadResult readString(const std::string& ns, const std::string& key,
                                 std::string& value) override {
        const nvs_handle_t handle = requireHandle(ns);
        return readString(handle, ns == custodyNamespace ? CUSTODY_PARTITION : nullptr, key, value);
    }

    /** Drops one key from `ns`. */
    bool remove(const std::string& ns, const std::string& key) override {
        nvs_handle_t handle = requireHandle(ns);
        if (nvs_erase_key(handle, key.c_str()) != ESP_OK) {
            return false;
        }
        return nvs_commit(handle) == ESP_OK;
    }

    /** Drops every key in `ns`. */
    bool clear(const std::string& ns) override {
        nvs_handle_t handle = requireHandle(ns);
        if (nvs_erase_all(handle) != ESP_OK) {
            return false;
        }
        return nvs_commit(handle) == ESP_OK;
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

private:
    // 31 pages on the fleet's 8 MiB flash, beyond nvs_keys and both OTA slots.
    // Below 750 live entries even with six page-majority guard strings. IDF
    // leaves a spare page and reclaims a least-live page: with 30 used pages
    // some page has at most 25 of its 126 entries live, leaving at least 101
    // in the compacted page for a 66-entry guard.
    static constexpr size_t CUSTODY_OFFSET = 0x7e1000;
    static constexpr size_t CUSTODY_SIZE = 0x1f000;
    static constexpr char CUSTODY_PARTITION[] = "ndn_custody";

    static StorageReadResult readString(nvs_handle_t handle, const char* partition,
                                        const std::string& key, std::string& value) {
        size_t length = 0;
        const esp_err_t status = nvs_get_str(handle, key.c_str(), nullptr, &length);
        if (status == ESP_ERR_NVS_NOT_FOUND) {
            // Reject visible type mismatches and page-read failures. These
            // checks cannot recover a key whose page was discarded at boot.
            nvs_stats_t stats{};
            if (nvs_find_key(handle, key.c_str(), nullptr) != ESP_ERR_NVS_NOT_FOUND ||
                nvs_get_stats(partition, &stats) != ESP_OK) {
                return StorageReadResult::ERROR;
            }
            return StorageReadResult::NOT_FOUND;
        }
        if (status != ESP_OK || length == 0) return StorageReadResult::ERROR;
        std::string buffer(length, '\0');
        // Once the key is known to exist, even NOT_FOUND while reading its
        // payload is an error (IDF can return it after a payload CRC failure).
        const esp_err_t payloadStatus = nvs_get_str(handle, key.c_str(), buffer.data(), &length);
        if (payloadStatus != ESP_OK || length != buffer.size() || buffer.back() != '\0') {
            return StorageReadResult::ERROR;
        }
        buffer.pop_back();
        value.swap(buffer);
        return StorageReadResult::FOUND;
    }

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
    std::string custodyNamespace;
};
