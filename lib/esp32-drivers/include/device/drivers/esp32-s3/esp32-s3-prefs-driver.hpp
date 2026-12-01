#pragma once

#include <cstring>
#include <map>
#include <string>
#include "device/drivers/driver-interface.hpp"
#include "device/drivers/logger.hpp"
#include "device/drivers/unknown-storage-namespace-exception.hpp"

#include <esp_partition.h>
#include <nvs.h>
#include <nvs_flash.h>

#include "device/drivers/esp32-s3/esp32-s3-custody-gates.hpp"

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
        if (custodyStorage != nullptr) {
            const esp_err_t status = nvs_flash_deinit_partition(CUSTODY_PARTITION);
            if (status == ESP_OK || status == ESP_ERR_NVS_NOT_INITIALIZED) {
                esp_partition_deregister_external(custodyStorage);
            }
        }
    }

    /** Begins the shared namespaces read-write; leaves custody untouched. */
    int initialize() override {
        if (!custodyNamespace.empty() && custodyStorage == nullptr) {
            LOG_E(name.c_str(), "Shared NVS not initialized");
            return 1;
        }
        int result = 0;
        for (std::pair<const std::string, nvs_handle_t>& entry : namespaceHandles) {
            if (entry.first == custodyNamespace || entry.second != 0) continue;
            if (nvs_open(entry.first.c_str(), NVS_READWRITE, &entry.second) != ESP_OK) {
                LOG_E(name.c_str(), "nvs_open failed for namespace %s", entry.first.c_str());
                result = 1;
            }
        }
        return result;
    }

    /** Initializes shared NVS only on approved firmware and with verified pre-init ownership. */
    esp_err_t initializeSharedNvs(bool firmwareAllowsCustody) {
        using Esp32S3Custody::FlashState;
        using Esp32S3Custody::OWNER_SECTOR_SIZE;
        if (!firmwareAllowsCustody || custodyNamespace.empty()) {
            LOG_E(name.c_str(), "Shared NVS ownership requires confirmed, compatible firmware");
            return ESP_ERR_INVALID_STATE;
        }
        if (custodyStorage != nullptr) return ESP_OK;

        const FlashState shared = readSharedNvsState();
        if (shared == FlashState::UNREADABLE) {
            LOG_E(name.c_str(), "Cannot read raw shared NVS");
            return ESP_ERR_INVALID_STATE;
        }

        const esp_partition_t* owner = nullptr;
        const esp_partition_t* storage = nullptr;
        esp_err_t status = registerCustodyTail(owner, storage);
        if (status != ESP_OK) return status;
        const bool owned = Esp32S3Custody::verifySharedNvsOwner(
        shared,
        [owner, storage](size_t offset, void* bytes, size_t count) {
            if (offset < OWNER_SECTOR_SIZE)
                return esp_partition_read_raw(owner, offset, bytes, count) == ESP_OK;
            return esp_partition_read_raw(storage, offset - OWNER_SECTOR_SIZE, bytes, count) ==
                   ESP_OK;
        },
        [owner](const void* bytes, size_t count) {
            return esp_partition_write_raw(owner, 0, bytes, count) == ESP_OK;
        });
        esp_partition_deregister_external(owner);

        if (!owned) {
            LOG_E(name.c_str(), "Unknown shared NVS or custody tail requires reconciliation");
            esp_partition_deregister_external(storage);
            return ESP_ERR_INVALID_STATE;
        }
        status = nvs_flash_init();
        if (status != ESP_OK) {
            esp_partition_deregister_external(storage);
            return status;
        }
        sharedFlashState = shared;
        custodyStorage = storage;
        return ESP_OK;
    }

    /** Enables custody only after a positive inventory of initialized shared NVS. */
    bool openCustody() {
        if (custodyNamespace.empty()) {
            LOG_E(name.c_str(), "No custody namespace registered");
            return false;
        }
        nvs_handle_t& handle = namespaceHandles.at(custodyNamespace);
        if (handle != 0) return true;
        if (!inventorySharedNvs()) {
            LOG_E(name.c_str(), "Shared NVS unavailable or former custody needs reconciliation");
            return false;
        }
        const esp_err_t status = mountCustodyTail(handle);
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
    static constexpr char SHARED_PARTITION[] = "nvs";
    static constexpr char INVENTORY_NAMESPACE[] = "pdn_inventory";
    static constexpr char OWNER_PARTITION[] = "ndn_owner_v3";
    static constexpr char CUSTODY_PARTITION[] = "ndn_custody_v3";

    static bool hasValidPartitionRange(const esp_partition_t& partition) {
        return partition.size <= UINT32_MAX - partition.address;
    }

    static Esp32S3Custody::FlashState readSharedNvsState() {
        using Esp32S3Custody::FlashState;
        const esp_partition_t* partition = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, SHARED_PARTITION);
        if (partition == nullptr || partition->size == 0 || !hasValidPartitionRange(*partition)) {
            return FlashState::UNREADABLE;
        }
        return Esp32S3Custody::readFlashState(
        0, partition->size, [partition](size_t offset, void* bytes, size_t count) {
            return esp_partition_read_raw(partition, offset, bytes, count) == ESP_OK;
        });
    }

    static Esp32S3Custody::SharedContents readSharedContents() {
        using Esp32S3Custody::SharedContents;
        nvs_stats_t stats{};
        if (nvs_get_stats(SHARED_PARTITION, &stats) != ESP_OK || stats.total_entries == 0 ||
            stats.used_entries < stats.namespace_count) {
            return SharedContents::UNAVAILABLE;
        }
        return stats.used_entries == stats.namespace_count ? SharedContents::NO_KEYS
                                                           : SharedContents::HAS_KEYS;
    }

    static bool seedInventory() {
        nvs_handle_t inventory = 0;
        if (nvs_open_from_partition(SHARED_PARTITION, INVENTORY_NAMESPACE, NVS_READWRITE,
                                    &inventory) != ESP_OK) {
            return false;
        }
        const bool seeded =
        nvs_set_u8(inventory, "format", 3) == ESP_OK && nvs_commit(inventory) == ESP_OK;
        nvs_close(inventory);
        return seeded;
    }

    bool inventorySharedNvs() const {
        return Esp32S3Custody::inventorySharedNvs<nvs_iterator_t, nvs_entry_info_t>(
        custodyStorage != nullptr, sharedFlashState, ESP_OK, ESP_ERR_NVS_NOT_FOUND,
        custodyNamespace, readSharedContents, seedInventory,
        [](nvs_iterator_t* iterator) {
            return nvs_entry_find(SHARED_PARTITION, nullptr, NVS_TYPE_ANY, iterator);
        },
        nvs_entry_info, nvs_entry_next, nvs_release_iterator,
        [this]() { return hasNoLegacyNamespace(); });
    }

    bool hasNoLegacyNamespace() const {
        // IDF omits namespace declarations from key iteration. Even an empty
        // former custody namespace is evidence for staff reconciliation.
        nvs_handle_t legacy = 0;
        const esp_err_t status =
        nvs_open_from_partition(SHARED_PARTITION, custodyNamespace.c_str(), NVS_READONLY, &legacy);
        if (status == ESP_OK) nvs_close(legacy);
        return status == ESP_ERR_NVS_NOT_FOUND;
    }

    static bool canRegisterCustodyTail() {
        esp_partition_iterator_t iterator =
        esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, nullptr);
        if (iterator == nullptr) return false;
        do {
            const esp_partition_t* partition = esp_partition_get(iterator);
            if (partition == nullptr || !hasValidPartitionRange(*partition) ||
                std::strcmp(partition->label, CUSTODY_PARTITION) == 0 ||
                std::strcmp(partition->label, OWNER_PARTITION) == 0) {
                esp_partition_iterator_release(iterator);
                return false;
            }
            iterator = esp_partition_next(iterator);
        } while (iterator != nullptr);
        return true;
    }

    static esp_err_t registerCustodyTail(const esp_partition_t*& owner,
                                         const esp_partition_t*& storage) {
        using Esp32S3Custody::OWNER_SECTOR_SIZE;
        using Esp32S3Custody::TAIL_OFFSET;
        using Esp32S3Custody::TAIL_SIZE;
        if (esp_partition_get_main_flash_sector_size() != OWNER_SECTOR_SIZE ||
            !canRegisterCustodyTail()) {
            return ESP_ERR_INVALID_STATE;
        }

        // Reserve both disjoint pieces before writing anything; the SDK checks
        // flash bounds and overlap with every installed partition on this chip.
        const esp_err_t status = esp_partition_register_external(
        nullptr, TAIL_OFFSET, OWNER_SECTOR_SIZE, OWNER_PARTITION, ESP_PARTITION_TYPE_DATA,
        ESP_PARTITION_SUBTYPE_DATA_UNDEFINED, &owner);
        if (status != ESP_OK) return status;

        const esp_err_t storageStatus = esp_partition_register_external(
        nullptr, TAIL_OFFSET + OWNER_SECTOR_SIZE, TAIL_SIZE - OWNER_SECTOR_SIZE, CUSTODY_PARTITION,
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, &storage);
        if (storageStatus != ESP_OK) esp_partition_deregister_external(owner);
        return storageStatus;
    }

    esp_err_t mountCustodyTail(nvs_handle_t& handle) const {
        // Eight 66-entry guards and 32 nine-entry match slots use 816 entries.
        // With the signed objects and indexes, fewer than 900 entries are live.
        // At 29 used pages plus the spare, the least-live page has room to
        // copy its live entries and still accept a 66-entry guard.
        const esp_err_t status = nvs_flash_init_partition(CUSTODY_PARTITION);
        if (status != ESP_OK) return status;
        const esp_err_t openStatus = nvs_open_from_partition(
        CUSTODY_PARTITION, custodyNamespace.c_str(), NVS_READWRITE, &handle);
        if (openStatus != ESP_OK) nvs_flash_deinit_partition(CUSTODY_PARTITION);
        return openStatus;
    }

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
    const esp_partition_t* custodyStorage = nullptr;
    Esp32S3Custody::FlashState sharedFlashState = Esp32S3Custody::FlashState::UNREADABLE;
};
