#pragma once

#include "duel-direction-tests.hpp"

class PosseOrientation : public DuelDirection {
protected:
    PosseManager* posse(int i) { return devices[i].gameSession->getContext().posseManager; }

    void attachBoth(int output) {
        ASSERT_NO_FATAL_FAILURE(countdown(output));
        ASSERT_TRUE(output == 0 ? cables.connect(2, 0) : cables.connect(0, 2));
        ASSERT_TRUE(output == 0 ? cables.connect(1, 3) : cables.connect(3, 1));
        tick(300);
    }

    void expectMember(int champion, int member) {
        EXPECT_TRUE(posse(champion)->isChampion());
        ASSERT_EQ(stateOf(member), SUPPORTER_READY);
        ASSERT_NE(posse(member)->getChampionMac(), nullptr);
        EXPECT_EQ(memcmp(posse(member)->getChampionMac(),
                         devices[champion].pdn->getWirelessManager()->getMacAddress(), 6),
                  0);
    }
};

TEST_F(PosseOrientation, forwardLateResults) {
    ASSERT_NO_FATAL_FAILURE(attachBoth(0));
    for (int i : {0, 1}) {
        expectMember(i, i + 2);
        EXPECT_EQ(posse(i)->getSupporterChainPeers().size(), 1u);
        devices[i + 2].primaryButtonDriver->execCallback(ButtonInteraction::PRESS);
    }
    tick(40);
    for (int i : {0, 1}) {
        EXPECT_EQ(stateOf(i), MATCH_COUNTDOWN);
        EXPECT_EQ(posse(i)->getBoostMs(), 0u);
    }
    ASSERT_NO_FATAL_FAILURE(finish());
    tick(40);
    for (int i : {0, 1}) {
        ASSERT_TRUE(stateOf(i) == WIN || stateOf(i) == LOSE);
        ASSERT_EQ(stateOf(i + 2), SUPPORTER_READY);
        SupporterReady* screen = static_cast<SupporterReady*>(devices[i + 2].getCurrentState());
        EXPECT_FALSE(screen->hasConfirmed.load());
        EXPECT_EQ(screen->lastResult.load(), stateOf(i) == WIN ? 1 : -1);
    }
}
TEST_F(PosseOrientation, reverseLateResults) {
    ASSERT_NO_FATAL_FAILURE(attachBoth(1));
    ASSERT_NO_FATAL_FAILURE(finish());
    tick(40);
    for (int i : {0, 1}) {
        EXPECT_TRUE(stateOf(i) == WIN || stateOf(i) == LOSE);
        EXPECT_TRUE(posse(i)->getSupporterChainPeers().empty());
        EXPECT_EQ(stateOf(i + 2), IDLE);
    }
}

TEST_F(PosseOrientation, reverseReattach) {
    ASSERT_NO_FATAL_FAILURE(countdown(1));
    ASSERT_TRUE(cables.connect(0, 2));
    tick(150);
    EXPECT_EQ(stateOf(2), IDLE);
    EXPECT_TRUE(posse(0)->getSupporterChainPeers().empty());
    ASSERT_TRUE(cables.disconnect(0, 2));
    tick(300);
    EXPECT_TRUE(posse(0)->getSupporterChainPeers().empty());
    EXPECT_EQ(stateOf(2), IDLE);
    ASSERT_TRUE(cables.connect(0, 2));
    tick(200);
    EXPECT_EQ(stateOf(2), IDLE);
    EXPECT_TRUE(posse(0)->getSupporterChainPeers().empty());
    finish();
}

TEST_F(PosseOrientation, reverseAbortRestoresUnchangedSameSideCables) {
    ASSERT_NO_FATAL_FAILURE(attachBoth(1));
    ASSERT_TRUE(cables.disconnect(1, 0));
    tick(900);
    for (int i : {0, 1}) {
        EXPECT_FALSE(manager(i)->getCurrentMatch());
        EXPECT_EQ(manager(i)->getStoredMatchCount(), 0u);
        expectMember(i + 2, i);
    }
}

TEST_F(PosseOrientation, reverseCompletionReleasesNeighbors) {
    ASSERT_NO_FATAL_FAILURE(attachBoth(1));
    ASSERT_NO_FATAL_FAILURE(finish());
    ASSERT_TRUE(stepUntil([this]() { return stateOf(0) == SLEEP && stateOf(1) == SLEEP; }, 4000));
    tick(60);
    EXPECT_EQ(stateOf(2), IDLE);
    EXPECT_EQ(stateOf(3), IDLE);
}

TEST_F(PosseOrientation, reverseTwoDeep) {
    devices.push_back(cli::DeviceFactory::createDevice(4, true));
    ASSERT_NO_FATAL_FAILURE(countdown(1));
    ASSERT_TRUE(cables.connect(0, 2));
    tick(140);
    ASSERT_TRUE(cables.connect(2, 4));
    tick(440);
    expectMember(4, 2);
    EXPECT_TRUE(posse(0)->isChampion());
    EXPECT_TRUE(posse(0)->getSupporterChainPeers().empty());
    finish();
}
