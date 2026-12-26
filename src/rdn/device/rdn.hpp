#pragma once

#include <functional>
#include <string>

#include "device/device.hpp"
#include "apps/backhaul/backhaul-context.hpp"
#include "apps/uplink/uplink.hpp"
#include "device/rdn-config.hpp"
#include "records/pdn-registry.hpp"
#include "records/record-forwarder.hpp"
#include "registration/registration-station.hpp"
#include "ui/status-screen.hpp"

struct RdnSettings {
    /** `mqtt://host:port` of Mission Control's broker. */
    std::string brokerUri;
    /** Firmware commit, for the status report. */
    std::string commitHash;
    /** Boots this board has counted, for the status report; platform-supplied. */
    uint32_t bootCount = 0;
    /** The time server asked while the config names none; empty for none. */
    std::string defaultTimeServer;
    /** Free heap in bytes, for the status report; platform-supplied. */
    std::function<uint32_t()> freeHeap;
    /** Restarts the node; platform-supplied. */
    std::function<void()> restart;
};

/**
 * A relay data node: backhaul tree, broker session and record forwarding, with a
 * status screen when a display driver is registered and no lights. A registration station (LDN)
 * also works its one jack, through PdnLink rather than the accessors below.
 * Those Device accessors return null; see the follow-up in
 * openspec/changes/rdn-base-firmware/tasks.md.
 */
class RDN : public Device {
public:
    /** Builds an RDN over the given drivers; the drivers are owned by the device from here. */
    static RDN* createRDN(DriverConfig& driverConfig, const RdnSettings& settings);

    /** Releases the forwarder and the uplink app. Not called in the firmware, which never tears a
     * node down. */
    ~RDN() override;

    /** Applies the stored config, then starts the backhaul radio and ESP-NOW; 0 when the radio
     * or the node id refuses. */
    int begin() override;

    /** Drivers and the backhaul app, then the uplink app, then the status screen. Record frames
     * arrive from the drivers' pass. */
    void loop() override;

    /** Sets the node id (2 to 99). Only before begin(); the tree and the broker name the node by
     * it. */
    void setNodeId(uint8_t nodeId);
    /** Sets the boot count the status report carries. The storage it comes from is only readable
     * once the device exists, so it cannot arrive with the settings. */
    void setBootCount(uint32_t bootCount) { settings.bootCount = bootCount; }
    /** The device id is the node id; use setNodeId. */
    void setDeviceId(const std::string& deviceId) override;
    /** The node id as two digits. */
    std::string getDeviceId() override;
    /** Always DeviceType::RDN. */
    DeviceType getDeviceType() override;

    /** Null: an RDN has no lights. */
    LightManager* getLightManager() override { return nullptr; }
    /** Null: the mesh driver owns the radio, so there is no Wi-Fi/ESP-NOW mode to switch. */
    WirelessManager* getWirelessManager() override { return nullptr; }
    /** Null: an RDN joins no cable chain. */
    SerialManager* getSerialManager() override { return nullptr; }
    /** Null: an RDN joins no cable chain. */
    RemoteDeviceCoordinator* getRemoteDeviceCoordinator() override { return nullptr; }

    /** The backhaul radio driver. */
    MeshInterface* getMesh() { return getPeripheral<MeshInterface>(MESH_DRIVER_NAME); }
    /** The wired uplink driver. */
    UplinkInterface* getUplink() { return getPeripheral<UplinkInterface>(UPLINK_DRIVER_NAME); }
    /** The broker session driver. */
    MqttClientInterface* getMqttClient() {
        return getPeripheral<MqttClientInterface>(MQTT_CLIENT_DRIVER_NAME);
    }

    /** The time client; null on a build with none. */
    TimeSyncInterface* getTimeSync() {
        return getPeripheral<TimeSyncInterface>(TIME_SYNC_DRIVER_NAME);
    }

    /** The NFC reader. Having one makes the node an LDN; null on an RDN. */
    NfcInterface* getNfc() { return getPeripheral<NfcInterface>(NFC_DRIVER_NAME); }

    /** Shared backhaul state: what the app reads and writes, what the status report carries. */
    BackhaulContext* getBackhaul() { return &backhaul; }

    /** The status report for `mc/{kind}/status/{id}/pb`: an encoded alleycat.rdn.RdnStatus. Reads
     * and resets the two since-the-last-report figures. */
    std::string buildStatusReport();

private:
    /** Wires the contexts to the drivers; nothing is started until begin(). */
    RDN(DriverConfig& driverConfig, const RdnSettings& settings);

    void onBrokerMessage(const std::string& topic, const std::string& payload, bool retained);
    void onCommand(std::string_view action, const std::string& payload);

    RdnSettings settings;
    uint8_t nodeId = 0;
    BackhaulContext backhaul;
    UplinkContext uplink;
    UplinkApp* uplinkApp;
    PdnRegistry registry;
    RdnConfigKeeper configKeeper;
    RecordForwarder* recordForwarder = nullptr;
    /** Null on a node with no NFC reader. */
    RegistrationStation* registrationStation = nullptr;
    /** Null on a node with no PDN jack. */
    PdnLink* pdnLink = nullptr;
    StatusScreen statusScreen;
    bool begun = false;
    /** Longest gap between two main-loop passes since the status report last read it. */
    uint32_t longestPassMs = 0;
    uint32_t lastPassAtMs = 0;
    /** The route the time client last asked over. */
    uint32_t timeAskedOnEpoch = 0;
    /** True once the first sync has been logged. */
    bool timeSyncLogged = false;
};
