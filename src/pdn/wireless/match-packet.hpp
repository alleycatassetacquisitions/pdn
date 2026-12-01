#pragma once

#include <cstdint>

#include "id-generator.hpp"
#include "utils/uuid-bytes.hpp"
#include "wireless/reliable-channel.hpp"

struct MatchPacket {
    char matchId[IdGenerator::UUID_BUFFER_SIZE];
    char playerId[5];
    uint8_t isHunter;
    long playerDrawTime;  // raw reaction time, before any boost
    uint32_t boostMs;     // posse boost the sender earned; 0 without supporters
    int command;
    uint8_t seqId;
} __attribute__((packed));

struct RegisteredMatchPacket {
    MatchPacket gameplay;
    uint8_t registeredPlayer[UUIDBytes::SIZE];
    uint8_t registeredTeam[UUIDBytes::SIZE];
} __attribute__((packed));

/** Carries both match frame lengths under one sequence space and retry policy. */
class MatchFrameChannel final : public ReliableChannelBase {
public:
    using ReliableChannelBase::ReliableChannelBase;
    using OnReceive =
    std::function<void(const uint8_t*, const MatchPacket&, const RegisteredMatchPacket*)>;
    using OnDelivered = std::function<void(uint8_t, const uint8_t*)>;

    /** Registers the match handler; registration bytes accompany only registered commands. */
    void onReceive(OnReceive callback) { receive = std::move(callback); }

    /** Observes delivery of a pending reliable frame of either length. */
    void setOnDelivered(OnDelivered callback) { delivered = std::move(callback); }

    /** Stamps and queues exactly the wire shape selected by the command. */
    uint8_t sendReliable(const uint8_t* mac, RegisteredMatchPacket& packet,
                         Resender::SendMode mode);

    /** Validates the frame shape before deduplication and dispatch. */
    bool deliverBytes(const uint8_t* from, const uint8_t* data, size_t length) override;

    /** Resolves a pending send using the sequence in the common prefix. */
    void onSendResult(const uint8_t* to, const uint8_t* data, size_t length, bool success) override;

    /** MatchManager owns this channel directly; its base wire shape is the legacy frame. */
    size_t payloadSize() const override { return sizeof(MatchPacket); }

private:
    OnReceive receive;
    OnDelivered delivered;
};

namespace MatchCmd {
constexpr int SEND_MATCH_ID = 6;
constexpr int MATCH_ID_ACK = 7;
constexpr int MATCH_ROLE_MISMATCH = 8;
constexpr int DRAW_RESULT = 9;
constexpr int NEVER_PRESSED = 10;
// An original SEND_MATCH_ID ignores boostMs. The marker prompts a non-readying
// acceptance from registered successors, not a second gameplay handshake.
constexpr uint32_t REGISTRATION_OFFER = 0x52454731;  // REG1
constexpr int ACCEPT_REGISTRATION = 11;
constexpr int SEND_REGISTERED_MATCH_ID = 12;
constexpr int REGISTERED_MATCH_ID_ACK = 13;

/** Only the negotiated handshake commands carry the registered payload. */
constexpr bool isRegistered(int command) {
    return command == SEND_REGISTERED_MATCH_ID || command == REGISTERED_MATCH_ID_ACK;
}
}

struct MatchCommand {
    const uint8_t* wifiMacAddr;
    int command;
    char matchId[IdGenerator::UUID_BUFFER_SIZE];
    char playerId[5];
    bool isHunter;
    long playerDrawTime;
    unsigned long boostMs = 0;

    /** Decoded match frame received from macAddress. */
    MatchCommand(const uint8_t* macAddress, int command, const char* matchId, const char* playerId,
                 long playerDrawTime, bool isHunter)
        : wifiMacAddr(macAddress)
        , command(command)
        , isHunter(isHunter)
        , playerDrawTime(playerDrawTime) {
        IdGenerator::copyId(this->matchId, matchId);
        IdGenerator::copyId(this->playerId, playerId);
    }
};
