#pragma once

#include "idle-handshake-tests.hpp"

class DuelDirection : public IdleHandshakeTests {
protected:
    void SetUp() override {
        IdleHandshakeTests::SetUp();
        devices.push_back(cli::DeviceFactory::createDevice(3, false));
        // Uniform broker routing makes connect(a,b) wire a.OUT to b.IN without changing roles.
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
                         devices[champion].peerCommsDriver->getMacAddress(), 6),
                  0);
    }

    void expectSolo() {
        for (int i : {0, 1}) {
            EXPECT_NE(stateOf(i), SUPPORTER_READY);
            if (manager(i)->getCurrentMatch()) {
                EXPECT_TRUE(manager(i)->isSoloDuel());
            } else {
                EXPECT_EQ(manager(i)->getStoredMatchCount(), 1u);
                EXPECT_EQ(manager(i)->getLastMatchDisplay().boostMs, 0u);
            }
        }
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
        EXPECT_EQ(posse(index)->getBoostMs(), PosseManager::BOOST_PER_SUPPORTER_MS);
    finish();
}

TEST_P(SoloPair, existingSupporterCannotStartOrAcceptReverseDuel) {
    const int member = GetParam();
    const int champion = member + 2;
    ASSERT_TRUE(member == 0 ? cables.connect(0, 2) : cables.connect(3, 1));
    ASSERT_TRUE(stepUntil([&]() { return stateOf(member) == SUPPORTER_READY; }, 300));
    ASSERT_TRUE(cables.connect(1, 0));
    for (int i = 0; i < 1600; ++i) {
        step();
        ASSERT_EQ(stateOf(member), SUPPORTER_READY);
        ASSERT_EQ(stateOf(1 - member), IDLE);
    }
    expectMember(champion, member);
    EXPECT_FALSE(manager(member)->getCurrentMatch());
    EXPECT_FALSE(manager(champion)->getCurrentMatch());
    if (member == 0) EXPECT_FALSE(manager(1)->getCurrentMatch());
    ASSERT_TRUE(member == 0 ? cables.disconnect(0, 2) : cables.disconnect(3, 1));
    ASSERT_TRUE(stepUntil(
    [this]() { return stateOf(0) == MATCH_COUNTDOWN && stateOf(1) == MATCH_COUNTDOWN; }, 2000));
    finish();
}

TEST_F(DuelDirection, bothExistingPossesKeepTheirChampions) {
    ASSERT_TRUE(cables.connect(0, 2));
    ASSERT_TRUE(cables.connect(3, 1));
    ASSERT_TRUE(stepUntil(
    [this]() { return stateOf(0) == SUPPORTER_READY && stateOf(1) == SUPPORTER_READY; }, 300));
    ASSERT_TRUE(cables.connect(1, 0));
    tick(1600);
    expectMember(2, 0);
    expectMember(3, 1);
    for (int i : {0, 1, 2, 3}) {
        EXPECT_FALSE(manager(i)->getCurrentMatch());
        EXPECT_EQ(manager(i)->getStoredMatchCount(), 0u);
    }
}

TEST_F(DuelDirection, lateSupportersSeeResultsButCannotBoost) {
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

TEST_F(DuelDirection, reversedDuelStaysSoloThroughResults) {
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
    for (int i : {0, 1}) {
        EXPECT_TRUE(stateOf(i) == WIN || stateOf(i) == LOSE);
        EXPECT_EQ(stateOf(i + 2), IDLE);
    }
    ASSERT_TRUE(stepUntil([this]() { return stateOf(0) == SLEEP && stateOf(1) == SLEEP; }, 4000));
    tick(60);
    for (int i : {2, 3})
        EXPECT_EQ(stateOf(i), IDLE);
}

TEST_F(DuelDirection, intermittentTeammateDoesNotChangeMatch) {
    ASSERT_NO_FATAL_FAILURE(countdown(1));
    const std::string id = manager(0)->getCurrentMatch()->getMatchId();
    for (int duration : {8, 40, 300}) {
        ASSERT_TRUE(cables.connect(0, 2));
        tick(70);
        expectSolo();
        EXPECT_EQ(stateOf(2), IDLE);
        ASSERT_TRUE(cables.disconnect(0, 2));
        tick(duration);
        expectSolo();
        EXPECT_EQ(stateOf(2), IDLE);
    }
    ASSERT_TRUE(cables.connect(0, 2));
    tick(200);
    expectSolo();
    EXPECT_EQ(stateOf(2), IDLE);
    for (int i : {0, 1}) {
        ASSERT_EQ(stateOf(i), MATCH_COUNTDOWN);
        ASSERT_TRUE(manager(i)->getCurrentMatch());
        EXPECT_EQ(manager(i)->getCurrentMatch()->getMatchId(), id);
    }
    finish();
}

TEST_F(DuelDirection, reverseAbortRestoresUnchangedSameSideCables) {
    ASSERT_NO_FATAL_FAILURE(attachBoth(1));
    ASSERT_TRUE(cables.disconnect(1, 0));
    ASSERT_TRUE(stepUntil(
    [this]() { return stateOf(0) == SUPPORTER_READY && stateOf(1) == SUPPORTER_READY; }, 900));
    for (int i : {0, 1}) {
        EXPECT_FALSE(manager(i)->getCurrentMatch());
        EXPECT_EQ(manager(i)->getStoredMatchCount(), 0u);
        expectMember(i + 2, i);
    }
}

TEST_P(SoloPair, neighboringChainStaysIndependentInEitherConnectionOrder) {
    devices.push_back(cli::DeviceFactory::createDevice(4, true));
    ASSERT_TRUE(stepUntil([this]() { return stateOf(4) == IDLE; }, 2400));
    ASSERT_NO_FATAL_FAILURE(countdown(1));
    if (GetParam() == 0) {
        ASSERT_TRUE(cables.connect(2, 4));
        // The supporter screen mounts before the champion's radio announcement arrives.
        ASSERT_TRUE(stepUntil(
        [this]() { return stateOf(2) == SUPPORTER_READY && posse(2)->getChampionMac(); }, 300));
        expectMember(4, 2);
        ASSERT_TRUE(cables.connect(0, 2));
    } else {
        ASSERT_TRUE(cables.connect(0, 2));
        tick(140);
        ASSERT_TRUE(cables.connect(2, 4));
    }
    tick(440);
    expectSolo();
    expectMember(4, 2);
    EXPECT_EQ(posse(4)->getSupporterChainPeers().size(), 1u);
    ASSERT_TRUE(cables.disconnect(0, 2));
    tick(160);
    EXPECT_EQ(posse(4)->getSupporterChainPeers().size(), 1u);
    finish();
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
