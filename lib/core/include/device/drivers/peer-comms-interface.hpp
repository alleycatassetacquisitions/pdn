#pragma once

#include <cstdint>
#include <functional>
#include "peer-comms-types.hpp"
#include "utils/simple-timer.hpp"

enum class PeerCommsState {
    ENABLED,
    DISABLED,
};

class PeerCommsInterface {
public:
    using PacketCallback = std::function<void(const uint8_t* src, const uint8_t* data, const size_t length, void* ctx)>;
    // Fired once per outbound packet the driver accepted, either when the radio
    // reports its MAC-layer result or when the radio refused the frame outright and
    // will report nothing. A queued frame dropped by disable(), cancellation or
    // expiry can go unreported. `dst`/`data`/`length` mirror the send; `success` is
    // the verdict. Drives the reliable transport's ack in place of a round-trip
    // ack packet. A driver that accepts a frame owes this callback: it is the only
    // delivery signal the reliable layer gets, and a frame never reported is one it
    // waits on until its own timer gives up. Defaulted to a no-op only so a driver
    // with no send callback at all still satisfies the interface -- a driver that
    // takes frames and leaves this unset starves the layer above it.
    using SendStatusCallback = std::function<void(const uint8_t* dst, const uint8_t* data, const size_t length, bool success, void* ctx)>;

    virtual ~PeerCommsInterface() = default;
    virtual int sendData(const uint8_t* dst, PktType packetType, const uint8_t* data, const size_t length) = 0;

    /**
     * Sends only while the given deadline is live. Queuing drivers copy the deadline
     * and honor it both on initial submission and on software retry.
     */
    virtual int sendDataWithDeadline(const uint8_t* dst, PktType packetType, const uint8_t* data,
                                     size_t length, SimpleTimer deadline) {
        return deadline.expired() ? -1 : sendData(dst, packetType, data, length);
    }

    /**
     * Drops exact matching frames from the local send queue and suppresses software
     * retries of a matching in-flight send. Does not retract radio submissions
     * or invoke the send-status handler inline.
     * Drivers that submit synchronously and never retry need not override.
     */
    virtual void cancelPendingSends(const uint8_t*, PktType, const uint8_t*, size_t) {}

    virtual void setPacketHandler(PktType packetType, PacketCallback callback, void* ctx) = 0;
    virtual void clearPacketHandler(PktType packetType) = 0;
    virtual void setSendStatusHandler(PktType packetType, SendStatusCallback callback, void* ctx) { (void)packetType; (void)callback; (void)ctx; }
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

    // Returns the last observed RSSI for a peer, or RSSI_UNKNOWN if none.
    virtual int getRssiForPeer(const uint8_t* macAddr) {
        (void)macAddr;
        return RSSI_UNKNOWN;
    }

protected:

};