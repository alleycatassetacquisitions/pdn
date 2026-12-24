#pragma once

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

#include <esp_event.h>
#include <esp_netif.h>
#include <esp_wifi.h>
#include <lwip/ip4_addr.h>

#include "device/drivers/driver-interface.hpp"
#include "device/drivers/logger.hpp"
#include "esp32-driver-constants.hpp"

/**
 * The RDN backhaul radio: an access point for this node's children and a station
 * link to one parent, both held on ESPNOW_CHANNEL so ESP-NOW never leaves it.
 *
 * This driver owns the Wi-Fi interface. The ESP-NOW driver runs beside it in
 * shared-radio mode and must be enabled after start().
 */
class Esp32S3TreeMeshDriver : public MeshDriverInterface {
public:
    /** `password` is the WPA2 passphrase shared by every RDN access point. */
    Esp32S3TreeMeshDriver(const std::string& name, const std::string& password)
        : MeshDriverInterface(name)
        , password(password) {}

    /** The radio is started by start(), once the node id is known. */
    int initialize() override { return 0; }

    /** Nothing is polled: link changes arrive as events and are read back through atomics. */
    void exec() override {}

    /** Brings up AP+STA on the peer channel, serving 10.77.`nodeId`.0/24 with address translation.
     */
    bool start(uint8_t nodeId) override {
        if (started) return true;
        if (nodeId < MIN_NODE_ID || nodeId > MAX_NODE_ID) {
            LOG_E(TAG, "node id %u is outside %u..%u", nodeId, MIN_NODE_ID, MAX_NODE_ID);
            return false;
        }
        selfId = nodeId;

        // Already-created is the normal case when another driver got here first.
        const esp_err_t netifErr = esp_netif_init();
        const esp_err_t loopErr = esp_event_loop_create_default();
        if ((netifErr != ESP_OK && netifErr != ESP_ERR_INVALID_STATE) ||
            (loopErr != ESP_OK && loopErr != ESP_ERR_INVALID_STATE)) {
            LOG_E(TAG, "network stack init failed");
            return false;
        }
        wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
        // Radio settings are RAM-only: the node id and the parent choice decide them each boot.
        init.nvs_enable = 0;
        if (!ok(esp_wifi_init(&init), "esp_wifi_init")) return false;
        esp_wifi_set_storage(WIFI_STORAGE_RAM);

        staNetif = esp_netif_create_default_wifi_sta();
        apNetif = esp_netif_create_default_wifi_ap();
        if (staNetif == nullptr || apNetif == nullptr) {
            LOG_E(TAG, "could not create the station and access point interfaces");
            return false;
        }
        esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &onWifiEvent, this,
                                            nullptr);

        // Children take static addresses, but the server stays up for a laptop on the bench.
        esp_netif_ip_info_t apAddress = {};
        IP4_ADDR(&apAddress.ip, 10, 77, selfId, 1);
        IP4_ADDR(&apAddress.gw, 10, 77, selfId, 1);
        IP4_ADDR(&apAddress.netmask, 255, 255, 255, 0);
        esp_netif_dhcps_stop(apNetif);
        if (!ok(esp_netif_set_ip_info(apNetif, &apAddress), "access point address")) return false;
        esp_netif_dhcps_start(apNetif);

        wifi_config_t ap = {};
        const std::string ssid = ssidFor(selfId);
        std::memcpy(ap.ap.ssid, ssid.data(), ssid.size());
        ap.ap.ssid_len = static_cast<uint8_t>(ssid.size());
        std::strncpy(reinterpret_cast<char*>(ap.ap.password), password.c_str(),
                     sizeof(ap.ap.password) - 1);
        ap.ap.channel = ESPNOW_CHANNEL;
        ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
        ap.ap.max_connection = MAX_CHILDREN;
        ap.ap.beacon_interval = BEACON_INTERVAL_TU;

        // Address translation is switched on from the AP-start event: the access
        // point interface has to be up first, and it comes up on the event task.
        if (!ok(esp_wifi_set_mode(WIFI_MODE_APSTA), "APSTA mode") ||
            !ok(esp_wifi_set_config(WIFI_IF_AP, &ap), "access point config") ||
            !ok(esp_wifi_start(), "esp_wifi_start")) {
            return false;
        }
        // Modem sleep would stop this node returning ESP-NOW acknowledgements.
        esp_wifi_set_ps(WIFI_PS_NONE);

        // One-channel regulatory domain: every scan the station makes while joining
        // or re-joining stays on the peer channel, so ESP-NOW is never off channel.
        wifi_country_t country = {};
        std::memcpy(country.cc, "01", 2);
        country.schan = ESPNOW_CHANNEL;
        country.nchan = 1;
        country.max_tx_power = 20;
        country.policy = WIFI_COUNTRY_POLICY_MANUAL;
        if (!ok(esp_wifi_set_country(&country), "one-channel country lock")) return false;

        started = true;
        LOG_I(TAG, "node %u up: ssid %s, channel %d", selfId, ssid.c_str(), ESPNOW_CHANNEL);
        return true;
    }

    /**
     * Takes a static address on the parent's subnet and starts associating with
     * the access point run by `parentMac`'s radio, and no other of that name.
     */
    bool join(uint8_t parentNodeId, const uint8_t* parentMac) override {
        if (!started || parentNodeId < MIN_NODE_ID || parentNodeId > MAX_NODE_ID ||
            parentNodeId == selfId) {
            return false;
        }
        if (linkState.load() != MeshLinkState::DOWN) leave();

        esp_netif_ip_info_t address = {};
        IP4_ADDR(&address.ip, 10, 77, parentNodeId, selfId);
        IP4_ADDR(&address.gw, 10, 77, parentNodeId, 1);
        IP4_ADDR(&address.netmask, 255, 255, 255, 0);
        // A static address saves the DHCP exchange, about a second per join.
        esp_netif_dhcpc_stop(staNetif);
        if (!ok(esp_netif_set_ip_info(staNetif, &address), "station address")) return false;

        wifi_config_t sta = {};
        const std::string ssid = ssidFor(parentNodeId);
        std::memcpy(sta.sta.ssid, ssid.data(), ssid.size());
        std::strncpy(reinterpret_cast<char*>(sta.sta.password), password.c_str(),
                     sizeof(sta.sta.password) - 1);
        sta.sta.channel = ESPNOW_CHANNEL;
        sta.sta.scan_method = WIFI_FAST_SCAN;
        sta.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        // Without this, any access point broadcasting the parent's name could
        // answer first, fail the handshake, and get the real parent avoided.
        sta.sta.bssid_set = true;
        accessPointAddressOf(parentMac, sta.sta.bssid);
        if (!ok(esp_wifi_set_config(WIFI_IF_STA, &sta), "station config")) return false;

        std::memcpy(joiningMac.data(), parentMac, joiningMac.size());
        parentId.store(parentNodeId);
        linkState.store(MeshLinkState::JOINING);
        if (!ok(esp_wifi_connect(), "esp_wifi_connect")) {
            linkState.store(MeshLinkState::DOWN);
            parentId.store(0);
            return false;
        }
        return true;
    }

    /** Drops the parent link; the access point and its children are untouched. */
    void leave() override {
        parentId.store(0);
        linkState.store(MeshLinkState::DOWN);
        if (started) esp_wifi_disconnect();
    }

    /** Set from Wi-Fi events, so it can change between two reads. */
    MeshLinkState getLinkState() override { return linkState.load(); }

    /** The address join() was given, once the association it asked for is up. */
    bool getParentAddress(uint8_t* mac) override {
        if (linkState.load() != MeshLinkState::UP) return false;
        std::memcpy(mac, joiningMac.data(), joiningMac.size());
        return true;
    }

    /**
     * Stations associated right now, RDN or not. Counted from the access point's
     * own join and leave events: asking the Wi-Fi stack waits on its lock, which
     * it can hold for seconds, and this is read on every pass of the main loop.
     */
    uint8_t getChildCount() override { return children.load(); }

    /** Makes the station interface the route for this node's own traffic. */
    void makeDefaultRoute() override {
        if (staNetif != nullptr) esp_netif_set_default_netif(staNetif);
    }

private:
    static constexpr const char* TAG = "MESH";
    /** Associated stations one node will carry. */
    static constexpr uint8_t MAX_CHILDREN = 8;
    static constexpr uint16_t BEACON_INTERVAL_TU = 100;

    static std::string ssidFor(uint8_t nodeId) {
        char ssid[8];
        std::snprintf(ssid, sizeof(ssid), "rdn-%02u", nodeId);
        return ssid;
    }

    // With four universal addresses per chip (asserted below the class), an
    // ESP32's access point address is its station address plus one in the last
    // byte, and ESP-NOW frames carry the station address.
    static void accessPointAddressOf(const uint8_t* stationMac, uint8_t* accessPointMac) {
        std::memcpy(accessPointMac, stationMac, 6);
        accessPointMac[5] = static_cast<uint8_t>(accessPointMac[5] + 1);
    }

    static bool ok(esp_err_t err, const char* what) {
        if (err == ESP_OK) return true;
        LOG_E(TAG, "%s failed: %s", what, esp_err_to_name(err));
        return false;
    }

    // Runs on the event task. Link changes are only stored to atomics; policy reads
    // them from the main loop.
    static void onWifiEvent(void* arg, esp_event_base_t, int32_t id, void* data) {
        auto* self = static_cast<Esp32S3TreeMeshDriver*>(arg);
        if (id == WIFI_EVENT_AP_START) {
            // Registered after the interface's own handlers, so it is up by now.
            ok(esp_netif_napt_enable(self->apNetif), "address translation");
            self->children.store(0);
        } else if (id == WIFI_EVENT_AP_STACONNECTED) {
            self->children.fetch_add(1);
        } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
            // Never below zero, whatever order the events arrive in.
            uint8_t count = self->children.load();
            while (count > 0 && !self->children.compare_exchange_weak(count, count - 1)) {
            }
        } else if (id == WIFI_EVENT_STA_CONNECTED) {
            const auto* event = static_cast<const wifi_event_sta_connected_t*>(data);
            if (self->isForCurrentParent(event->ssid, event->ssid_len)) {
                self->linkState.store(MeshLinkState::UP);
            }
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            // No automatic re-dial: whether to retry this parent or pick another
            // is the backhaul app's decision.
            const auto* event = static_cast<const wifi_event_sta_disconnected_t*>(data);
            if (self->isForCurrentParent(event->ssid, event->ssid_len)) {
                self->linkState.store(MeshLinkState::DOWN);
            }
        }
    }

    // join() drops the old association and starts the new one back to back, so
    // the old link's disconnect can arrive after the new join has begun. An event
    // counts only if it names the access point this node is joining now.
    bool isForCurrentParent(const uint8_t* ssid, uint8_t ssidLength) const {
        const uint8_t parent = parentId.load();
        if (parent == 0) return false;
        const std::string expected = ssidFor(parent);
        return ssidLength == expected.size() && std::memcmp(ssid, expected.data(), ssidLength) == 0;
    }

    const std::string password;
    uint8_t selfId = 0;
    bool started = false;
    esp_netif_t* staNetif = nullptr;
    esp_netif_t* apNetif = nullptr;
    std::atomic<MeshLinkState> linkState{MeshLinkState::DOWN};
    std::atomic<uint8_t> parentId{0};
    /** Written by join() on the main loop before the link can come UP; read there too. */
    std::array<uint8_t, 6> joiningMac{};
    std::atomic<uint8_t> children{0};
};

#if !CONFIG_ESP32S3_UNIVERSAL_MAC_ADDRESSES_FOUR
#error                                                                                             \
"the mesh driver derives a parent's access point address as station + 1, which needs four universal MAC addresses"
#endif
