#pragma once

#include <cstdint>

#ifdef LDN_BOARD
// --- Elechouse NFC Module V3 (PN532) on a reused PDN brain board ---
// All four are on CN1, the old screen connector. CN1 carries no power: the
// module takes 3.3 V and ground from the power board. Pin 1 is the end nearest
// the ESP32, found by probing a real board. Wire colours are the PDN's own cable.
constexpr int RDN_NFC_MISO_PIN = 11;         // CN1 pin 1, black, was the screen's SDIN
constexpr int RDN_NFC_CHIP_SELECT_PIN = 12;  // CN1 pin 2, red, was SCLK
constexpr int RDN_NFC_CLOCK_PIN = 10;        // CN1 pin 5, orange, was CS
constexpr int RDN_NFC_MOSI_PIN = 13;         // CN1 pin 6, green, was LED_D2

// --- The two jacks, as a PDN uses them. A station works on either, both ways round ---
constexpr uint8_t RDN_OUTPUT_JACK_TX_PIN = 39;
constexpr uint8_t RDN_OUTPUT_JACK_RX_PIN = 38;
constexpr uint8_t RDN_INPUT_JACK_TX_PIN = 40;
constexpr uint8_t RDN_INPUT_JACK_RX_PIN = 41;
#else
// --- W5500 wiring on the Waveshare ESP32-S3-ETH, the PoE-flavour stand-in ---
// A board with no W5500 on these pins simply reports no wired uplink.
constexpr int RDN_ETH_RESET_PIN = 9;
constexpr int RDN_ETH_INTERRUPT_PIN = 10;
constexpr int RDN_ETH_MOSI_PIN = 11;
constexpr int RDN_ETH_MISO_PIN = 12;
constexpr int RDN_ETH_CLOCK_PIN = 13;
constexpr int RDN_ETH_CHIP_SELECT_PIN = 14;

// --- SSD1309 OLED, 4-wire SPI ---
// Clear of the W5500's pins above, which are also the pins the PDN and FDN use
// for their displays. The same numbers fit an ESP32-S3 dev kit.
constexpr uint8_t RDN_DISPLAY_CLOCK_PIN = 42;
constexpr uint8_t RDN_DISPLAY_MOSI_PIN = 41;
constexpr uint8_t RDN_DISPLAY_RESET_PIN = 40;
constexpr uint8_t RDN_DISPLAY_DC_PIN = 39;
constexpr uint8_t RDN_DISPLAY_CHIP_SELECT_PIN = 47;
#endif

// --- Persistent storage ---
/** The RDN's preferences namespace; main registers it with the storage driver. */
constexpr const char* RDN_PREF_NAMESPACE = "rdn";
/** One byte: this node's id, 2 to 99. */
constexpr const char* RDN_NODE_ID_KEY = "node_id";
/** Decimal text: how many times this board has booted. */
constexpr const char* RDN_BOOT_COUNT_KEY = "boots";
/** Hex text: the last alleycat.rdn.RdnConfig message the node applied. */
constexpr const char* RDN_CONFIG_KEY = "config";
