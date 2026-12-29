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
    // Fired once per outbound packet the driver accepted, either when the radio
    // reports its MAC-layer result or when the radio refused the frame outright and
    // will report nothing. A frame accepted and then dropped by disable() is the
    // one case that goes unreported. `dst`/`data`/`length` mirror the send; `success` is
    // the verdict. Drives the reliable transport's ack in place of a round-trip
    // ack packet. A driver that accepts a frame owes this callback: it is the only
    // delivery signal the reliable layer gets, and a frame never reported is one it
    // waits on until its own timer gives up. Defaulted to a no-op only so a driver
    // with no send callback at all still satisfies the interface -- a driver that
    // takes frames and leaves this unset starves the layer above it.
    using SendStatusCallback = std::function<void(const uint8_t* dst, const uint8_t* data,
                                                  const size_t length, bool success, void* ctx)>;

    virtual ~PeerCommsInterface() = default;
    virtual int sendData(const uint8_t* dst, PktType packetType, const uint8_t* data, const size_t length) = 0;
    virtual void setPacketHandler(PktType packetType, PacketCallback callback, void* ctx) = 0;
    virtual void clearPacketHandler(PktType packetType) = 0;
    /** Registers a per-packet-type delivery observer on transports that report send results. */
    virtual void setSendStatusHandler(PktType packetType, const SendStatusCallback& callback,
                                      void* ctx) {
        (void)packetType;
        (void)callback;
        (void)ctx;
    }
    /** Removes the delivery observer for this packet type, if supported. */
    virtual void clearSendStatusHandler(PktType packetType) { (void)packetType; }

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

    // Sentinel for "no reading for this peer". Below every real dBm and below
    // every proximity threshold, so a miss reads as the weakest signal rather than
    // the strongest: a value above a threshold like -50 reads as the nearest tier.
    static constexpr int RSSI_UNKNOWN = -128;

    /** Returns the last observed RSSI for this peer, or RSSI_UNKNOWN if unavailable. */
    virtual int getRssiForPeer(const uint8_t* macAddr) {
        (void)macAddr;
        return RSSI_UNKNOWN;
    }

protected:

};