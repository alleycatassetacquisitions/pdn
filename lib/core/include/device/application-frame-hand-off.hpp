#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>

#ifdef ESP_PLATFORM
#include <freertos/FreeRTOS.h>
#else
#include <mutex>
#endif

#include "device/application-frame-kind.hpp"
#include "device/hello-liveness.hpp"
#include "device/serial-frame-parser.hpp"
#include "utils/secure-wipe.hpp"

// How an application frame that was accepted for a jack ended.
enum class ApplicationFrameOutcome : uint8_t {
    // Every byte was handed to the jack's UART or, at link-down, the writer had
    // begun it and will finish it. It may still be shifting out, and nothing
    // confirms the peer parsed it.
    WRITTEN,
    // The peer left before the writer took the frame; no byte of it was written.
    DROPPED,
};

// One accepted frame whose outcome is settled.
struct SettledApplicationFrame {
    ApplicationFrameKind kind;
    ApplicationFrameOutcome outcome;
};

// One application frame on its way from the main loop to the HELLO writer,
// which on the ESP32 is another task. offer(), drop() and takeWritten() belong
// to the main loop; takeForWrite() and finish() to the writer.
//
// The two sides share the frame buffer, a plain array, and the state, which is
// atomic and says whose the buffer is. The main loop holds it while EMPTY and
// fills it before publishing OFFERED. The writer's acquisition and main-loop
// revocation share a critical section; the writer holds the buffer through
// WRITING (and SETTLED) until finish(), or the main loop takes it back in
// drop(). Nobody reads or writes the buffer without holding it, so a frame goes
// out whole or not at all, and each side clears the buffer before letting go.
class ApplicationFrameHandOff {
public:
    /** Wipes a frame still waiting; the writer must already be gone. */
    ~ApplicationFrameHandOff() { clearFrame(); }

    struct WriteLease {
        const std::atomic<uint32_t>* session = nullptr;
        const HelloLiveness* liveness = nullptr;
        uint32_t generation = 0;
        unsigned long deadline = 0;
    };

    /**
     * Main loop. Frames `header` (whose length is at most
     * APPLICATION_PAYLOAD_MAX_LEN) and its payload for the writer. False,
     * taking nothing, unless the slot is empty: an earlier frame is still
     * waiting, being written, or written with takeWritten() yet to collect it.
     */
    bool offer(const ApplicationFrameHeader& header, const uint8_t* payload,
               const WriteLease* writeLease = nullptr) {
        // Only this side ever leaves EMPTY, so the buffer cannot change hands
        // between the load and the store that publishes it.
        if (state.load() != State::EMPTY) return false;
        frameLength = encodeApplicationFrame(header, payload, frame);
        frameKind = static_cast<ApplicationFrameKind>(header.kind);
        lease = writeLease == nullptr ? WriteLease{} : *writeLease;
        state.store(State::OFFERED);
        return true;
    }

    /**
     * Writer. The offered frame and its `length`, the caller's to read until
     * it calls finish(), or nullptr when none is waiting.
     */
    const uint8_t* takeForWrite(size_t& length, unsigned long (*getTime)() = nullptr) {
        const WriteLock lock(*this);
        if (state.load() != State::OFFERED) return nullptr;
        const unsigned long now = lease.session != nullptr && getTime != nullptr ? getTime() : 0;
        const bool permitsWrite =
        lease.session == nullptr ||
        (getTime != nullptr && lease.session->load() == lease.generation &&
         lease.liveness->isLiveAt(now) && static_cast<long>(now - lease.deadline) < 0);
        if (!permitsWrite) {
            clearFrame();
            state.store(State::EXPIRED);
            return nullptr;
        }
        state.store(State::WRITING);
        length = frameLength;
        return frame.data();
    }

    /**
     * Writer, once every byte of the frame from takeForWrite() is written.
     * Clears the buffer and lets go of it.
     */
    void finish() {
        clearFrame();
        // A drop() that came too late has already reported this frame, so the
        // slot goes straight back to empty with nothing left to collect.
        State expected = State::WRITING;
        if (!state.compare_exchange_strong(expected, State::WRITTEN)) {
            state.store(State::EMPTY);
        }
    }

    /**
     * Main loop, when the peer the frame was for has gone. Settles whatever
     * the slot holds, so nothing is left to report once another peer is on the
     * jack: DROPPED for a frame the writer had not taken, cleared here;
     * WRITTEN for one it had, which is past recall and will be finished.
     * Empty when there was nothing to settle.
     */
    std::optional<SettledApplicationFrame> drop() {
        const WriteLock lock(*this);
        return dropLocked();
    }

    /** Recognizes withdrawal and revokes the slot in the same ownership decision. */
    template <typename Predicate>
    std::optional<SettledApplicationFrame> dropIfKind(ApplicationFrameKind kind,
                                                      Predicate shouldRevoke) {
        const WriteLock lock(*this);
        if (!shouldRevoke() || state.load() == State::EMPTY || frameKind != kind)
            return std::nullopt;
        return dropLocked();
    }

    /** Whether a frame of this kind is past recall but may still await settlement. */
    bool hasStarted(ApplicationFrameKind kind) const {
        const State seen = state.load();
        return (seen == State::WRITING || seen == State::WRITTEN) && frameKind == kind;
    }

    /**
     * Main loop. The frame the writer finished, exactly once, unless drop()
     * already settled it; the slot is empty from then on.
     */
    std::optional<SettledApplicationFrame> takeWritten() {
        State expected = state.load();
        if ((expected != State::WRITTEN && expected != State::EXPIRED) ||
            !state.compare_exchange_strong(expected, State::EMPTY))
            return std::nullopt;
        return SettledApplicationFrame{frameKind, expected == State::WRITTEN
                                                  ? ApplicationFrameOutcome::WRITTEN
                                                  : ApplicationFrameOutcome::DROPPED};
    }

private:
    std::optional<SettledApplicationFrame> dropLocked() {
        State seen = state.load();
        if (seen == State::OFFERED) {
            clearFrame();
            state.store(State::EMPTY);
            return SettledApplicationFrame{frameKind, ApplicationFrameOutcome::DROPPED};
        }
        if (seen == State::WRITING && state.compare_exchange_strong(seen, State::SETTLED)) {
            return SettledApplicationFrame{frameKind, ApplicationFrameOutcome::WRITTEN};
        }
        if (seen != State::WRITTEN && seen != State::EXPIRED) return std::nullopt;
        state.store(State::EMPTY);
        return SettledApplicationFrame{frameKind, seen == State::WRITTEN
                                                  ? ApplicationFrameOutcome::WRITTEN
                                                  : ApplicationFrameOutcome::DROPPED};
    }
    // SETTLED means the writer still owns the buffer, but drop() reported its outcome.
    enum class State : uint8_t { EMPTY, OFFERED, WRITING, WRITTEN, EXPIRED, SETTLED };

    // No UART, callbacks or blocking SDK work can happen under this lock.
    class WriteLock {
    public:
        /** Serializes ownership transfer with revocation and prevents target task preemption. */
        explicit WriteLock(ApplicationFrameHandOff& slot)
            : slot(slot) {
#ifdef ESP_PLATFORM
            portENTER_CRITICAL(&slot.writeMutex);
#else
            slot.writeMutex.lock();
#endif
        }
        /** Releases the critical section before the caller touches the UART. */
        ~WriteLock() {
#ifdef ESP_PLATFORM
            portEXIT_CRITICAL(&slot.writeMutex);
#else
            slot.writeMutex.unlock();
#endif
        }

    private:
        ApplicationFrameHandOff& slot;
    };

#ifdef ESP_PLATFORM
    portMUX_TYPE writeMutex = portMUX_INITIALIZER_UNLOCKED;
#else
    std::mutex writeMutex;
#endif

    void clearFrame() { secureWipe(frame.data(), frame.size()); }

    ApplicationFrame frame{};
    size_t frameLength = 0;
    WriteLease lease;
    // The main loop's alone: the writer never reads it.
    ApplicationFrameKind frameKind = ApplicationFrameKind::RECORD_KEY;
    std::atomic<State> state{State::EMPTY};
};
