#include <cstdlib>
#include <string>

#include <esp_log.h>
#include <esp_system.h>
#include <nvs_flash.h>

#include "device/drivers/esp32-s3/esp32-s3-logger-driver.hpp"
#include "device/drivers/esp32-s3/esp32-s3-clock-driver.hpp"
#include "device/drivers/esp32-s3/esp32-s3-prefs-driver.hpp"
#include "device/drivers/esp32-s3/esp-now-driver.hpp"
#include "device/drivers/esp32-s3/esp32-s3-tree-mesh-driver.hpp"
#include "device/drivers/esp32-s3/esp-mqtt-client-driver.hpp"
#include "device/drivers/esp32-s3/esp32-s3-sntp-driver.hpp"
#ifdef LDN_BOARD
#include "device/drivers/esp32-s3/pn532-spi-driver.hpp"
#include "device/drivers/esp32-s3/esp32-s3-serial-driver.hpp"
#else
#include "device/drivers/esp32-s3/w5500-ethernet-driver.hpp"
#include "device/drivers/esp32-s3/ssd1309-u8g2-driver.hpp"
#endif

#include "rdn-constants.hpp"
#include "utils/simple-timer.hpp"
#include "device/drivers/logger.hpp"
#include "device/rdn.hpp"
#include "apps/rdn-app-ids.hpp"
#include "apps/backhaul/backhaul.hpp"

#define TAG "RDN"

// Mesh passphrase and broker address - injected at compile time from
// wifi_credentials.ini ([rdn_mesh]). See wifi_credentials.ini.example.
#ifndef RDN_MESH_PASSWORD
#error "RDN_MESH_PASSWORD not defined. Set [rdn_mesh] PASSWORD in wifi_credentials.ini"
#endif
#ifndef RDN_BROKER_URI
#error "RDN_BROKER_URI not defined. Set [rdn_mesh] BROKER_URI in wifi_credentials.ini"
#endif
// The time server a node asks until its config names one. A build may set it
// (-DRDN_TIME_SERVER='"192.168.1.20"'); with none, a node first syncs once its
// config arrives, and from boot after that, since the config is kept.
#ifndef RDN_TIME_SERVER
#define RDN_TIME_SERVER ""
#endif
// 0 means "use the id this board already stored".
#ifndef RDN_NODE_ID
#define RDN_NODE_ID 0
#endif

// The passphrase in wifi_credentials.ini.example is public. A node built with
// it would let anyone onto its access point and through it to the wired network.
constexpr bool sameText(const char* left, const char* right) {
    return *left == *right && (*left == '\0' || sameText(left + 1, right + 1));
}
static_assert(!sameText(RDN_MESH_PASSWORD, "change-this-passphrase"),
              "Set a real [rdn_mesh] PASSWORD in wifi_credentials.ini");
// Anyone in range can record a child joining and then guess the passphrase
// offline, so it has to be long. WPA2 allows up to 63 characters.
static_assert(sizeof(RDN_MESH_PASSWORD) - 1 >= 16 && sizeof(RDN_MESH_PASSWORD) - 1 <= 63,
              "The [rdn_mesh] PASSWORD must be 16 to 63 characters");

Esp32S3Logger* loggerDriver = nullptr;
Esp32S3Clock* clockDriver = nullptr;
Esp32S3PrefsDriver* storageDriver = nullptr;
EspNowDriver* peerCommsDriver = nullptr;
Esp32S3TreeMeshDriver* meshDriver = nullptr;
EspMqttClientDriver* mqttDriver = nullptr;
Esp32S3SntpDriver* timeSyncDriver = nullptr;
#ifdef LDN_BOARD
Pn532SpiDriver* nfcDriver = nullptr;
Esp32s3StationJack* pdnJackDriver = nullptr;
#else
W5500EthernetDriver* uplinkDriver = nullptr;
SSD1309U8G2Driver* displayDriver = nullptr;
#endif

RDN* rdn = nullptr;

// A build that names an id stamps it on the board; a build that names none
// runs with whatever the board was stamped with. One image then serves every
// node once each has been stamped.
static uint8_t resolveNodeId(StorageInterface& storage) {
    // "+ 0" so a build with RDN_NODE_ID defined but empty still reads as 0.
    uint8_t nodeId = RDN_NODE_ID + 0;
    if (nodeId != 0) {
        storage.writeUChar(RDN_PREF_NAMESPACE, RDN_NODE_ID_KEY, nodeId);
    } else {
        nodeId = storage.readUChar(RDN_PREF_NAMESPACE, RDN_NODE_ID_KEY, 0);
    }
    return nodeId;
}

// Counts this boot and returns the new total, so a status report can tell a
// reboot from a reconnect. A board with no count yet starts at 1.
static uint32_t countBoot(StorageInterface& storage) {
    const std::string stored = storage.read(RDN_PREF_NAMESPACE, RDN_BOOT_COUNT_KEY, "0");
    const uint32_t boots = static_cast<uint32_t>(std::strtoul(stored.c_str(), nullptr, 10)) + 1;
    storage.write(RDN_PREF_NAMESPACE, RDN_BOOT_COUNT_KEY, std::to_string(boots));
    return boots;
}

static void setup() {
    const esp_err_t nvsStatus = nvs_flash_init();
    if (nvsStatus != ESP_OK) {
        // Before the logger driver exists, so straight to the IDF log.
        ESP_LOGE(TAG, "nvs_flash_init failed: %s", esp_err_to_name(nvsStatus));
    }

    // Construct platform drivers first - logging and timers depend on these.
    loggerDriver = new Esp32S3Logger(LOGGER_DRIVER_NAME);
    clockDriver = new Esp32S3Clock(PLATFORM_CLOCK_DRIVER_NAME);
    g_logger = loggerDriver;
    SimpleTimer::setPlatformClock(clockDriver);

    storageDriver = new Esp32S3PrefsDriver(STORAGE_DRIVER_NAME, {RDN_PREF_NAMESPACE});
    peerCommsDriver = EspNowDriver::CreateEspNowManager(PEER_COMMS_DRIVER_NAME);
    // The mesh driver owns the Wi-Fi interface; ESP-NOW rides it.
    peerCommsDriver->setSharedRadio(true);
    meshDriver = new Esp32S3TreeMeshDriver(MESH_DRIVER_NAME, RDN_MESH_PASSWORD);
    mqttDriver = new EspMqttClientDriver(MQTT_CLIENT_DRIVER_NAME);
#ifdef LDN_BOARD
    // No Ethernet and no screen: their pins are the NFC reader's and the jacks' here.
    nfcDriver =
    new Pn532SpiDriver(NFC_DRIVER_NAME, Pn532Pins{RDN_NFC_CLOCK_PIN, RDN_NFC_MISO_PIN,
                                                  RDN_NFC_MOSI_PIN, RDN_NFC_CHIP_SELECT_PIN});
    pdnJackDriver = new Esp32s3StationJack(SERIAL_OUT_DRIVER_NAME,
                                           {RDN_OUTPUT_JACK_TX_PIN, RDN_OUTPUT_JACK_RX_PIN},
                                           {RDN_INPUT_JACK_TX_PIN, RDN_INPUT_JACK_RX_PIN});
#else
    uplinkDriver = new W5500EthernetDriver(
    UPLINK_DRIVER_NAME, W5500Pins{RDN_ETH_RESET_PIN, RDN_ETH_INTERRUPT_PIN, RDN_ETH_MOSI_PIN,
                                  RDN_ETH_MISO_PIN, RDN_ETH_CLOCK_PIN, RDN_ETH_CHIP_SELECT_PIN});
    // The W5500 holds SPI2, so the panel gets SPI3. It is write-only: a node
    // with no panel wired starts and runs the same.
    displayDriver = new SSD1309U8G2Driver(
    DISPLAY_DRIVER_NAME, RDN_DISPLAY_CHIP_SELECT_PIN, RDN_DISPLAY_DC_PIN, RDN_DISPLAY_RESET_PIN,
    U8g2DisplayBus{RDN_DISPLAY_CLOCK_PIN, RDN_DISPLAY_MOSI_PIN, SPI3_HOST});
#endif

    timeSyncDriver = new Esp32S3SntpDriver(TIME_SYNC_DRIVER_NAME);

    DriverConfig rdnConfig = {
    {LOGGER_DRIVER_NAME, loggerDriver},
    {PLATFORM_CLOCK_DRIVER_NAME, clockDriver},
    {STORAGE_DRIVER_NAME, storageDriver},
    {PEER_COMMS_DRIVER_NAME, peerCommsDriver},
    {MESH_DRIVER_NAME, meshDriver},
    {MQTT_CLIENT_DRIVER_NAME, mqttDriver},
    {TIME_SYNC_DRIVER_NAME, timeSyncDriver},
#ifdef LDN_BOARD
    {NFC_DRIVER_NAME, nfcDriver},
    {SERIAL_OUT_DRIVER_NAME, pdnJackDriver},
#else
    {UPLINK_DRIVER_NAME, uplinkDriver},      {DISPLAY_DRIVER_NAME, displayDriver},
#endif
    };

    RdnSettings settings;
    settings.brokerUri = RDN_BROKER_URI;
    settings.commitHash = FIRMWARE_COMMIT_HASH;
    settings.defaultTimeServer = RDN_TIME_SERVER;
    settings.freeHeap = []() { return static_cast<uint32_t>(esp_get_free_heap_size()); };
    settings.restart = []() { esp_restart(); };

    // The drivers initialize inside the Device constructor, so the stored id can
    // only be read once the device exists; begin() is what uses it.
    rdn = RDN::createRDN(rdnConfig, settings);
    rdn->setBootCount(countBoot(*storageDriver));
    const uint8_t nodeId = resolveNodeId(*storageDriver);
    rdn->setNodeId(nodeId);
    if (rdn->begin() == 0) {
        LOG_E(TAG, "node %u did not start; idling", nodeId);
        return;
    }
    LOG_I(TAG, "node %u started, commit %s", nodeId, FIRMWARE_COMMIT_HASH);

    AppConfig apps = {
    {StateId(BACKHAUL_APP_ID), new BackhaulApp(rdn->getBackhaul())},
    };
    rdn->loadAppConfig(apps, StateId(BACKHAUL_APP_ID));
}

void loop() { rdn->loop(); }

extern "C" void app_main() {
    setup();
    for (;;) {
        loop();
    }
}
