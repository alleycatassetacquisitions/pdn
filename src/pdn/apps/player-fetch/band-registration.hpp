#pragma once

#include "alleycat-server/desk-transaction.hpp"
#include "game/player-provider.hpp"
#include "utils/simple-timer.hpp"

/** Receives one opt-in desk transaction on the live physical jack, never via radio. */
class BandRegistration {
public:
    /** Claims the desk frame kind for as long as the PDN runs. */
    BandRegistration(RemoteDeviceCoordinator* remoteDeviceCoordinator,
                     PlayerProvider* playerProvider);
    /** Removes the receiver and wipes partial credentials. */
    ~BandRegistration();
    /** Begins an opt-in tenure without authorizing a previous desk transaction. */
    void open();
    /** Stops accepting frames and wipes any uncommitted delivery. */
    void close();
    /** Runs the active cable exchange after the coordinator processes link changes. */
    void sync();
    /** True after the current opted-in cable's offer arrives. */
    bool hasAttempt() const;
    /** True while the screen needs to display a failure. */
    bool hasFailed() const;
    /** Applies an unexpired complete delivery, then confirms it on the cable. */
    bool apply();

private:
    using Message = DeskTransaction::Message;
    enum class Phase : uint8_t {
        CLOSED,
        JOINING,
        WAITING,
        OFFERED,
        WAITING_FOR_LOOKUP,
        CHUNK_NEEDED,
        CHUNK_IN_FLIGHT,
        COMPLETE,
        FAILED,
        APPLIED
    };
    static constexpr unsigned long JOIN_RETRY_MS = 200;
    bool isCurrent() const;
    bool send(Message message, uint16_t offset = 0);
    void onMessage(SerialIdentifier source, const uint8_t* bytes, size_t length);
    void fail();

    RemoteDeviceCoordinator* remoteDeviceCoordinator = nullptr;
    PlayerProvider* playerProvider = nullptr;
    SerialIdentifier jack = SerialIdentifier::OUTPUT_JACK;
    uint32_t session = 0;
    uint32_t join = 0;
    uint32_t transaction = 0;
    std::array<uint8_t, DeskTransaction::DELIVERY_SIZE> delivery{};
    size_t received = 0;
    Phase phase = Phase::CLOSED;
    SimpleTimer deadline;
    SimpleTimer joinRetryTimer;
};
