#pragma once

#include "idle-handshake-tests.hpp"

class DuelDirection : public IdleHandshakeTests {
protected:
    void SetUp() override {
        IdleHandshakeTests::SetUp();
        devices.push_back(cli::DeviceFactory::createDevice(3, false));
        // Uniform broker routing makes connect(a,b) wire a.OUT to b.IN. The players
        // still advertise their own real roles: Hunter, Bounty, Hunter, Bounty.
        for (cli::DeviceInstance& device : devices) {
            cables.registerDevice(device.deviceIndex, device.serialOutDriver, device.serialInDriver,
                                  true);
        }
        ASSERT_TRUE(stepUntil(
        [this]() {
            return stateOf(0) == IDLE && stateOf(1) == IDLE && stateOf(2) == IDLE &&
                   stateOf(3) == IDLE;
        },
        2400));
    }

    void tick(int count) {
        for (int i = 0; i < count; ++i)
            step();
    }

    void countdown(int output) {
        const int input = 1 - output;
        ASSERT_TRUE(cables.connect(output, input));
        const unsigned long start = clock.now;
        const bool ready = stepUntil(
        [this]() { return stateOf(0) == MATCH_COUNTDOWN && stateOf(1) == MATCH_COUNTDOWN; }, 1600);
        EXPECT_EQ(devices[output].pdn->getRemoteDeviceCoordinator()->getJackStatus(
                  SerialIdentifier::OUTPUT_JACK),
                  JackStatus::CONNECTED);
        EXPECT_EQ(devices[input].pdn->getRemoteDeviceCoordinator()->getJackStatus(
                  SerialIdentifier::INPUT_JACK),
                  JackStatus::CONNECTED);
        ASSERT_TRUE(ready) << stateOf(0) << "," << stateOf(1);
        ASSERT_TRUE(manager(0)->getCurrentMatch() && manager(1)->getCurrentMatch());
        EXPECT_STREQ(manager(0)->getCurrentMatch()->getMatchId(),
                     manager(1)->getCurrentMatch()->getMatchId());
        EXPECT_STREQ(manager(0)->getCurrentMatch()->getBountyId(),
                     devices[1].player->getUserID().c_str());
        EXPECT_STREQ(manager(1)->getCurrentMatch()->getHunterId(),
                     devices[0].player->getUserID().c_str());
        RecordProperty("setup_ms", int(clock.now - start));
    }

    void finish() {
        ASSERT_TRUE(stepUntil(
        [this]() {
            return manager(0)->getStoredMatchCount() == 1 && manager(1)->getStoredMatchCount() == 1;
        },
        1800));
        for (int i = 0; i < 4; ++i)
            EXPECT_EQ(devices[i].player->getMatchesPlayed(), i < 2 ? 1 : 0);
    }

    cli::SerialCableBroker& cables = cli::SerialCableBroker::getInstance();
};

class SoloPair : public DuelDirection, public testing::WithParamInterface<int> {};

TEST_P(SoloPair, bothPlayersCompleteOneDuel) {
    ASSERT_NO_FATAL_FAILURE(countdown(GetParam()));
    finish();
}

INSTANTIATE_TEST_SUITE_P(Cable, SoloPair, testing::Values(0, 1));

TEST_F(DuelDirection, establishedSupporters) {
    ASSERT_TRUE(cables.connect(2, 0));
    ASSERT_TRUE(cables.connect(1, 3));
    ASSERT_TRUE(stepUntil(
    [this]() { return stateOf(2) == SUPPORTER_READY && stateOf(3) == SUPPORTER_READY; }, 300));
    ASSERT_NO_FATAL_FAILURE(countdown(0));
    tick(60);
    for (int index : {2, 3})
        devices[index].primaryButtonDriver->execCallback(ButtonInteraction::PRESS);
    tick(60);
    for (int index : {0, 1})
        EXPECT_EQ(devices[index].gameSession->getContext().posseManager->getBoostMs(),
                  PosseManager::BOOST_PER_SUPPORTER_MS);
    finish();
}

TEST_F(DuelDirection, establishedSupporterCannotStartReverseDuel) {
    ASSERT_TRUE(cables.connect(0, 2));
    ASSERT_TRUE(stepUntil([this]() { return stateOf(0) == SUPPORTER_READY; }, 300));
    ASSERT_TRUE(cables.connect(1, 0));
    tick(1600);
    EXPECT_EQ(stateOf(0), SUPPORTER_READY);
    EXPECT_EQ(stateOf(1), IDLE);
    for (int i : {0, 1, 2})
        EXPECT_FALSE(manager(i)->getCurrentMatch());
}

TEST_F(DuelDirection, reverseDisconnectAndSwapEnds) {
    ASSERT_NO_FATAL_FAILURE(countdown(1));
    ASSERT_TRUE(cables.disconnect(1, 0));
    ASSERT_TRUE(stepUntil([this]() { return stateOf(0) == IDLE && stateOf(1) == IDLE; }, 1000));
    for (int i : {0, 1}) {
        EXPECT_FALSE(manager(i)->getCurrentMatch());
        EXPECT_EQ(manager(i)->getStoredMatchCount(), 0u);
    }
    ASSERT_NO_FATAL_FAILURE(countdown(0));
    finish();
}

TEST_F(DuelDirection, supporterCannotMaskDisconnect) {
    ASSERT_TRUE(cables.connect(2, 0));
    ASSERT_TRUE(stepUntil([this]() { return stateOf(2) == SUPPORTER_READY; }, 300));
    ASSERT_NO_FATAL_FAILURE(countdown(0));
    ASSERT_TRUE(cables.disconnect(0, 1));
    tick(900);
    EXPECT_EQ(stateOf(0), IDLE);
    EXPECT_EQ(stateOf(1), IDLE);
    EXPECT_EQ(stateOf(2), SUPPORTER_READY);
    EXPECT_FALSE(manager(0)->getCurrentMatch());
}

TEST_F(DuelDirection, reversedPairWaitsForContext) {
    devices[1].peerCommsDriver->disable();
    ASSERT_TRUE(cables.connect(1, 0));
    tick(60);
    for (int i : {0, 1}) {
        EXPECT_EQ(stateOf(i), IDLE);
        EXPECT_FALSE(manager(i)->getCurrentMatch());
    }
    devices[1].peerCommsDriver->enable();
    ASSERT_NO_FATAL_FAILURE(countdown(1));
    finish();
}

TEST_F(DuelDirection, swappingEndsDuringCountdownCannotKeepOldDuelAlive) {
    ASSERT_NO_FATAL_FAILURE(countdown(1));
    const std::string id = manager(0)->getCurrentMatch()->getMatchId();
    ASSERT_TRUE(cables.disconnect(1, 0));
    tick(40);
    for (int i : {0, 1})
        ASSERT_EQ(stateOf(i), MATCH_COUNTDOWN);
    ASSERT_TRUE(cables.connect(0, 1));
    ASSERT_TRUE(stepUntil(
    [this]() {
        return devices[0].pdn->getRemoteDeviceCoordinator()->getJackStatus(
               SerialIdentifier::OUTPUT_JACK) == JackStatus::CONNECTED &&
               devices[1].pdn->getRemoteDeviceCoordinator()->getJackStatus(
               SerialIdentifier::INPUT_JACK) == JackStatus::CONNECTED;
    },
    40));
    for (int i : {0, 1}) {
        ASSERT_EQ(stateOf(i), MATCH_COUNTDOWN);
        ASSERT_TRUE(manager(i)->getCurrentMatch());
        ASSERT_EQ(manager(i)->getCurrentMatch()->getMatchId(), id);
    }
    ASSERT_TRUE(stepUntil(
    [this, &id]() {
        for (int i : {0, 1}) {
            if (manager(i)->getCurrentMatch() && manager(i)->getCurrentMatch()->getMatchId() == id)
                return false;
        }
        return true;
    },
    160));
    for (int i : {0, 1})
        EXPECT_EQ(manager(i)->getStoredMatchCount(), 0u);
}
