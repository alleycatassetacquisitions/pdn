#pragma once

#include <cstdio>
#include <string>
#include <vector>

#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "device/drivers/driver-interface.hpp"
#include "device/drivers/logger.hpp"
#include "device/drivers/pn532-frame.hpp"

struct Pn532Pins {
    int clock;
    int miso;
    int mosi;
    int chipSelect;
};

/**
 * A PN532 NFC reader on SPI, such as the Elechouse NFC Module V3 with its
 * switches set to SPI. Readiness is polled over the bus, so the module's IRQ and
 * RSTO pins stay unconnected.
 *
 * Scanning never waits: exec() starts a scan and collects the answer on a later
 * pass. A reader that stops answering is tried again every RETRY_MS.
 */
class Pn532SpiDriver : public NfcDriverInterface {
public:
    /** Pins are the board's wiring; nothing is driven until initialize(). */
    Pn532SpiDriver(const std::string& name, const Pn532Pins& pins)
        : NfcDriverInterface(name)
        , pins(pins) {}

    /** Opens the bus and looks for the reader. -1 when none answers; exec() keeps looking. */
    int initialize() override {
        spi_bus_config_t bus = {};
        bus.miso_io_num = pins.miso;
        bus.mosi_io_num = pins.mosi;
        bus.sclk_io_num = pins.clock;
        bus.quadwp_io_num = -1;
        bus.quadhd_io_num = -1;
        if (spi_bus_initialize(SPI_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) {
            LOG_E(TAG, "SPI bus init failed");
            return -1;
        }
        // The chip select is driven by hand: waking the chip takes holding it low for longer
        // than the SPI peripheral can.
        const gpio_num_t select = static_cast<gpio_num_t>(pins.chipSelect);
        gpio_set_level(select, 1);
        gpio_set_direction(select, GPIO_MODE_OUTPUT);

        spi_device_interface_config_t config = {};
        config.mode = 0;
        config.clock_speed_hz = SPI_CLOCK_HZ;
        config.spics_io_num = -1;
        config.queue_size = 1;
        config.flags = SPI_DEVICE_BIT_LSBFIRST;
        if (spi_bus_add_device(SPI_HOST, &config, &device) != ESP_OK) {
            LOG_E(TAG, "SPI device init failed");
            device = nullptr;
            return -1;
        }
        if (!connect()) {
            LOG_W(TAG, "no PN532 answered; check its power, wiring and SPI switches");
            return -1;
        }
        return 0;
    }

    /** Moves the scan along, or looks again for a reader that is not answering. */
    void exec() override {
        if (device == nullptr) return;
        const uint32_t now = nowMs();
        if (!ready) {
            if (now - lastAttemptMs >= RETRY_MS) connect();
            return;
        }
        if (phase != Phase::IDLE) {
            advanceScan();
        } else if (now - lastScanMs >= SCAN_INTERVAL_MS) {
            lastScanMs = now;
            // One target at 106 kbit/s, ISO 14443A.
            send({LIST_PASSIVE_TARGET, 0x01, 0x00});
        }
    }

    /** True from a successful setup until a command goes unanswered. */
    bool isReady() override { return ready; }

    /** The tag as of the last finished scan. */
    NfcTag getTag() override { return tag; }

    /** See NfcInterface; also false when no tag is on the reader. */
    bool readPages(uint8_t page, PageData& data) override {
        std::vector<uint8_t> reply;
        if (!exchange({TAG_READ, page}, reply) || reply.size() < data.size()) return false;
        for (size_t i = 0; i < data.size(); i++) data[i] = reply[i];
        return true;
    }

    /** See NfcInterface; also false when no tag is on the reader. */
    bool writePage(uint8_t page, const Page& data) override {
        if (page < FIRST_USER_PAGE) {
            LOG_E(TAG, "refused to write page %u, which can lock the tag for good", page);
            return false;
        }
        std::vector<uint8_t> reply;
        return exchange({TAG_WRITE, page, data[0], data[1], data[2], data[3]}, reply);
    }

    /** See NfcInterface. */
    bool readBlock(uint8_t block, PageData& data, const Key& key) override {
        return authenticate(block, key) && readPages(block, data);
    }

    /** See NfcInterface. */
    bool writeBlock(uint8_t block, const PageData& data, const Key& key) override {
        if (!isClassicDataBlock(block)) {
            LOG_E(TAG, "refused to write block %u, which is not a data block", block);
            return false;
        }
        if (!authenticate(block, key)) return false;
        std::vector<uint8_t> command = {CLASSIC_WRITE, block};
        command.insert(command.end(), data.begin(), data.end());
        std::vector<uint8_t> reply;
        return exchange(command, reply);
    }

private:
    static constexpr const char* TAG = "NFC";
    static constexpr spi_host_device_t SPI_HOST = SPI2_HOST;
    static constexpr int SPI_CLOCK_HZ = 1000 * 1000;
    static constexpr uint32_t SCAN_INTERVAL_MS = 200;
    static constexpr uint32_t REPLY_TIMEOUT_MS = 100;
    static constexpr uint32_t RETRY_MS = 5000;
    /** A tag can skip one scan while it sits on the reader. */
    static constexpr uint8_t MISSES_UNTIL_GONE = 2;
    /** Longer than any reply to the commands used here. */
    static constexpr size_t REPLY_SIZE = 40;

    // The first byte of each SPI transfer.
    static constexpr uint8_t SPI_WRITE = 0x01;
    static constexpr uint8_t SPI_STATUS = 0x02;
    static constexpr uint8_t SPI_READ = 0x03;

    static constexpr uint8_t GET_FIRMWARE_VERSION = 0x02;
    static constexpr uint8_t SAM_CONFIGURATION = 0x14;
    static constexpr uint8_t RF_CONFIGURATION = 0x32;
    static constexpr uint8_t DATA_EXCHANGE = 0x40;
    static constexpr uint8_t LIST_PASSIVE_TARGET = 0x4A;
    static constexpr uint8_t TAG_READ = 0x30;
    static constexpr uint8_t TAG_WRITE = 0xA2;
    static constexpr uint8_t CLASSIC_AUTH_KEY_A = 0x60;
    static constexpr uint8_t CLASSIC_WRITE = 0xA0;

    enum class Phase { IDLE, AWAITING_ACK, AWAITING_REPLY };
    enum class Progress { WAITING, DONE, FAILED };

    static uint32_t nowMs() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

    void select(bool active) {
        gpio_set_level(static_cast<gpio_num_t>(pins.chipSelect), active ? 0 : 1);
    }

    /** Sends `bytes` and returns what came back while they went out. */
    std::vector<uint8_t> transfer(const std::vector<uint8_t>& bytes) {
        std::vector<uint8_t> received(bytes.size());
        spi_transaction_t transaction = {};
        transaction.length = bytes.size() * 8;
        transaction.tx_buffer = bytes.data();
        transaction.rx_buffer = received.data();
        select(true);
        const esp_err_t status = spi_device_polling_transmit(device, &transaction);
        select(false);
        if (status != ESP_OK) received.assign(bytes.size(), 0);
        return received;
    }

    bool hasAnswer() { return (transfer({SPI_STATUS, 0x00})[1] & 0x01) != 0; }

    std::vector<uint8_t> receive(size_t size) {
        std::vector<uint8_t> bytes(size + 1, 0x00);
        bytes[0] = SPI_READ;
        bytes = transfer(bytes);
        bytes.erase(bytes.begin());
        return bytes;
    }

    void send(const std::vector<uint8_t>& command) {
        std::vector<uint8_t> frame = Pn532Frame::encode(command);
        frame.insert(frame.begin(), SPI_WRITE);
        transfer(frame);
        sentCommand = command[0];
        sentAtMs = nowMs();
        phase = Phase::AWAITING_ACK;
    }

    /** Moves the command in flight along, without waiting. */
    Progress advance(std::vector<uint8_t>& payload) {
        if (!hasAnswer()) {
            if (nowMs() - sentAtMs < REPLY_TIMEOUT_MS) return Progress::WAITING;
            phase = Phase::IDLE;
            return Progress::FAILED;
        }
        if (phase == Phase::AWAITING_ACK) {
            if (Pn532Frame::isAck(receive(Pn532Frame::ACK_SIZE))) {
                phase = Phase::AWAITING_REPLY;
                return Progress::WAITING;
            }
            phase = Phase::IDLE;
            return Progress::FAILED;
        }
        phase = Phase::IDLE;
        return Pn532Frame::decode(receive(REPLY_SIZE), sentCommand, payload) ? Progress::DONE
                                                                             : Progress::FAILED;
    }

    /** Sends a command and waits for its reply, REPLY_TIMEOUT_MS at most. */
    bool request(const std::vector<uint8_t>& command, std::vector<uint8_t>& payload) {
        send(command);
        Progress progress = Progress::WAITING;
        while ((progress = advance(payload)) == Progress::WAITING) vTaskDelay(1);
        return progress == Progress::DONE;
    }

    /** Wakes the reader and sets it up. */
    bool connect() {
        lastAttemptMs = nowMs();
        select(true);
        vTaskDelay(pdMS_TO_TICKS(3));
        select(false);
        // Ends any command the reader was still busy with, as after a restart of this board.
        std::vector<uint8_t> abort(Pn532Frame::ACK, Pn532Frame::ACK + Pn532Frame::ACK_SIZE);
        abort.insert(abort.begin(), SPI_WRITE);
        transfer(abort);
        vTaskDelay(pdMS_TO_TICKS(2));

        std::vector<uint8_t> version;
        std::vector<uint8_t> ignored;
        if (!request({GET_FIRMWARE_VERSION}, version) || version.size() < 3) return false;
        // Normal mode: the security module is not used.
        if (!request({SAM_CONFIGURATION, 0x01, 0x00, 0x01}, ignored)) return false;
        // One retry per scan. The default is to look for ever.
        if (!request({RF_CONFIGURATION, 0x05, 0xFF, 0x01, 0x01}, ignored)) return false;
        ready = true;
        LOG_I(TAG, "PN5%02X ready, firmware %u.%u", version[0], version[1], version[2]);
        return true;
    }

    void disconnect() {
        LOG_W(TAG, "the PN532 stopped answering");
        ready = false;
        tag = NfcTag();
        misses = 0;
        lastAttemptMs = nowMs();
    }

    void advanceScan() {
        std::vector<uint8_t> payload;
        switch (advance(payload)) {
            case Progress::WAITING: break;
            case Progress::FAILED: disconnect(); break;
            case Progress::DONE: onScanned(Pn532Frame::tagFromListReply(payload)); break;
        }
    }

    void onScanned(const NfcTag& found) {
        if (found.uidLength == 0) {
            if (tag.uidLength != 0 && ++misses >= MISSES_UNTIL_GONE) {
                LOG_I(TAG, "tag removed");
                tag = NfcTag();
                misses = 0;
            }
            return;
        }
        misses = 0;
        if (found == tag) return;
        tag = found;
        char text[2 * 10 + 1] = {};
        for (size_t i = 0; i < tag.uidLength; i++) {
            std::snprintf(text + 2 * i, 3, "%02X", tag.uid[i]);
        }
        LOG_I(TAG, "tag %s, SAK %02X", text, tag.sak);
    }

    /** Opens a MIFARE Classic block's sector. Each scan closes it again. */
    bool authenticate(uint8_t block, const Key& key) {
        finishScan();
        if (!tag.isClassic()) return false;
        std::vector<uint8_t> command = {CLASSIC_AUTH_KEY_A, block};
        command.insert(command.end(), key.begin(), key.end());
        // The last four bytes of the UID.
        command.insert(command.end(), tag.uid.begin() + tag.uidLength - 4,
                       tag.uid.begin() + tag.uidLength);
        std::vector<uint8_t> reply;
        return exchange(command, reply);
    }

    /** The reader takes one command at a time, so a scan under way is waited out. */
    void finishScan() {
        while (phase != Phase::IDLE) {
            advanceScan();
            if (phase != Phase::IDLE) vTaskDelay(1);
        }
    }

    /** One command to the tag itself; `reply` is what the tag sent back. */
    bool exchange(const std::vector<uint8_t>& tagCommand, std::vector<uint8_t>& reply) {
        finishScan();
        // After a missed scan the reader holds no tag to talk to.
        if (!ready || tag.uidLength == 0 || misses != 0) return false;
        std::vector<uint8_t> command = {DATA_EXCHANGE, 0x01};
        command.insert(command.end(), tagCommand.begin(), tagCommand.end());
        if (!request(command, reply)) {
            disconnect();
            return false;
        }
        // The first byte is the reader's error code.
        if (reply.empty() || (reply[0] & 0x3F) != 0) return false;
        reply.erase(reply.begin());
        return true;
    }

    const Pn532Pins pins;
    spi_device_handle_t device = nullptr;
    Phase phase = Phase::IDLE;
    uint8_t sentCommand = 0;
    uint32_t sentAtMs = 0;
    uint32_t lastScanMs = 0;
    uint32_t lastAttemptMs = 0;
    bool ready = false;
    NfcTag tag;
    uint8_t misses = 0;
};
