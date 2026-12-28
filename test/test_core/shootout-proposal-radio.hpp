#pragma once

#include "device-mock.hpp"
#include "game/shootout-manager.hpp"

namespace proposal_radio {
using Mac = std::array<uint8_t, 6>;
using Roster = std::vector<Mac>;

// Capture what the follower actually unicasts, rather than inventing a nonce or
// peeking at the manager's outstanding request.
inline uint64_t announce(ShootoutManager& manager, MockPeerComms& radio, uint8_t id,
                         const Roster& roster) {
    const Mac head = roster.back();
    radio.lastProposalRequest = 0;
    ON_CALL(radio, sendData(testing::_, PktType::kShootoutCommand,
                            testing::Pointee(static_cast<uint8_t>(ShootoutCmd::PROPOSAL_REQUEST)),
                            testing::_))
    .WillByDefault([&radio, head](const uint8_t* dest, PktType, const uint8_t* data, size_t size) {
        EXPECT_EQ(memcmp(dest, head.data(), head.size()), 0);
        EXPECT_EQ(size, 10u);
        if (size != 10) return -1;
        EXPECT_EQ(data[1], 0);
        uint64_t token = 0;
        for (size_t i = 0; i < 8; ++i)
            token |= uint64_t(data[2 + i]) << (8 * i);
        radio.lastProposalRequest = token;
        return 1;
    });
    manager.onRingClosedReceived(head.data(), id, roster);
    return radio.lastProposalRequest;
}

inline std::vector<uint8_t> snapshot(uint64_t token, const Roster& roster) {
    std::vector<uint8_t> payload;
    for (size_t i = 0; i < 8; ++i)
        payload.push_back(static_cast<uint8_t>(token >> (8 * i)));
    payload.push_back(static_cast<uint8_t>(roster.size()));
    for (const Mac& member : roster)
        payload.insert(payload.end(), member.begin(), member.end());
    return payload;
}

inline void reply(ShootoutManager& manager, const Mac& head, uint8_t id,
                  const std::vector<uint8_t>& payload) {
    manager.onProposalFrame(ShootoutCmd::PROPOSAL_SNAPSHOT, head.data(), id, payload.data(),
                            payload.size());
}

inline void deliver(ShootoutManager& manager, MockPeerComms& radio, uint8_t id,
                    const Roster& roster) {
    const uint64_t token = announce(manager, radio, id, roster);
    ASSERT_NE(token, 0u);
    reply(manager, roster.back(), id, snapshot(token, roster));
}
}  // namespace proposal_radio
