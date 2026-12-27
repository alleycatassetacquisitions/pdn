//
// Created by Elli Furedy on 10/9/2024.
//

#pragma once

#include "device/drivers/driver-interface.hpp"
#include "device/drivers/logger.hpp"
#include "protocol-constants.hpp"

#include <driver/gpio.h>
#include <driver/uart.h>
#include <hal/uart_ll.h>
#include <array>
#include <string>

/**
 * One serial jack on a UART peripheral.
 *
 * The three jacks below differ only in which UART and which role, so the behaviour
 * lives here once. exec() drains the jack to whichever callback is set: raw bytes
 * when one is registered, otherwise whole strings. peek() exists only because
 * HWSerialWrapper declares it.
 */
class Esp32s3SerialJack : public SerialDriverInterface {
public:
    /**
     * Binds this jack to a UART. The UART peripheral is fixed per jack by the subclasses below.
     */
    Esp32s3SerialJack(const std::string& name, uart_port_t uartPort, const char* logTag,
                      uint8_t txPin, uint8_t rxPin)
        : SerialDriverInterface(name)
        , uartPort(uartPort)
        , logTag(logTag)
        , txPin(txPin)
        , rxPin(rxPin) {}

    /**
     * Drops both callbacks and releases the UART so the jack can be reopened.
     */
    ~Esp32s3SerialJack() override {
        stringCallback = nullptr;
        byteCallback = nullptr;
        if (uart_is_driver_installed(uartPort)) {
            uart_driver_delete(uartPort);
        }
    }

    /**
     * Opens the UART with the jack's signalling: 19200 8N1, both lines inverted.
     */
    int initialize() override {
        gpio_reset_pin(static_cast<gpio_num_t>(txPin));
        gpio_reset_pin(static_cast<gpio_num_t>(rxPin));

        uart_config_t config = {};
        config.baud_rate = BAUDRATE;
        config.data_bits = UART_DATA_8_BITS;
        config.parity = UART_PARITY_DISABLE;
        config.stop_bits = UART_STOP_BITS_1;
        config.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
        // Resolves to APB. Either clock divides to within a baud of 19200, so the
        // choice matters only across a light-sleep wake, which nothing here enters.
        config.source_clk = UART_SCLK_DEFAULT;

        // 256-byte receive ring, no transmit ring: a write returns once its last
        // bytes are in the hardware FIFO.
        if (uart_driver_install(uartPort, RX_BUFFER_BYTES, 0, 0, nullptr, 0) != ESP_OK) {
            LOG_E(logTag, "uart_driver_install failed");
            return -1;
        }
        if (uart_param_config(uartPort, &config) != ESP_OK) {
            LOG_E(logTag, "uart_param_config failed");
            return -1;
        }
        if (uart_set_pin(uartPort, txPin, rxPin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) !=
            ESP_OK) {
            LOG_E(logTag, "uart_set_pin failed");
            return -1;
        }
        // The jack drives an inverted line, so without this the UART reads
        // nothing but noise.
        if (uart_set_line_inverse(uartPort, UART_SIGNAL_TXD_INV | UART_SIGNAL_RXD_INV) != ESP_OK) {
            LOG_E(logTag, "uart_set_line_inverse failed");
            return -1;
        }
        return 0;
    }

    /**
     * Drains the jack: each byte to the byte callback when one is set, otherwise
     * whole frames to the string callback, one per STRING_START seen.
     */
    void exec() override {
        while (available() > 0) {
            int incomingChar = read();
            // Byte mode routes each RX byte to the byte callback (HELLO framing)
            // and skips string assembly; the two are mutually exclusive per jack.
            if (byteCallback) {
                byteCallback(static_cast<uint8_t>(incomingChar));
                continue;
            }
            if (incomingChar == STRING_START) {
                std::string receivedString = readStringUntil(STRING_TERM);
                LOG_D(logTag, "Received: '%s' (len=%d)", receivedString.c_str(), receivedString.length());
                if (stringCallback) {
                    stringCallback(receivedString);
                }
            }
        }
    }

    /** Free space in the transmit FIFO; there is no transmit ring buffer. */
    int availableForWrite() override {
        return static_cast<int>(uart_ll_get_txfifo_len(UART_LL_GET_HW(uartPort)));
    }

    /**
     * Buffered received bytes, including one held back by peek().
     */
    int available() override {
        size_t buffered = 0;
        uart_get_buffered_data_len(uartPort, &buffered);
        return static_cast<int>(buffered) + (peeked >= 0 ? 1 : 0);
    }

    /**
     * Next byte without consuming it. The UART driver has no peek of its own,
     * so the byte is read and held here until read() takes it.
     */
    int peek() override {
        if (peeked < 0) {
            peeked = readByte(0);
        }
        return peeked;
    }

    int read() override {
        if (peeked >= 0) {
            int value = peeked;
            peeked = -1;
            return value;
        }
        return readByte(0);
    }

    /**
     * Reads up to the terminator, which is consumed and left out of the result.
     * The timeout is per byte, so a frame arriving slowly is still assembled
     * whole.
     */
    std::string readStringUntil(char terminator) override {
        std::string result;
        int c = readWithTimeout();
        while (c >= 0 && static_cast<char>(c) != terminator) {
            result += static_cast<char>(c);
            c = readWithTimeout();
        }
        return result;
    }

    /** Writes a single byte to the UART. */
    void print(char msg) override { uart_write_bytes(uartPort, &msg, 1); }

    void println(char* msg) override {
        println(std::string(msg));
    }

    void println(const std::string& msg) override {
        uart_write_bytes(uartPort, msg.data(), msg.size());
        uart_write_bytes(uartPort, "\r\n", 2);
    }

    /** Blocks until the UART transmit FIFO drains. */
    void flush() override { uart_wait_tx_done(uartPort, portMAX_DELAY); }

    void setStringCallback(const SerialStringCallback& callback) override {
        stringCallback = callback;
    }

    /** Routes RX bytes to the byte callback in exec(); see HWSerialWrapper. */
    void setByteCallback(const SerialByteCallback& callback) override {
        byteCallback = callback;
    }

protected:
    /**
     * Moves the jack to other pins and drops what it had buffered. The old pins
     * become inputs. With `sends` false the transmit pin is left an input too.
     */
    void moveTo(uint8_t newTxPin, uint8_t newRxPin, bool sends) {
        gpio_reset_pin(static_cast<gpio_num_t>(txPin));
        gpio_reset_pin(static_cast<gpio_num_t>(rxPin));
        txPin = newTxPin;
        rxPin = newRxPin;
        gpio_reset_pin(static_cast<gpio_num_t>(txPin));
        gpio_reset_pin(static_cast<gpio_num_t>(rxPin));
        if (uart_set_pin(uartPort, sends ? txPin : UART_PIN_NO_CHANGE, rxPin, UART_PIN_NO_CHANGE,
                         UART_PIN_NO_CHANGE) != ESP_OK) {
            LOG_E(logTag, "uart_set_pin failed");
        }
        peeked = -1;
        uart_flush_input(uartPort);
    }

private:
    int readByte(uint32_t timeoutMs) {
        uint8_t byte = 0;
        int read = uart_read_bytes(uartPort, &byte, 1, pdMS_TO_TICKS(timeoutMs));
        return read == 1 ? byte : -1;
    }

    int readWithTimeout() {
        if (peeked >= 0) {
            int value = peeked;
            peeked = -1;
            return value;
        }
        return readByte(READ_TIMEOUT_MS);
    }

    static constexpr int RX_BUFFER_BYTES = 256;
    static constexpr uint32_t READ_TIMEOUT_MS = 100;

    uart_port_t uartPort;
    const char* logTag;
    SerialStringCallback stringCallback;
    SerialByteCallback byteCallback;
    int peeked = -1;
    uint8_t txPin;
    uint8_t rxPin;
};

class Esp32s3SerialOut : public Esp32s3SerialJack {
public:
    /**
     * The output jack, on UART1.
     */
    explicit Esp32s3SerialOut(const std::string& name, uint8_t txPin, uint8_t rxPin)
        : Esp32s3SerialJack(name, UART_NUM_1, "SERIAL1", txPin, rxPin) {}
};

class Esp32s3SerialIn : public Esp32s3SerialJack {
public:
    /**
     * The input jack, on UART2.
     */
    explicit Esp32s3SerialIn(const std::string& name, uint8_t txPin, uint8_t rxPin)
        : Esp32s3SerialJack(name, UART_NUM_2, "SERIAL2", txPin, rxPin) {}
};

/**
 * A registration station's jacks, on UART1: either jack of a PDN brain board, with
 * its two lines either way round. Which of a PDN's jacks the cable ends in decides
 * which line the PDN sends on, and two devices must not drive the same one.
 */
class Esp32s3StationJack : public Esp32s3SerialJack {
public:
    /** The transmit and receive pins of one wiring. */
    struct Wiring {
        uint8_t txPin;
        uint8_t rxPin;
    };

    /** Takes the pins of the two jacks; each is tried both ways round. */
    Esp32s3StationJack(const std::string& name, Wiring outputJack, Wiring inputJack)
        : Esp32s3SerialJack(name, UART_NUM_1, "STATION_JACK", outputJack.txPin, outputJack.rxPin)
        , wirings{outputJack,
                  {outputJack.rxPin, outputJack.txPin},
                  inputJack,
                  {inputJack.rxPin, inputJack.txPin}} {}

    /** Opens the UART listening on the first wiring: nothing is sent until startSending(). */
    int initialize() override {
        const int result = Esp32s3SerialJack::initialize();
        if (result == 0) listenOn(current);
        return result;
    }

    /** Both jacks, both ways round. */
    size_t wiringCount() const override { return wirings.size(); }

    /** Listens on one wiring; every other pin stays an input. */
    void listenOn(size_t wiring) override {
        current = wiring % wirings.size();
        moveTo(wirings[current].txPin, wirings[current].rxPin, false);
    }

    /** Drives the transmit pin of the wiring listened on. */
    void startSending() override {
        moveTo(wirings[current].txPin, wirings[current].rxPin, true);
    }

private:
    std::array<Wiring, 4> wirings;
    size_t current = 0;
};

// Secondary input jack — uses UART1, the same peripheral as SerialOut, only one
// active at a time. FDN devices have two input jacks and no output jack, so
// UART1 is available for a second input.
class Esp32s3SerialInSecondary : public Esp32s3SerialJack {
public:
    /**
     * The FDN's second input jack, sharing UART1 with the output jack.
     */
    explicit Esp32s3SerialInSecondary(const std::string& name, uint8_t txPin, uint8_t rxPin)
        : Esp32s3SerialJack(name, UART_NUM_1, "SERIAL1_SEC", txPin, rxPin) {}
};
