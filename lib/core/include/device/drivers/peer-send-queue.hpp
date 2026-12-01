#pragma once

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <deque>

#include "device/drivers/peer-comms-types.hpp"
#include "utils/simple-timer.hpp"

struct PeerSendFrame {
    uint8_t dstMac[6];
    uint8_t* ptr = nullptr;
    size_t len = 0;
    SimpleTimer deadline;

    /** Type stored in the outbound wire header. */
    PktType getType() const { return reinterpret_cast<const DataPktHdr*>(ptr)->packetType; }

    /** Match the full wire payload and its envelope, not just the packet family. */
    bool matches(const uint8_t* dst, PktType type, const uint8_t* data, size_t length) const {
        return getType() == type && len - sizeof(DataPktHdr) == length &&
               std::memcmp(dstMac, dst, sizeof(dstMac)) == 0 &&
               (length == 0 || std::memcmp(ptr + sizeof(DataPktHdr), data, length) == 0);
    }
};

// Owns malloc-backed sends; the driver serializes access. The in-flight buffer
// is kept separate because a radio completion has no handle to identify it.
class PeerSendQueue {
public:
    /** Starts with no pending or claimed sends. */
    PeerSendQueue() = default;
    /** Packet buffers have one queue owner. */
    PeerSendQueue(const PeerSendQueue&) = delete;
    /** Packet buffers have one queue owner. */
    PeerSendQueue& operator=(const PeerSendQueue&) = delete;
    /** Releases all buffers when the queue is torn down. */
    ~PeerSendQueue() {
        clearWaiting();
        std::free(inFlight.ptr);
    }

    /** Takes ownership of a wire frame. */
    void enqueue(const PeerSendFrame& frame) { waiting.push_back(frame); }

    /** Claims one dispatchable frame, skipping those that may no longer be submitted. */
    template <class Allowed> bool claimNext(Allowed allowed) {
        if (hasInFlight()) return false;
        while (!waiting.empty()) {
            PeerSendFrame& frame = waiting.front();
            if (!frame.deadline.expired() && allowed(frame)) {
                inFlight = frame;
                inFlightCancelled = false;
                waiting.pop_front();
                return true;
            }
            std::free(frame.ptr);
            waiting.pop_front();
        }
        return false;
    }

    /** Drops queued matches and forbids retrying a matching claimed frame. */
    template <class Matches> void cancelIf(Matches matches) {
        if (hasInFlight() && matches(inFlight)) inFlightCancelled = true;
        waiting.erase(std::remove_if(waiting.begin(), waiting.end(),
                                     [&matches](const PeerSendFrame& frame) {
                                         if (!matches(frame)) return false;
                                         std::free(frame.ptr);
                                         return true;
                                     }),
                      waiting.end());
    }

    /** Keeps the slot occupied but stops further submissions after cancellation or expiry. */
    bool canSubmitInFlight() { return !inFlightCancelled && !inFlight.deadline.expired(); }

    /** True when the caller must still consume the slot's completion. */
    bool hasInFlight() const { return inFlight.ptr != nullptr; }

    /** True for a claimed frame explicitly canceled before its completion. */
    bool isInFlightCancelled() const { return inFlightCancelled; }

    /** True when neither a claimed nor a waiting frame remains. */
    bool isEmpty() const { return !hasInFlight() && waiting.empty(); }

    /** Frame retained for completion or software retry. */
    const PeerSendFrame& getInFlight() const { return inFlight; }

    /** Transfers ownership after completion or radio teardown. */
    PeerSendFrame releaseInFlight() {
        const PeerSendFrame frame = inFlight;
        inFlight = {};
        inFlightCancelled = false;
        return frame;
    }

    /** Drops waiting frames without releasing the radio's slot. */
    void clearWaiting() {
        for (const PeerSendFrame& frame : waiting)
            std::free(frame.ptr);
        waiting.clear();
    }

private:
    std::deque<PeerSendFrame> waiting;
    PeerSendFrame inFlight{};
    bool inFlightCancelled = false;
};
