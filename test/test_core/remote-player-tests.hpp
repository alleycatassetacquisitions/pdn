#pragma once

#include <vector>

#include "device-mock.hpp"
#include "utility-tests.hpp"
#include "wireless/remote-player-manager.hpp"

using RemotePlayerManagerTest = TimerTestSuite;

TEST_F(RemotePlayerManagerTest, onlyExactPlayerInfoLengthAddsAPlayer) {
    testing::NiceMock<MockPeerComms> radio;
    RemotePlayerManager sender(&radio);
    RemotePlayerManager receiver(&radio);
    Player player;
    std::vector<uint8_t> frame;
    EXPECT_CALL(radio, sendData(testing::_, PktType::kPlayerInfoBroadcast, testing::_, testing::_))
    .WillOnce([&frame](const uint8_t*, PktType, const uint8_t* data, size_t length) {
        frame.assign(data, data + length);
        return 1;
    });
    sender.StartBroadcastingPlayerInfo(&player, 5000);
    const size_t length = frame.size();
    ASSERT_FALSE(frame.empty());
    frame.push_back(0);
    const uint8_t senderMac[6] = {0x0A, 1, 2, 3, 4, 5};
    EXPECT_EQ(receiver.ProcessPlayerInfoPkt(senderMac, frame.data(), length - 1), -1);
    EXPECT_EQ(receiver.ProcessPlayerInfoPkt(senderMac, frame.data(), length + 1), -1);
    EXPECT_EQ(receiver.getRemotePlayerCount(), 0);
    EXPECT_FALSE(receiver.consumePacketReceived());

    EXPECT_EQ(receiver.ProcessPlayerInfoPkt(senderMac, frame.data(), length), 0);
    EXPECT_EQ(receiver.getRemotePlayerCount(), 1);
    EXPECT_TRUE(receiver.consumePacketReceived());
}
