#pragma once

#include <atomic>
#include <string>

#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_eth.h>
#include <esp_event.h>
#include <esp_mac.h>
#include <esp_netif.h>

#include "device/drivers/driver-interface.hpp"
#include "device/drivers/logger.hpp"

struct W5500Pins {
    int reset;
    int interrupt;
    int mosi;
    int miso;
    int clock;
    int chipSelect;
};

/**
 * The wired uplink of a PoE-flavour RDN: a W5500 on SPI, addressed by DHCP. A
 * board with no W5500 fitted fails initialize() and reports no link forever,
 * which is what makes one firmware serve both flavours.
 */
class W5500EthernetDriver : public UplinkDriverInterface {
public:
    /** Pins are the board's wiring; nothing is driven until initialize(). */
    W5500EthernetDriver(const std::string& name, const W5500Pins& pins)
        : UplinkDriverInterface(name)
        , pins(pins) {}

    /** Probes the chip and starts the link; -1 when no W5500 answers. */
    int initialize() override {
        const esp_err_t netifErr = esp_netif_init();
        const esp_err_t loopErr = esp_event_loop_create_default();
        if ((netifErr != ESP_OK && netifErr != ESP_ERR_INVALID_STATE) ||
            (loopErr != ESP_OK && loopErr != ESP_ERR_INVALID_STATE)) {
            LOG_E(TAG, "network stack init failed");
            return -1;
        }

        // The W5500 raises a GPIO interrupt for every received frame. Without the
        // shared ISR service the driver installs but never hears the chip, so the
        // link comes up and no packet ever arrives. Already-installed is fine.
        const esp_err_t isrErr = gpio_install_isr_service(0);
        if (isrErr != ESP_OK && isrErr != ESP_ERR_INVALID_STATE) {
            LOG_E(TAG, "GPIO interrupt service failed: %s", esp_err_to_name(isrErr));
            return -1;
        }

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

        spi_device_interface_config_t device = {};
        device.mode = 0;
        device.clock_speed_hz = SPI_CLOCK_HZ;
        device.spics_io_num = pins.chipSelect;
        device.queue_size = 20;

        eth_w5500_config_t w5500 = ETH_W5500_DEFAULT_CONFIG(SPI_HOST, &device);
        w5500.int_gpio_num = pins.interrupt;
        eth_mac_config_t macConfig = ETH_MAC_DEFAULT_CONFIG();
        eth_phy_config_t phyConfig = ETH_PHY_DEFAULT_CONFIG();
        phyConfig.reset_gpio_num = pins.reset;

        esp_eth_mac_t* mac = esp_eth_mac_new_w5500(&w5500, &macConfig);
        esp_eth_phy_t* phy = esp_eth_phy_new_w5500(&phyConfig);
        if (mac == nullptr || phy == nullptr) {
            LOG_E(TAG, "could not create the W5500 MAC and PHY");
            return -1;
        }
        esp_eth_config_t config = ETH_DEFAULT_CONFIG(mac, phy);
        esp_eth_handle_t handle = nullptr;
        // This is the probe: with no chip on the bus the version read fails here.
        if (esp_eth_driver_install(&config, &handle) != ESP_OK) {
            LOG_W(TAG, "no W5500 answered; this node has no wired uplink");
            mac->del(mac);
            phy->del(phy);
            spi_bus_free(SPI_HOST);
            return -1;
        }

        // The W5500 carries no factory address. The ESP32-S3's derived Ethernet
        // address is unique per board, so two roots never collide.
        uint8_t address[6];
        esp_read_mac(address, ESP_MAC_ETH);
        esp_eth_ioctl(handle, ETH_CMD_S_MAC_ADDR, address);

#ifdef RDN_ETHERNET_FIXED_100M
        // Bench aid: a W5500 wired straight to a multi-gigabit port can renegotiate
        // endlessly. A fixed 100 Mbit/s full-duplex link has nothing to negotiate.
        bool negotiate = false;
        eth_speed_t speed = ETH_SPEED_100M;
        eth_duplex_t duplex = ETH_DUPLEX_FULL;
        esp_eth_ioctl(handle, ETH_CMD_S_AUTONEGO, &negotiate);
        esp_eth_ioctl(handle, ETH_CMD_S_SPEED, &speed);
        esp_eth_ioctl(handle, ETH_CMD_S_DUPLEX_MODE, &duplex);
        LOG_W(TAG, "link fixed at 100 Mbit/s full duplex");
#endif

        esp_netif_config_t netifConfig = ESP_NETIF_DEFAULT_ETH();
        netif = esp_netif_new(&netifConfig);
        if (netif == nullptr || esp_netif_attach(netif, esp_eth_new_netif_glue(handle)) != ESP_OK) {
            LOG_E(TAG, "could not attach the wired interface");
            return -1;
        }
        esp_event_handler_instance_register(ETH_EVENT, ESP_EVENT_ANY_ID, &onEvent, this, nullptr);
        esp_event_handler_instance_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &onEvent, this, nullptr);
        esp_event_handler_instance_register(IP_EVENT, IP_EVENT_ETH_LOST_IP, &onEvent, this,
                                            nullptr);
        if (esp_eth_start(handle) != ESP_OK) {
            LOG_E(TAG, "esp_eth_start failed");
            return -1;
        }
        LOG_I(TAG, "W5500 started");
        return 0;
    }

    /** Nothing is polled: link changes arrive as events. */
    void exec() override {}

    /** The link is up and holds an address given since it came up or the last one lapsed. */
    bool hasAddress() override { return linkUp.load() && addressHeld.load(); }

    /** Makes the wired interface the route for this node's own traffic. */
    void makeDefaultRoute() override {
        if (netif != nullptr) esp_netif_set_default_netif(netif);
    }

private:
    static constexpr const char* TAG = "ETH";
    static constexpr spi_host_device_t SPI_HOST = SPI2_HOST;
    static constexpr int SPI_CLOCK_HZ = 20 * 1000 * 1000;

    // Runs on the event task and only stores to atomics.
    static void onEvent(void* arg, esp_event_base_t base, int32_t id, void*) {
        auto* self = static_cast<W5500EthernetDriver*>(arg);
        if (base == ETH_EVENT && id == ETHERNET_EVENT_CONNECTED) {
            self->linkUp.store(true);
        } else if (base == ETH_EVENT &&
                   (id == ETHERNET_EVENT_DISCONNECTED || id == ETHERNET_EVENT_STOP)) {
            self->linkUp.store(false);
            self->addressHeld.store(false);
        } else if (base == IP_EVENT && id == IP_EVENT_ETH_GOT_IP) {
            self->addressHeld.store(true);
        } else if (base == IP_EVENT && id == IP_EVENT_ETH_LOST_IP) {
            self->addressHeld.store(false);
        }
    }

    const W5500Pins pins;
    esp_netif_t* netif = nullptr;
    std::atomic<bool> linkUp{false};
    std::atomic<bool> addressHeld{false};
};
