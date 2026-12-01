#pragma once

#include <cstdint>

#include "id-generator.hpp"
#include "utils/uuid-bytes.hpp"

struct MatchPacket {
    char matchId[IdGenerator::UUID_BUFFER_SIZE];
    char playerId[5];
    uint8_t isHunter;
    long playerDrawTime;  // raw reaction time, before any boost
    uint32_t boostMs;     // posse boost the sender earned; 0 without supporters
    int command;
    uint8_t seqId;
    uint8_t registeredPlayer[UUIDBytes::SIZE];
    uint8_t registeredTeam[UUIDBytes::SIZE];
} __attribute__((packed));

namespace MatchCmd {
constexpr int SEND_MATCH_ID = 6;
constexpr int MATCH_ID_ACK = 7;
constexpr int MATCH_ROLE_MISMATCH = 8;
constexpr int DRAW_RESULT = 9;
constexpr int NEVER_PRESSED = 10;
}

struct MatchCommand {
    const uint8_t* wifiMacAddr;
    int command;
    char matchId[IdGenerator::UUID_BUFFER_SIZE];
    char playerId[5];
    bool isHunter;
    long playerDrawTime;
    unsigned long boostMs = 0;
    UUIDBytes registeredPlayer;
    UUIDBytes registeredTeam;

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
