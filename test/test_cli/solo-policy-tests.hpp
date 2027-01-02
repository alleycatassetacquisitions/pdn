#pragma once

#include "posse-orientation-tests.hpp"

class SoloPolicy : public PosseOrientation {
protected:
    void expectSolo() {
        for (int i : {0, 1}) {
            EXPECT_TRUE(posse(i)->isChampion());
            EXPECT_TRUE(posse(i)->getSupporterChainPeers().empty());
            EXPECT_EQ(posse(i)->getBoostMs(), 0u);
            ASSERT_NE(posse(i)->getChampionMac(), nullptr);
            EXPECT_EQ(
            memcmp(posse(i)->getChampionMac(), devices[i].peerCommsDriver->getMacAddress(), 6), 0);
        }
    }
};

TEST_F(SoloPolicy, lateCablesCannotEnrollOrDemoteEitherDuelist) {
    ASSERT_NO_FATAL_FAILURE(attachBoth(1));
    for (int i : {2, 3}) {
        EXPECT_EQ(stateOf(i), IDLE);
        devices[i].primaryButtonDriver->execCallback(ButtonInteraction::PRESS);
    }
    tick(40);
    for (int i : {0, 1})
        EXPECT_EQ(stateOf(i), MATCH_COUNTDOWN);
    expectSolo();
    ASSERT_NO_FATAL_FAILURE(finish());
    tick(40);
    expectSolo();
    for (int i : {2, 3})
        EXPECT_EQ(stateOf(i), IDLE);
}

TEST_F(SoloPolicy, intermittentTeammateDoesNotChangeMatch) {
    ASSERT_NO_FATAL_FAILURE(countdown(1));
    const std::string id = manager(0)->getCurrentMatch()->getMatchId();
    for (int duration : {8, 40}) {
        ASSERT_TRUE(cables.connect(0, 2));
        tick(70);
        expectSolo();
        ASSERT_TRUE(cables.disconnect(0, 2));
        tick(duration);
    }
    ASSERT_TRUE(cables.connect(0, 2));
    tick(70);
    expectSolo();
    for (int i : {0, 1}) {
        ASSERT_EQ(stateOf(i), MATCH_COUNTDOWN);
        EXPECT_EQ(manager(i)->getCurrentMatch()->getMatchId(), id);
    }
    finish();
}

TEST_F(SoloPolicy, preformedChainStaysIndependent) {
    devices.push_back(cli::DeviceFactory::createDevice(4, true));
    ASSERT_TRUE(stepUntil([this]() { return stateOf(4) == IDLE; }, 2400));
    ASSERT_NO_FATAL_FAILURE(countdown(1));
    ASSERT_TRUE(cables.connect(2, 4));
    tick(160);
    expectMember(4, 2);
    ASSERT_TRUE(cables.connect(0, 2));
    tick(250);
    expectSolo();
    expectMember(4, 2);
    finish();
}

TEST_F(SoloPolicy, bountySupporterCannotAcceptReversedDuel) {
    ASSERT_TRUE(cables.connect(3, 1));
    tick(300);
    expectMember(3, 1);
    ASSERT_TRUE(cables.connect(1, 0));
    for (int i = 0; i < 1600; ++i) {
        step();
        ASSERT_EQ(stateOf(0), IDLE);
        ASSERT_EQ(stateOf(1), SUPPORTER_READY);
    }
    expectMember(3, 1);
    ASSERT_TRUE(cables.disconnect(3, 1));
    ASSERT_TRUE(stepUntil(
    [this]() { return stateOf(0) == MATCH_COUNTDOWN && stateOf(1) == MATCH_COUNTDOWN; }, 2000));
    finish();
}

TEST_F(SoloPolicy, bothExistingPossesKeepTheirChampions) {
    ASSERT_TRUE(cables.connect(0, 2));
    ASSERT_TRUE(cables.connect(3, 1));
    tick(300);
    ASSERT_TRUE(cables.connect(1, 0));
    tick(1600);
    expectMember(2, 0);
    expectMember(3, 1);
    for (int i : {0, 1, 2, 3}) {
        EXPECT_FALSE(manager(i)->getCurrentMatch());
        EXPECT_EQ(manager(i)->getStoredMatchCount(), 0u);
    }
}
