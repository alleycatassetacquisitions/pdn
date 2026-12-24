#pragma once

#include <functional>
#include <string>

#include "device/device.hpp"
#include "apps/backhaul/backhaul-context.hpp"
#include "apps/uplink/uplink.hpp"
#include "records/pdn-registry.hpp"
#include "records/record-forwarder.hpp"

struct RdnSettings {
    /** `mqtt://host:port` of Mission Control's broker. */
    std::string brokerUri;
    /** Firmware commit, for telemetry. */
    std::string commitHash;
    /** Free heap in bytes, for telemetry; platform-supplied. */
    std::function<uint32_t()> freeHeap;
    /** Restarts the node; platform-supplied. */
    std::function<void()> restart;
};

/**
 * A relay data node: backhaul tree, broker session and record forwarding, with no
 * screen, lights or cable jacks. Those Device accessors return null; see the
 * follow-up in openspec/changes/rdn-base-firmware/tasks.md.
 */
class RDN : public Device {
public:
    /** Builds an RDN over the given drivers; the drivers are owned by the device from here. */
    static RDN* createRDN(DriverConfig& driverConfig, const RdnSettings& settings);

    /** Releases the forwarder and the uplink app. Not called in the firmware, which never tears a
     * node down. */
    ~RDN() override;

    /** Starts the backhaul radio and ESP-NOW; 0 when the radio or the node id refuses. */
    int begin() override;

    /** Drivers and the backhaul app, then the uplink app. Record frames arrive from the drivers'
     * pass. */
    void loop() override;

    /** Sets the node id (2 to 99). Only before begin(); the tree and the broker name the node by
     * it. */
    void setNodeId(uint8_t nodeId);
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
    /** Null: an RDN has no cable jacks. */
    SerialManager* getSerialManager() override { return nullptr; }
    /** Null: an RDN has no cable jacks. */
    RemoteDeviceCoordinator* getRemoteDeviceCoordinator() override { return nullptr; }

    /** The backhaul radio driver. */
    MeshInterface* getMesh() { return getPeripheral<MeshInterface>(MESH_DRIVER_NAME); }
    /** The wired uplink driver. */
    UplinkInterface* getUplink() { return getPeripheral<UplinkInterface>(UPLINK_DRIVER_NAME); }
    /** The broker session driver. */
    MqttClientInterface* getMqttClient() {
        return getPeripheral<MqttClientInterface>(MQTT_CLIENT_DRIVER_NAME);
    }

    /** Shared backhaul state: what the app reads and writes, what telemetry reports. */
    BackhaulContext* getBackhaul() { return &backhaul; }

    /** Telemetry JSON for `mc/rdn/status/{id}/json`. */
    std::string buildTelemetry();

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
    RecordForwarder* recordForwarder = nullptr;
    bool begun = false;
    /** Longest gap between two main-loop passes since telemetry last read it. */
    uint32_t longestPassMs = 0;
    uint32_t lastPassAtMs = 0;
};
