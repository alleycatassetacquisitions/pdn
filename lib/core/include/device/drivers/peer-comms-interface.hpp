#pragma once

#include <cstdint>
#include <functional>
#include "peer-comms-types.hpp"

enum class PeerCommsState {
    ENABLED,
    DISABLED,
};

class PeerCommsInterface {
public:
    using PacketCallback = std::function<void(const uint8_t* src, const uint8_t* data, const size_t length, void* ctx)>;
    // Accepted packets report the radio verdict or immediate radio refusal; this is
    // reliable transport's only delivery signal. disable() can drop frames silently.
    using SendStatusCallback = std::function<void(const uint8_t* dst, const uint8_t* data,
                                                  const size_t length, bool success, void* ctx)>;

    virtual ~PeerCommsInterface() = default;
    virtual int sendData(const uint8_t* dst, PktType packetType, const uint8_t* data, const size_t length) = 0;
    virtual void setPacketHandler(PktType packetType, PacketCallback callback, void* ctx) = 0;
    virtual void clearPacketHandler(PktType packetType) = 0;
    /** Registers a per-type send report when the transport supports it. */
    virtual void setSendStatusHandler(PktType, const SendStatusCallback&, void*) {}
    /** Stops send reports for this packet type. */
    virtual void clearSendStatusHandler(PktType) {}

    /** True when no frame is queued or awaiting its send report; transports without send reports answer true. */
    virtual bool isSendQueueEmpty() { return true; }

    virtual const uint8_t* getGlobalBroadcastAddress() = 0;
    virtual uint8_t* getMacAddress() = 0;
    virtual void setPeerCommsState(PeerCommsState state) = 0;
    virtual PeerCommsState getPeerCommsState() = 0;
    /** Brings up the peer-to-peer radio. */
    virtual void enable() = 0;
    /** Tears down the peer-to-peer radio. */
    virtual void disable() = 0;

    // No reading for this peer; below every real dBm so a miss reads as the weakest signal.
    static constexpr int RSSI_UNKNOWN = -128;

    /** Returns the last observed signal strength in dBm or RSSI_UNKNOWN. */
    virtual int getRssiForPeer(const uint8_t* macAddr) {
        (void)macAddr;
        return RSSI_UNKNOWN;
    }

protected:

};