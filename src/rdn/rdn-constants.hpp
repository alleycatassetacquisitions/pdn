#pragma once

#include <cstdint>

// --- W5500 wiring on the Waveshare ESP32-S3-ETH, the PoE-flavour stand-in ---
// A board with no W5500 on these pins simply reports no wired uplink.
constexpr int RDN_ETH_RESET_PIN = 9;
constexpr int RDN_ETH_INTERRUPT_PIN = 10;
constexpr int RDN_ETH_MOSI_PIN = 11;
constexpr int RDN_ETH_MISO_PIN = 12;
constexpr int RDN_ETH_CLOCK_PIN = 13;
constexpr int RDN_ETH_CHIP_SELECT_PIN = 14;

// --- Persistent storage ---
/** The RDN's preferences namespace; main registers it with the storage driver. */
constexpr const char* RDN_PREF_NAMESPACE = "rdn";
/** One byte: this node's id, 2 to 99. */
constexpr const char* RDN_NODE_ID_KEY = "node_id";
