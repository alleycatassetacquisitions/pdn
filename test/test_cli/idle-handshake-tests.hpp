#pragma once

// A bounty takes a hunter's match handshake only on its idle screen (spec
// quickdraw-match: "an idle Bounty challenger"). Elsewhere it cannot play, so a
// hunter that plugs in must not be counted down, given a loss, or store a duel
// the bounty never saw (#527).

#include <gtest/gtest.h>

#include <functional>

#include "native-driver-tests.hpp"

class SteppedClock : public PlatformClock {
public:
    /** Milliseconds since an arbitrary origin, moved only by the test. */
    unsigned long milliseconds() override { return now; }
    /** UTC milliseconds, moving with milliseconds(). */
    int64_t unixMilliseconds() override { return 1763200000000LL + now; }
    unsigned long now = 1000;
};

// Hunter 0 and bounty 1 fight the first duel while hunter 2 waits idle and
// uncabled. Time moves 5 ms a tick and every player presses as its draw opens.
class IdleHandshakeTests : public CliSimulationTestSuite {
public:
    /** Adds hunter 2 and puts all three PDNs on the stepped clock. */
    void SetUp() override {
        CliSimulationTestSuite::SetUp();
        // cli-main seeds this at boot; a hunter draws the match id from it.
        IdGenerator::initialize(42);
        devices.push_back(cli::DeviceFactory::createDevice(2, true));
        SimpleTimer::setPlatformClock(&clock);
    }

    /** Hands the PDNs back to the real clock before they are destroyed. */
    void TearDown() override {
        SimpleTimer::setPlatformClock(&globalClock);
        CliSimulationTestSuite::TearDown();
    }

    /** The id of the state PDN @p index shows. */
    int stateOf(size_t index) { return devices[index].getCurrentState()->getStateId(); }

    /** The match manager for one simulated PDN. */
    MatchManager* manager(size_t index) {
        return devices[index].gameSession->getContext().matchManager;
    }

    /** One simulator tick. */
    void step() {
        clock.now += 5;
        cli::advanceSimulation(devices);
        for (size_t index = 0; index < devices.size(); index++) {
            if (stateOf(index) == MATCH && !manager(index)->getHasPressedButton()) {
                devices[index].primaryButtonDriver->execCallback(ButtonInteraction::PRESS);
            }
        }
    }

    /** Ticks until @p done or @p maxTicks; @return whether @p done came true. */
    bool stepUntil(const std::function<bool()>& done, int maxTicks) {
        for (int tick = 0; tick < maxTicks; tick++) {
            if (done()) return true;
            step();
        }
        return done();
    }

    /** Cables hunter 0 to the bounty and runs their duel until both have stored it. */
    void playFirstDuel() {
        ASSERT_TRUE(cli::SerialCableBroker::getInstance().connect(0, 1));
        ASSERT_TRUE(stepUntil(
        [this]() {
            return manager(0)->getStoredMatchCount() == 1 && manager(1)->getStoredMatchCount() == 1;
        },
        20000));
        ASSERT_EQ(stateOf(2), IDLE);
        ASSERT_EQ(manager(2)->getStoredMatchCount(), 0u);
    }

    /** Hunter 0 unplugs from the bounty and hunter 2 plugs in. */
    void swapHuntersAndWaitForIdle() {
        ASSERT_TRUE(cli::SerialCableBroker::getInstance().disconnect(0, 1));
        ASSERT_TRUE(cli::SerialCableBroker::getInstance().connect(2, 1));
        ASSERT_TRUE(stepUntil(
        [this]() {
            return stateOf(1) == IDLE || manager(1)->getCurrentMatch().has_value() ||
                   stateOf(2) == MATCH_COUNTDOWN;
        },
        40000));
        ASSERT_EQ(stateOf(1), IDLE);
        // Successful uploads clear stored matches, so check the player's total.
        EXPECT_EQ(devices[2].player->getMatchesPlayed(), 0);
    }

    SteppedClock clock;
};

TEST_F(IdleHandshakeTests, resultScreenIgnoresNewHunter) {
    ASSERT_NO_FATAL_FAILURE(playFirstDuel());
    ASSERT_TRUE(stateOf(1) == MATCH_RESULT || stateOf(1) == WIN || stateOf(1) == LOSE);
    ASSERT_NO_FATAL_FAILURE(swapHuntersAndWaitForIdle());
}

TEST_F(IdleHandshakeTests, sleepingBountyTakesRetryOnceIdle) {
    ASSERT_NO_FATAL_FAILURE(playFirstDuel());
    ASSERT_TRUE(stepUntil([this]() { return stateOf(1) == SLEEP; }, 4000));
    // A fresh cable may still be connecting. Exercise Sleep with the established peer first.
    RemoteDeviceCoordinator* coordinator = devices[1].pdn->getRemoteDeviceCoordinator();
    const SerialIdentifier jack = SerialIdentifier::INPUT_JACK;
    ASSERT_EQ(coordinator->getJackStatus(jack), JackStatus::CONNECTED);
    const uint8_t* peer = coordinator->getPeerMac(jack);
    ASSERT_NE(peer, nullptr);
    manager(1)->listenForMatchEvents(
    MatchCommand(peer, MatchCmd::SEND_MATCH_ID, "sleep", "0010", 0, true));
    ASSERT_FALSE(manager(1)->getCurrentMatch().has_value());
    ASSERT_NO_FATAL_FAILURE(swapHuntersAndWaitForIdle());

    ASSERT_TRUE(stepUntil([this]() { return stateOf(1) == MATCH_COUNTDOWN; }, 2400));
    ASSERT_TRUE(stepUntil([this]() { return stateOf(2) == MATCH_COUNTDOWN; }, 3));
    EXPECT_TRUE(stepUntil(
    [this]() {
        return devices[1].player->getMatchesPlayed() == 2 &&
               devices[2].player->getMatchesPlayed() == 1;
    },
    20000));
}
