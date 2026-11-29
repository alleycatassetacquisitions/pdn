#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs_flash.h>

// How long the splash screen stays up before the first app mounts.
constexpr unsigned long SPLASH_HOLD_MS = 2000;
constexpr unsigned long WIFI_CONCURRENT_WAIT_MS = 20000;

#include "device/crash/crash-logger.hpp"
#include "device/drivers/esp32-s3/esp32-s3-logger-driver.hpp"
#include "device/drivers/esp32-s3/esp32-s3-clock-driver.hpp"
#include "device/drivers/esp32-s3/esp32-s3-1-button-driver.hpp"
#include "device/drivers/esp32-s3/ws2812b-led-strip-driver.hpp"
#include "device/drivers/esp32-s3/esp32-s3-haptics-driver.hpp"
#include "device/drivers/esp32-s3/esp32-s3-serial-driver.hpp"
#include "device/drivers/esp32-s3/esp32-s3-http-client-driver.hpp"
#include "device/drivers/esp32-s3/esp-now-driver.hpp"
#include "device/drivers/esp32-s3/esp32-s3-mqtt-driver.hpp"
#include "device/drivers/esp32-s3/ssd1309-u8g2-driver.hpp"
#include "device/drivers/esp32-s3/esp32-s3-prefs-driver.hpp"

#include "fdn-constants.hpp"
#include "utils/simple-timer.hpp"
#include "game/player.hpp"
#include "device/fdn.hpp"
#include "wireless/remote-player-manager.hpp"
#include "wireless/fdn-connect-wireless-manager.hpp"
#include "wireless/symbol-wireless-manager.hpp"
#include "wireless/page-manager.hpp"
#include "wireless/page-relay.hpp"
#include "wireless/dnn-mqtt-client.hpp"
#include "wireless/mac-functions.hpp"
#include "wireless/wireless-types.hpp"
#include "device/drivers/peer-comms-interface.hpp"
#include "apps/main-menu/main-menu.hpp"
#include "apps/idle/idle.hpp"
#include "apps/hacking/hacking.hpp"
#include "apps/hacking/hacked-players-manager.hpp"
#include "apps/symbol-match/symbol-match.hpp"
#include "apps/fdn-app-ids.hpp"
#ifdef DATA_PET_ENABLED
#include "apps/data-pet/data-pet.hpp"
#include "wireless/node-link.hpp"
#endif

// WiFi configuration - injected at compile time from wifi_credentials.ini
// See wifi_credentials.ini.example for template
#ifndef WIFI_SSID
#error "WIFI_SSID not defined. Please create wifi_credentials.ini from wifi_credentials.ini.example"
#endif
#ifndef WIFI_PASSWORD
#error "WIFI_PASSWORD not defined. Please create wifi_credentials.ini from wifi_credentials.ini.example"
#endif
#ifndef BASE_URL
#error "BASE_URL not defined. Please create wifi_credentials.ini from wifi_credentials.ini.example"
#endif
// MQTT broker login - injected at compile time from the [mqtt] section of wifi_credentials.ini
#ifndef MQTT_BROKER
#error "MQTT_BROKER not defined. Please add [mqtt] to wifi_credentials.ini from wifi_credentials.ini.example"
#endif
#ifndef MQTT_PORT
#error "MQTT_PORT not defined. Please add [mqtt] to wifi_credentials.ini from wifi_credentials.ini.example"
#endif
#ifndef MQTT_USER
#error "MQTT_USER not defined. Please add [mqtt] to wifi_credentials.ini from wifi_credentials.ini.example"
#endif
#ifndef MQTT_PASSWORD
#error "MQTT_PASSWORD not defined. Please add [mqtt] to wifi_credentials.ini from wifi_credentials.ini.example"
#endif
// DataPet server - injected from the [data_pet] section of wifi_credentials.ini (DataPet build only)
#ifdef DATA_PET_ENABLED
#if !defined(DATA_PET_URL) || !defined(DATA_PET_DEVICE_TOKEN)
#error "DATA_PET_URL / DATA_PET_DEVICE_TOKEN not defined. Build with env esp32-s3_fdn_data_pet"
#endif
static_assert(sizeof(DATA_PET_URL) > 1,
              "DATA_PET_URL is empty. Please add [data_pet] to wifi_credentials.ini from wifi_credentials.ini.example");
#endif

WifiConfig* wifiConfig = nullptr;
CrashLogger* crashLogger = nullptr;
// ESP32-S3 Drivers
Esp32S3Clock*    clockDriver              = nullptr;
SSD1309U8G2Driver* displayDriver         = nullptr;
Esp32S31ButtonDriver* primaryButtonDriver   = nullptr;
Esp32S31ButtonDriver* secondaryButtonDriver = nullptr;
Esp32S31ButtonDriver* tertiaryButtonDriver  = nullptr;
// Recess lights on DISPLAY pin slot, fin lights on GRIP pin slot
WS2812BLedStripDriver* lightDriver = nullptr;
Esp32S3HapticsDriver* hapticsDriver      = nullptr;
Esp32s3SerialIn* serialInDriver          = nullptr;
Esp32s3SerialInSecondary* serialInSecondaryDriver = nullptr;
Esp32S3HttpClient* httpClientDriver      = nullptr;
EspNowDriver*   peerCommsDriver         = nullptr;
Esp32S3MQTTDriver* mqttDriver           = nullptr;
Esp32S3Logger*   loggerDriver            = nullptr;
Esp32S3PrefsDriver* storageDriver        = nullptr;

// FDN device
FDN* fdn = nullptr;

// Player identity
Player fdnPlayer = FDN_PLAYER;

// Managers
RemotePlayerManager*      remotePlayerManager      = nullptr;
FDNConnectWirelessManager* fdnConnectWirelessManager = nullptr;
HackedPlayersManager*     hackedPlayersManager     = nullptr;
SymbolWirelessManager*    symbolWirelessManager    = nullptr;
PageManager*              pageManager              = nullptr;
PageRelay*                pageRelay                = nullptr;
DnnMqttClient*            dnnMqttClient            = nullptr;

// Apps
MainMenu*    mainMenu        = nullptr;
Idle*        idleApp         = nullptr;
Hacking*     hackingApp      = nullptr;
SymbolMatch* symbolMatchApp  = nullptr;
#ifdef DATA_PET_ENABLED
DataPet*     dataPetApp      = nullptr;
// Answers the PDNs' node-link hellos so they step aside from Symbol Match.
NodeLinkHost nodeLinkHost;
#endif

static constexpr unsigned long PLAYER_BROADCAST_INTERVAL_MS = 12000;

static void setupEspNow(PeerCommsInterface* peerComms) {
    peerComms->setPacketHandler(
        PktType::kPlayerInfoBroadcast,
        [](const uint8_t* src, const uint8_t* data, size_t len, void* arg) {
            static_cast<RemotePlayerManager*>(arg)->ProcessPlayerInfoPkt(src, data, len);
        },
        remotePlayerManager);

    peerComms->setPacketHandler(
        PktType::kFdnConnect,
        [](const uint8_t* src, const uint8_t* data, size_t len, void* arg) {
            static_cast<FDNConnectWirelessManager*>(arg)->processPacket(src, data, len);
        },
        fdnConnectWirelessManager);

    peerComms->setPacketHandler(
        PktType::kSymbolMatchCommand,
        [](const uint8_t* src, const uint8_t* data, size_t len, void* arg) {
            static_cast<SymbolWirelessManager*>(arg)->processSymbolMatchCommand(src, data, len);
        },
        symbolWirelessManager);

#ifdef DATA_PET_ENABLED
    peerComms->setPacketHandler(
        PktType::kNodeLink,
        [](const uint8_t* src, const uint8_t* data, size_t len, void* arg) {
            static_cast<NodeLinkHost*>(arg)->processPacket(src, data, len);
        },
        &nodeLinkHost);
#endif
}

static void bringUpConcurrentRadio() {
    WirelessManager* wm = fdn->getWirelessManager();
    wm->beginConcurrentWifi();

    const TickType_t deadline =
        xTaskGetTickCount() + pdMS_TO_TICKS(WIFI_CONCURRENT_WAIT_MS);
    while (!wm->isWifiConnected() && xTaskGetTickCount() < deadline) {
        httpClientDriver->exec();
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    if (!wm->isWifiConnected()) {
        ESP_LOGW("FDN", "WiFi not connected after %lums — attaching ESP-NOW anyway",
                 static_cast<unsigned long>(WIFI_CONCURRENT_WAIT_MS));
    }

    wm->attachConcurrentEspNow();
}

static void setup() {
    const uint32_t crashedBootUptimeMs = CrashLogger::takeCrashedBootUptime();
    // Before any driver, because two of them need it and neither can bring it
    // up for the other: esp_wifi_init() fails with ESP_ERR_NVS_NOT_INITIALIZED
    // and the preferences driver cannot open a namespace.
    esp_err_t nvsStatus = nvs_flash_init();
    if (nvsStatus == ESP_ERR_NVS_NO_FREE_PAGES || nvsStatus == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvsStatus = nvs_flash_init();
    }
    if (nvsStatus != ESP_OK) {
        ESP_LOGE("FDN", "nvs_flash_init failed: %s", esp_err_to_name(nvsStatus));
    }

    // Construct platform drivers first — logging and timers depend on these.
    loggerDriver = new Esp32S3Logger(LOGGER_DRIVER_NAME);
    clockDriver  = new Esp32S3Clock(PLATFORM_CLOCK_DRIVER_NAME);

    g_logger = loggerDriver;
    SimpleTimer::setPlatformClock(clockDriver);

    // Remaining drivers (safe to log now)
    displayDriver = new SSD1309U8G2Driver(
        DISPLAY_DRIVER_NAME, fdnDisplayCS, fdnDisplayDC, fdnDisplayRST);
    primaryButtonDriver   = new Esp32S31ButtonDriver(PRIMARY_BUTTON_DRIVER_NAME,   fdnPrimaryButtonPin);
    secondaryButtonDriver = new Esp32S31ButtonDriver(SECONDARY_BUTTON_DRIVER_NAME, fdnSecondaryButtonPin);
    tertiaryButtonDriver  = new Esp32S31ButtonDriver(TERTIARY_BUTTON_DRIVER_NAME,  fdnTertiaryButtonPin);
    lightDriver = new WS2812BLedStripDriver(LIGHT_DRIVER_NAME, fdnRecessLightsPin, fdnFinLightsPin,
                                           fdnNumRecessLights, fdnNumFinLights);
    hapticsDriver = new Esp32S3HapticsDriver(HAPTICS_DRIVER_NAME, fdnMotorPin);
    serialInDriver          = new Esp32s3SerialIn(SERIAL_IN_DRIVER_NAME, fdnRXt, fdnRXr);
    serialInSecondaryDriver = new Esp32s3SerialInSecondary(SERIAL_IN_SECONDARY_DRIVER_NAME, fdnRXt2, fdnRXr2);

    wifiConfig    = new WifiConfig(WIFI_SSID, WIFI_PASSWORD, BASE_URL);
    peerCommsDriver = EspNowDriver::CreateEspNowManager(PEER_COMMS_DRIVER_NAME);
    httpClientDriver = new Esp32S3HttpClient(HTTP_CLIENT_DRIVER_NAME, wifiConfig);
    mqttDriver = new Esp32S3MQTTDriver(MQTT_DRIVER_NAME);
    storageDriver = new Esp32S3PrefsDriver(STORAGE_DRIVER_NAME, {FDN_PREF_NAMESPACE, CRASH_LOG_NAMESPACE});

    DriverConfig fdnConfig = {
        {DISPLAY_DRIVER_NAME,              displayDriver},
        {PRIMARY_BUTTON_DRIVER_NAME,       primaryButtonDriver},
        {SECONDARY_BUTTON_DRIVER_NAME,     secondaryButtonDriver},
        {TERTIARY_BUTTON_DRIVER_NAME,      tertiaryButtonDriver},
        {LIGHT_DRIVER_NAME,                lightDriver},
        {HAPTICS_DRIVER_NAME,              hapticsDriver},
        {SERIAL_IN_DRIVER_NAME,            serialInDriver},
        {SERIAL_IN_SECONDARY_DRIVER_NAME,  serialInSecondaryDriver},
        {HTTP_CLIENT_DRIVER_NAME,          httpClientDriver},
        {PEER_COMMS_DRIVER_NAME,           peerCommsDriver},
        {PLATFORM_CLOCK_DRIVER_NAME,       clockDriver},
        {LOGGER_DRIVER_NAME,               loggerDriver},
        {STORAGE_DRIVER_NAME,              storageDriver},
        {MQTT_DRIVER_NAME,                 mqttDriver},
    };

    fdn = FDN::createFDN(fdnConfig);
    fdn->begin();

    // Managers — constructed after fdn->begin() so wireless is ready.
    remotePlayerManager = new RemotePlayerManager(peerCommsDriver);

    fdnConnectWirelessManager = new FDNConnectWirelessManager();
    fdnConnectWirelessManager->initialize(fdn->getWirelessManager());

    hackedPlayersManager  = new HackedPlayersManager(fdn->getStorage());

    symbolWirelessManager = new SymbolWirelessManager();
    symbolWirelessManager->initialize(fdn->getWirelessManager(), fdn->getRemoteDeviceCoordinator());

    // No local player: the FDN shows and relays every page; PDNs do the filtering.
    pageManager = new PageManager();
    fdn->setPageManager(pageManager);
    pageRelay = new PageRelay();
    pageRelay->initialize(fdn->getWirelessManager(), pageManager);

    setupEspNow(peerCommsDriver);

    crashLogger = new CrashLogger(storageDriver, fdn->getWirelessManager());
    crashLogger->capture(crashedBootUptimeMs);
    crashLogger->transmitPending();
    // Let a crash upload finish before concurrent mode starts, so its
    // restoreEspNowAfterUploads() cannot tear the new STA+ESP-NOW session down.
    {
        SimpleTimer crashWait;
        crashWait.setTimer(WIFI_CONCURRENT_WAIT_MS);
        while (fdn->getWirelessManager()->hasQueuedHttpRequests() && !crashWait.expired()) {
            httpClientDriver->exec();
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        crashLogger->restoreEspNowAfterUploads();
    }

    bringUpConcurrentRadio();

    const std::string deviceId = MacToDeviceId(fdn->getWirelessManager()->getMacAddress());
    fdn->setDeviceId(deviceId);

    dnnMqttClient = new DnnMqttClient();
    dnnMqttClient->initialize(mqttDriver, deviceId, pageRelay);

    MqttConfig mqttCfg;
    mqttCfg.brokerHost = MQTT_BROKER;
    mqttCfg.brokerPort = MQTT_PORT;
    mqttCfg.username = MQTT_USER;
    mqttCfg.password = MQTT_PASSWORD;
    dnnMqttClient->start(mqttCfg);

    // After transmitPending(): a broadcast in flight when ESP-NOW shuts down wedges its send queue.
    remotePlayerManager->StartBroadcastingPlayerInfo(&fdnPlayer, PLAYER_BROADCAST_INTERVAL_MS);

    // Apps
    idleApp = new Idle(
        remotePlayerManager, hackedPlayersManager,
        fdnConnectWirelessManager, fdn->getRemoteDeviceCoordinator());

    mainMenu = new MainMenu(fdn, remotePlayerManager);

    hackingApp = new Hacking(
        fdnConnectWirelessManager, hackedPlayersManager,
        fdn->getRemoteDeviceCoordinator());

    symbolMatchApp = new SymbolMatch(fdn, symbolWirelessManager);

#ifdef DATA_PET_ENABLED
    nodeLinkHost.initialize(fdn->getWirelessManager());
    dataPetApp = new DataPet(fdn, DataPetServerConfig{DATA_PET_URL, DATA_PET_DEVICE_TOKEN}, &nodeLinkHost);
#endif

    // Splash screen
    fdn->getDisplay()
        ->invalidateScreen()
        ->drawText("ALLEYCAT", 20, 32)
        ->render();
    vTaskDelay(pdMS_TO_TICKS(SPLASH_HOLD_MS));

    AppConfig apps = {
        {StateId(SYMBOL_MATCH_APP_ID), symbolMatchApp},
        {StateId(MAIN_MENU_APP_ID),    mainMenu},
        {StateId(HACKING_APP_ID),      hackingApp},
        {StateId(IDLE_APP_ID),         idleApp},
#ifdef DATA_PET_ENABLED
        {StateId(DATA_PET_APP_ID),     dataPetApp},
#endif
    };
#ifdef DATA_PET_ENABLED
    // The DataPet FDN is a dedicated unit: it boots into DataPet instead of Idle.
    fdn->loadAppConfig(apps, StateId(DATA_PET_APP_ID));
#else
    // Mission Control pages only show from the Idle app, so the FDN starts there.
    fdn->loadAppConfig(apps, StateId(IDLE_APP_ID));
#endif
}

void loop() {
    if (crashLogger != nullptr) {
        CrashLogger::noteUptime();
        crashLogger->pollSerialCommand();
        crashLogger->restoreEspNowAfterUploads();
    }
    fdn->loop();  // the MQTT driver's exec() queues pages into pageRelay
    if (pageRelay != nullptr) {
        pageRelay->flush();
    }
}

extern "C" void app_main() {
    setup();
    for (;;) {
        loop();
    }
}
