#pragma once

#include "display.hpp"
#include "button.hpp"
#include "light-interface.hpp"
#include "haptics.hpp"
#include "serial-wrapper.hpp"
#include "http-client-interface.hpp"
#include "peer-comms-interface.hpp"
#include "logger.hpp"
#include "platform-clock.hpp"
#include "storage-interface.hpp"
#include "firmware-store-interface.hpp"
#include "mesh-interface.hpp"
#include "uplink-interface.hpp"
#include "mqtt-client-interface.hpp"
#include "time-sync-interface.hpp"
#include "nfc-interface.hpp"

enum class DriverType {
    SCREEN = 0,
    BUTTON = 1,
    LIGHT = 2,
    HAPTICS = 3,
    SERIAL_JACK = 4,
    HTTP_CLIENT = 5,
    PEER_COMMS = 6,
    PLATFORM_CLOCK = 7,
    LOGGER = 8,
    STORAGE = 9,
    FIRMWARE_STORE = 10,
    MESH = 11,
    UPLINK = 12,
    MQTT_CLIENT = 13,
    TIME_SYNC = 14,
    NFC = 15,
};

class DriverInterface {
public:
    DriverType type;
    std::string name;
    DriverInterface(DriverType driverType, const std::string& driverName) : type(driverType), name(driverName) {}
    virtual ~DriverInterface() = default;
    virtual int initialize() = 0;
    virtual void exec() = 0;

    // Returns a pointer to the abstract interface side of this driver.
    // Each combined interface (XxxDriverInterface) overrides this to perform
    // the compile-time-known upcast, avoiding any need for dynamic_cast or RTTI.
    virtual void* abstractSelf() = 0;
};

class DisplayDriverInterface : public DriverInterface, public Display {
public:
    explicit DisplayDriverInterface(const std::string& name) : DriverInterface(DriverType::SCREEN, name) {}
    ~DisplayDriverInterface() override = default;
    void* abstractSelf() override { return static_cast<Display*>(this); }
};

class ButtonDriverInterface : public DriverInterface, public Button {
public:
    explicit ButtonDriverInterface(const std::string& name) : DriverInterface(DriverType::BUTTON, name) {}
    ~ButtonDriverInterface() override = default;
    void* abstractSelf() override { return static_cast<Button*>(this); }
};

class LightDriverInterface : public DriverInterface, public LightStrip {
public:
    explicit LightDriverInterface(const std::string& name) : DriverInterface(DriverType::LIGHT, name) {}
    ~LightDriverInterface() override = default;
    void* abstractSelf() override { return static_cast<LightStrip*>(this); }
};

class HapticsMotorDriverInterface : public DriverInterface, public Haptics {
public:
    explicit HapticsMotorDriverInterface(const std::string& name) : DriverInterface(DriverType::HAPTICS, name) {}
    ~HapticsMotorDriverInterface() override = default;
    void* abstractSelf() override { return static_cast<Haptics*>(this); }
};

class SerialDriverInterface : public DriverInterface, public HWSerialWrapper {
public:
    explicit SerialDriverInterface(const std::string& name) : DriverInterface(DriverType::SERIAL_JACK, name) {}
    ~SerialDriverInterface() override = default;
    void* abstractSelf() override { return static_cast<HWSerialWrapper*>(this); }
};

class HttpClientDriverInterface : public DriverInterface, public HttpClientInterface {
public:
    explicit HttpClientDriverInterface(const std::string& name) : DriverInterface(DriverType::HTTP_CLIENT, name) {}
    ~HttpClientDriverInterface() override = default;
    void* abstractSelf() override { return static_cast<HttpClientInterface*>(this); }
};

class PeerCommsDriverInterface : public DriverInterface, public PeerCommsInterface {
public:
    explicit PeerCommsDriverInterface(const std::string& name) : DriverInterface(DriverType::PEER_COMMS, name) {}
    ~PeerCommsDriverInterface() override = default;
    void* abstractSelf() override { return static_cast<PeerCommsInterface*>(this); }
};

class PlatformClockDriverInterface : public DriverInterface, public PlatformClock {
public:
    explicit PlatformClockDriverInterface(const std::string& name) : DriverInterface(DriverType::PLATFORM_CLOCK, name) {}
    ~PlatformClockDriverInterface() override = default;
    void* abstractSelf() override { return static_cast<PlatformClock*>(this); }
};

class LoggerDriverInterface : public DriverInterface, public LoggerInterface {
public:
    explicit LoggerDriverInterface(const std::string& name) : DriverInterface(DriverType::LOGGER, name) {}
    ~LoggerDriverInterface() override = default;
    void* abstractSelf() override { return static_cast<LoggerInterface*>(this); }
};

class StorageDriverInterface : public DriverInterface, public StorageInterface {
public:
    explicit StorageDriverInterface(const std::string& name) : DriverInterface(DriverType::STORAGE, name) {}
    ~StorageDriverInterface() override = default;
    void* abstractSelf() override { return static_cast<StorageInterface*>(this); }
};

class FirmwareStoreDriverInterface : public DriverInterface, public FirmwareStoreInterface {
public:
    /** Registers under `name`, as every driver does. */
    explicit FirmwareStoreDriverInterface(const std::string& name)
        : DriverInterface(DriverType::FIRMWARE_STORE, name) {}
    /** Lets a derived store clean up through this base pointer. */
    ~FirmwareStoreDriverInterface() override = default;
    /** The FirmwareStoreInterface side, for Device::getPeripheral. */
    void* abstractSelf() override { return static_cast<FirmwareStoreInterface*>(this); }
};

class MeshDriverInterface : public DriverInterface, public MeshInterface {
public:
    /** Registers under `name`, as every driver does. */
    explicit MeshDriverInterface(const std::string& name)
        : DriverInterface(DriverType::MESH, name) {}
    /** Lets a derived driver clean up through this base pointer. */
    ~MeshDriverInterface() override = default;
    /** The MeshInterface side, for Device::getPeripheral. */
    void* abstractSelf() override { return static_cast<MeshInterface*>(this); }
};

class UplinkDriverInterface : public DriverInterface, public UplinkInterface {
public:
    /** Registers under `name`, as every driver does. */
    explicit UplinkDriverInterface(const std::string& name)
        : DriverInterface(DriverType::UPLINK, name) {}
    /** Lets a derived driver clean up through this base pointer. */
    ~UplinkDriverInterface() override = default;
    /** The UplinkInterface side, for Device::getPeripheral. */
    void* abstractSelf() override { return static_cast<UplinkInterface*>(this); }
};

class MqttClientDriverInterface : public DriverInterface, public MqttClientInterface {
public:
    /** Registers under `name`, as every driver does. */
    explicit MqttClientDriverInterface(const std::string& name)
        : DriverInterface(DriverType::MQTT_CLIENT, name) {}
    /** Lets a derived driver clean up through this base pointer. */
    ~MqttClientDriverInterface() override = default;
    /** The MqttClientInterface side, for Device::getPeripheral. */
    void* abstractSelf() override { return static_cast<MqttClientInterface*>(this); }
};

class TimeSyncDriverInterface : public DriverInterface, public TimeSyncInterface {
public:
    /** Registers under `name`, as every driver does. */
    explicit TimeSyncDriverInterface(const std::string& name)
        : DriverInterface(DriverType::TIME_SYNC, name) {}
    /** Lets a derived driver clean up through this base pointer. */
    ~TimeSyncDriverInterface() override = default;
    /** The TimeSyncInterface side, for Device::getPeripheral. */
    void* abstractSelf() override { return static_cast<TimeSyncInterface*>(this); }
};

class NfcDriverInterface : public DriverInterface, public NfcInterface {
public:
    /** Registers under `name`, as every driver does. */
    explicit NfcDriverInterface(const std::string& name)
        : DriverInterface(DriverType::NFC, name) {}
    /** Lets a derived driver clean up through this base pointer. */
    ~NfcDriverInterface() override = default;
    /** The NfcInterface side, for Device::getPeripheral. */
    void* abstractSelf() override { return static_cast<NfcInterface*>(this); }
};
