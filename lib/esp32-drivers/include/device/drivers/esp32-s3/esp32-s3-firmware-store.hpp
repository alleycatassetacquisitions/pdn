#pragma once

#include <bootloader_common.h>
#include <esp_app_format.h>
#include <esp_image_format.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <spi_flash_mmap.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <tuple>

#include "device/drivers/driver-interface.hpp"
#include "device/drivers/logger.hpp"
#include "utils/simple-timer.hpp"

// Without rollback an image that boots then crashes or hangs stays installed.
#if !defined(CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE)
#error "firmware distribution requires CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE"
#endif

// Without it esp_ota_end checks only the hash, so any intact newer image installs.
#if !defined(CONFIG_SECURE_SIGNED_ON_UPDATE)
#error "firmware distribution requires CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT and CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT"
#endif

// The app description's build time orders images; without it nothing reads as newer.
#if !defined(CONFIG_APP_COMPILE_TIME_DATE)
#error "firmware distribution requires CONFIG_APP_COMPILE_TIME_DATE"
#endif

// A log-only watchdog leaves a hung image running instead of rolling it back.
#if !defined(CONFIG_ESP_TASK_WDT_PANIC)
#error "firmware distribution requires CONFIG_ESP_TASK_WDT_PANIC"
#endif

// Must outlast the slowest loop pass before the confirm; see sdkconfig.defaults.pdn.
#if CONFIG_ESP_TASK_WDT_TIMEOUT_S < 30
#error "firmware distribution requires CONFIG_ESP_TASK_WDT_TIMEOUT_S of at least 30"
#endif

/** OTA-partition store: IDF checks the signature in esp_ota_end; this adds the newer-build-time rule. */
class Esp32S3FirmwareStore : public FirmwareStoreDriverInterface {
public:
    /**
     * Construct on the main task, early in setup(): an unconfirmed image puts that task on the
     * task watchdog until the confirm, so a hang rolls the image back.
     */
    explicit Esp32S3FirmwareStore(const std::string& name)
        : FirmwareStoreDriverInterface(name) {
        runningPartition = esp_ota_get_running_partition();
        updatePartition = esp_ota_get_next_update_partition(nullptr);
        confirmation = readImageConfirmation();
        fallbackIsCompatible = hasCompatibleFallbacks();
        if (confirmation == ImageConfirmation::UNKNOWN || !fallbackIsCompatible) {
            LOG_W(TAG, "Custody disabled: boot confirmation or fallback compatibility is unknown");
        }
        guardingPendingImage =
        confirmation == ImageConfirmation::PENDING && esp_task_wdt_add(nullptr) == ESP_OK;
        if (confirmation == ImageConfirmation::PENDING && !guardingPendingImage) {
            LOG_E(TAG, "could not put the main task on the task watchdog");
        }
    }

    /**
     * Erases `length` bytes up front: esp_ota_write_with_offset never erases and chunks arrive
     * out of order.
     */
    bool beginWrite(const uint8_t* head, size_t headLength, size_t length) override {
        // esp_ota_begin reads a length of 0 as "erase the whole partition".
        if (updatePartition == nullptr || length == 0 || length > updatePartition->size ||
            headLength < APP_DESC_OFFSET + sizeof(esp_app_desc_t)) {
            return false;
        }
        esp_app_desc_t candidate{};
        std::memcpy(&candidate, head + APP_DESC_OFFSET, sizeof(candidate));
        if (!isNewer(candidate)) {
            return false;
        }
        const esp_err_t rc = esp_ota_begin(updatePartition, length, &otaHandle);
        if (rc != ESP_OK) {
            LOG_E(TAG, "esp_ota_begin failed: %s", esp_err_to_name(rc));
            otaHandle = 0;
            return false;
        }
        return true;
    }

    /** esp_ota_write_with_offset only: esp_ota_ops.h warns against mixing it with esp_ota_write. */
    bool writeAt(size_t offset, const uint8_t* data, size_t length) override {
        return esp_ota_write_with_offset(otaHandle, data, length, static_cast<uint32_t>(offset)) == ESP_OK;
    }

    /** esp_ota_end checks the signature; the app description decides the rest. */
    bool finishWrite() override {
        const esp_err_t rc = esp_ota_end(otaHandle);
        otaHandle = 0;
        esp_app_desc_t written{};
        bool accepted = rc == ESP_OK;
        if (!accepted) {
            LOG_E(TAG, "esp_ota_end refused the image: %s", esp_err_to_name(rc));
        } else {
            accepted = esp_ota_get_partition_description(updatePartition, &written) == ESP_OK &&
                       isNewer(written) && esp_ota_set_boot_partition(updatePartition) == ESP_OK;
        }
        if (!accepted) {
            makeUnbootable();
        }
        return accepted;
    }

    /** Releases the write and erases the first sector of what it wrote. */
    void abortWrite() override {
        if (otaHandle != 0) {
            esp_ota_abort(otaHandle);
            otaHandle = 0;
            makeUnbootable();
        }
    }

    /** The image as esptool built it, then the 4KB sector espsecure appends for the signature. */
    size_t getRunningImageLength() const override {
        const esp_partition_pos_t position = {runningPartition->address, runningPartition->size};
        esp_image_metadata_t metadata{};
        if (esp_image_get_metadata(&position, &metadata) != ESP_OK) {
            LOG_E(TAG, "could not read the running image's metadata");
            return 0;
        }
        return (metadata.image_len + SPI_FLASH_SEC_SIZE - 1) / SPI_FLASH_SEC_SIZE * SPI_FLASH_SEC_SIZE +
               SPI_FLASH_SEC_SIZE;
    }

    /** Reads directly from the running OTA partition. */
    bool readRunningImage(size_t offset, uint8_t* out, size_t length) const override {
        return runningPartition != nullptr && esp_partition_read(runningPartition, offset, out, length) == ESP_OK;
    }

    /** The ELF SHA-256 IDF embeds in every app description. */
    void getRunningImageId(uint8_t out[32]) const override {
        std::memcpy(out, esp_app_get_description()->app_elf_sha256, 32);
    }

    /** Nothing to set up beyond the constructor. */
    int initialize() override { return 0; }

    /** Enables custody only once the current boot and every bootable fallback are compatible. */
    bool canEnableCustody() const {
        return confirmation == ImageConfirmation::CONFIRMED && fallbackIsCompatible;
    }

    /** Feeds the watchdog while the image is pending; confirms it after PENDING_IMAGE_CONFIRM_MS of loop(). */
    void exec() override {
        if (confirmation != ImageConfirmation::PENDING) {
            return;
        }
        if (!confirmTimer.isRunning()) {
            confirmTimer.setTimer(PENDING_IMAGE_CONFIRM_MS);
        }
        if (!confirmTimer.expired()) {
            if (guardingPendingImage) {
                esp_task_wdt_reset();
            }
            return;
        }
        confirmation = esp_ota_mark_app_valid_cancel_rollback() == ESP_OK
                       ? readImageConfirmation()
                       : ImageConfirmation::UNKNOWN;
        if (confirmation != ImageConfirmation::CONFIRMED) {
            confirmation = ImageConfirmation::FAILED;
            LOG_E(TAG, "Could not verify image confirmation; custody remains disabled");
        }
        if (guardingPendingImage) {
            guardingPendingImage = false;
            esp_task_wdt_delete(nullptr);
        }
    }

    /** Restarts the device (esp_restart()); does not return. */
    void restart() override { esp_restart(); }

private:
    enum class ImageConfirmation { UNKNOWN, PENDING, CONFIRMED, FAILED };

    static bool isErased(const void* data, size_t size) {
        const uint8_t* bytes = static_cast<const uint8_t*>(data);
        return std::all_of(bytes, bytes + size, [](uint8_t value) { return value == 0xff; });
    }

    ImageConfirmation readImageConfirmation() const {
        const esp_partition_t* data =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, nullptr);
        esp_ota_select_entry_t selectors[2];
        if (runningPartition == nullptr || data == nullptr ||
            esp_partition_read(data, 0, &selectors[0], sizeof(selectors[0])) != ESP_OK ||
            esp_partition_read(data, data->erase_size, &selectors[1], sizeof(selectors[1])) !=
            ESP_OK) {
            return ImageConfirmation::UNKNOWN;
        }
        if (isErased(selectors, sizeof(selectors))) {
            // IDF tries factory first, then ota_0 on a newly provisioned table.
            const esp_partition_t* initial = esp_partition_find_first(
            ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, nullptr);
            if (initial == nullptr) {
                initial = esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                                   ESP_PARTITION_SUBTYPE_APP_OTA_0, nullptr);
            }
            return runningPartition == initial ? ImageConfirmation::CONFIRMED
                                               : ImageConfirmation::UNKNOWN;
        }
        const int active = bootloader_common_get_active_otadata(selectors);
        const unsigned count = esp_ota_get_app_partition_count();
        if (active < 0 || count == 0 || selectors[active].ota_seq == 0 ||
            (selectors[active].ota_seq - 1) % count + ESP_PARTITION_SUBTYPE_APP_OTA_MIN !=
            runningPartition->subtype) {
            return ImageConfirmation::UNKNOWN;
        }
        if (selectors[active].ota_state == ESP_OTA_IMG_PENDING_VERIFY)
            return ImageConfirmation::PENDING;
        if (selectors[active].ota_state == ESP_OTA_IMG_VALID) return ImageConfirmation::CONFIRMED;
        return ImageConfirmation::UNKNOWN;
    }

    static bool hasCustodyFormat(const esp_app_desc_t& descriptor) {
        constexpr char PROJECT[] = "pdn-custody-v2";
        return std::memcmp(descriptor.project_name, PROJECT, sizeof(PROJECT)) == 0;
    }

    bool hasCompatibleFallbacks() const {
        esp_partition_iterator_t iterator =
        esp_partition_find(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, nullptr);
        while (iterator != nullptr) {
            const esp_partition_t* partition = esp_partition_get(iterator);
            if (partition != runningPartition) {
                esp_image_header_t header;
                esp_app_desc_t descriptor;
                const bool knownEmpty =
                esp_partition_read(partition, 0, &header, sizeof(header)) == ESP_OK &&
                isErased(&header, sizeof(header));
                if (!knownEmpty &&
                    (esp_ota_get_partition_description(partition, &descriptor) != ESP_OK ||
                     !hasCustodyFormat(descriptor))) {
                    esp_partition_iterator_release(iterator);
                    return false;
                }
            }
            iterator = esp_partition_next(iterator);
        }
        return runningPartition != nullptr;
    }

    // The bootloader checks no signature and falls back to any loadable slot,
    // so a refused or abandoned image must not stay intact.
    void makeUnbootable() { esp_partition_erase_range(updatePartition, 0, SPI_FLASH_SEC_SIZE); }

    static constexpr size_t APP_DESC_OFFSET = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);

    static bool isNewer(const esp_app_desc_t& candidate) {
        return candidate.magic_word == ESP_APP_DESC_MAGIC_WORD && hasCustodyFormat(candidate) &&
               builtAfter(candidate, *esp_app_get_description());
    }

    // Stamps are UTC: firmware_commit_hash.py sets SOURCE_DATE_EPOCH.
    static bool builtAfter(const esp_app_desc_t& later, const esp_app_desc_t& earlier) {
        std::tm a{};
        std::tm b{};
        if (!parseBuildTime(later, a) || !parseBuildTime(earlier, b)) {
            return false;
        }
        return std::tie(a.tm_year, a.tm_mon, a.tm_mday, a.tm_hour, a.tm_min, a.tm_sec) >
               std::tie(b.tm_year, b.tm_mon, b.tm_mday, b.tm_hour, b.tm_min, b.tm_sec);
    }

    // __DATE__ and __TIME__ as IDF records them: "Oct 14 2026" and "07:33:16".
    static bool parseBuildTime(const esp_app_desc_t& desc, std::tm& out) {
        char text[sizeof(desc.date) + sizeof(desc.time) + 2];
        std::snprintf(text, sizeof(text), "%.*s %.*s", static_cast<int>(sizeof(desc.date)), desc.date,
                      static_cast<int>(sizeof(desc.time)), desc.time);
        return strptime(text, "%b %d %Y %H:%M:%S", &out) != nullptr;
    }

    // Counted from the first loop() pass so the setup() splash cannot use it up.
    static constexpr unsigned long PENDING_IMAGE_CONFIRM_MS = 10000;

    static constexpr const char* TAG = "Esp32S3FirmwareStore";

    const esp_partition_t* runningPartition = nullptr;
    const esp_partition_t* updatePartition = nullptr;
    // 0 means no write is open; IDF handles start at 1.
    esp_ota_handle_t otaHandle = 0;
    SimpleTimer confirmTimer;
    ImageConfirmation confirmation = ImageConfirmation::UNKNOWN;
    bool fallbackIsCompatible = false;
    bool guardingPendingImage = false;
};
