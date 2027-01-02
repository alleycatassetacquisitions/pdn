#pragma once

#include <gtest/gtest.h>
#include <gmock/gmock.h>
#include "game/match-manager.hpp"
#include "game/player.hpp"
#include "device-mock.hpp"
#include "utility-tests.hpp"

// ============================================
// MatchManager Test Fixture
// ============================================

class MatchManagerTestSuite : public testing::Test {
public:
    static constexpr uint8_t INPUT_MAC[6] = {1, 2, 3, 4, 5, 6};

    void SetUp() override {
        fakeClock = new FakePlatformClock();
        SimpleTimer::setPlatformClock(fakeClock);
        fakeClock->setTime(1000);

        using ::testing::_;
        radioTap.attach(device.mockPeerComms);

        matchManager = new MatchManager(device.wirelessManager);
        matchManager->setDuelInvitationHandler([](SerialIdentifier) { return true; });
        player = new Player();
        char playerId[] = "test";
        player->setUserID(playerId);
        matchManager->initialize(player, &mockStorage);
        ON_CALL(mockStorage, write(_, _, _))
            .WillByDefault([](const std::string&, const std::string&, const std::string& value) {
                return value.size();
            });
        ON_CALL(mockStorage, writeUChar(_, _, _)).WillByDefault(::testing::Return(1));
        ON_CALL(mockStorage, readUChar(_, _, _)).WillByDefault(::testing::Return(0));
        ON_CALL(mockStorage, read(_, _, _)).WillByDefault(::testing::Return(""));
        fakeRdc.setConnectedPdn(SerialIdentifier::INPUT_JACK, INPUT_MAC);
        matchManager->setRemoteDeviceCoordinator(&fakeRdc);
        matchManager->clearCurrentMatch();
    }

    void TearDown() override {
        matchManager->clearCurrentMatch();
        delete matchManager;
        delete player;
        SimpleTimer::setPlatformClock(nullptr);
        delete fakeClock;
    }

    // Creates a match from the hunter's perspective via initializeMatch().
    void setupMatchAsHunter() {
        player->setIsHunter(true);
        uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
        matchManager->initializeMatch(dummyMac);
    }

    // Creates a match from the bounty's perspective by synthesizing a
    // SEND_MATCH_ID command from a fake hunter, then reporting the MATCH_ID_ACK delivered.
    void setupMatchAsBounty(const char* matchId = "test-match-id",
                            const char* hunterId = "hunt") {
        player->setIsHunter(false);
        static const uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
        MatchCommand cmd(dummyMac, MatchCmd::SEND_MATCH_ID, matchId, hunterId, 0, true);
        matchManager->listenForMatchEvents(cmd);
        radioTap.confirmLastSend();
    }

    MatchManager* matchManager;
    Player* player;
    MockDevice device;
    MockStorage mockStorage;
    FakeRemoteDeviceCoordinator fakeRdc;
    FakePlatformClock* fakeClock;
    QuickdrawRadioTap radioTap;
};

// initializeMatch hands primeMatch the generator's own buffer rather than a copy,
// so this pins that the id survives as far as the Match. Nothing else in the suite
// reads the generated id — every other test supplies one.
inline void matchManagerInitializeStoresGeneratedMatchId(MatchManagerTestSuite* suite) {
    suite->setupMatchAsHunter();

    ASSERT_TRUE(suite->matchManager->getCurrentMatch().has_value());
    EXPECT_EQ(strlen(suite->matchManager->getCurrentMatch()->getMatchId()),
              IdGenerator::UUID_STRING_LENGTH);
}

// ============================================
// Boost (posse support)
// ============================================

inline void matchManagerSetBoostStoresValue(MatchManager* mm, Player* player) {
    mm->setBoostProvider([]() -> unsigned long { return 75; });
}

inline void matchManagerClearCurrentMatchResetsBoost(MatchManager* mm, Player* player) {
    mm->setBoostProvider([]() -> unsigned long { return 60; });
    player->setIsHunter(true);
    uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeMatch(dummyMac);
    mm->clearCurrentMatch();
}

inline void matchManagerBoostSubtractedFromHunterReactionTime(MatchManagerTestSuite* suite) {
    suite->player->setIsHunter(true);
    uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    suite->matchManager->initializeMatch(dummyMac);

    suite->matchManager->setBoostProvider([]() -> unsigned long { return 50; });
    suite->fakeClock->setTime(10000);
    suite->matchManager->setMatchLocalStartTime(10000);
    suite->fakeClock->setTime(10200);  // 200ms reaction

    parameterizedCallbackFunction callback = suite->matchManager->getMatchButtonPush();
    callback(suite->matchManager);

    EXPECT_EQ(suite->matchManager->getCurrentMatch()->getHunterDrawTime(), 200u)
    << "the record keeps the raw time";
    ASSERT_NE(suite->radioTap.lastFrame(), nullptr);
    EXPECT_EQ(suite->radioTap.lastFrame()->playerDrawTime, 200);
    EXPECT_EQ(suite->radioTap.lastFrame()->boostMs, 50u);
    suite->matchManager->finalizeMatch();
    EXPECT_EQ(suite->matchManager->getLastMatchDisplay().myTimeMs, 150);
}

inline void matchManagerResultSnapshotCarriesOnlyThisMatchsPenalty(MatchManagerTestSuite* suite) {
    suite->player->setIsHunter(true);
    uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    suite->matchManager->initializeMatch(dummyMac);
    parameterizedCallbackFunction masher = suite->matchManager->getButtonMasher();
    masher(suite->matchManager);
    masher(suite->matchManager);

    suite->matchManager->setMatchLocalStartTime(suite->fakeClock->milliseconds());
    suite->fakeClock->advance(200);
    suite->matchManager->getMatchButtonPush()(suite->matchManager);
    EXPECT_EQ(suite->matchManager->getCurrentMatch()->getHunterDrawTime(), 350u);
    suite->matchManager->finalizeMatch();
    EXPECT_EQ(suite->matchManager->getLastMatchDisplay().penaltyMs, 150u);

    suite->matchManager->initializeMatch(dummyMac);
    suite->matchManager->sendNeverPressed(4000);
    suite->matchManager->finalizeMatch();
    EXPECT_EQ(suite->matchManager->getLastMatchDisplay().penaltyMs, 0u)
    << "a match that was never pressed showed the previous match's penalty";
}

// ============================================
// Match Initialization / Handshake Tests
// ============================================

inline void matchManagerInitializeCreatesMatch(MatchManager* mm, Player* player) {
    player->setIsHunter(true);
    uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeMatch(dummyMac);

    ASSERT_TRUE(mm->getCurrentMatch().has_value());
    EXPECT_STREQ(mm->getCurrentMatch()->getHunterId(), player->getUserID().c_str());
    EXPECT_EQ(mm->getCurrentMatch()->getHunterDrawTime(), 0);
    EXPECT_EQ(mm->getCurrentMatch()->getBountyDrawTime(), 0);
}

inline void matchManagerInitializePreventsDoubleActive(MatchManager* mm, Player* player) {
    player->setIsHunter(true);
    uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeMatch(dummyMac);
    ASSERT_TRUE(mm->getCurrentMatch().has_value());

    std::string firstId(mm->getCurrentMatch()->getMatchId());

    mm->initializeMatch(dummyMac);  // should be ignored
    EXPECT_STREQ(mm->getCurrentMatch()->getMatchId(), firstId.c_str());
}

inline void matchManagerBountyReceivesMatchViaHandshake(MatchManager* mm, Player* player) {
    player->setIsHunter(false);
    static const uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    MatchCommand cmd(dummyMac, MatchCmd::SEND_MATCH_ID, "received-match", "hunt", 0, true);
    mm->listenForMatchEvents(cmd);

    ASSERT_TRUE(mm->getCurrentMatch().has_value());
    EXPECT_STREQ(mm->getCurrentMatch()->getMatchId(), "received-match");
    EXPECT_STREQ(mm->getCurrentMatch()->getHunterId(), "hunt");
    EXPECT_STREQ(mm->getCurrentMatch()->getBountyId(), player->getUserID().c_str());
}

// ============================================
// Win Determination Tests
// ============================================

inline void matchManagerHunterWinsWhenFaster(MatchManager* mm, Player* player) {
    player->setIsHunter(true);
    uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeMatch(dummyMac);
    mm->setHunterDrawTime(200);
    mm->setBountyDrawTime(300);
    mm->setReceivedDrawResult();

    EXPECT_TRUE(mm->didWin());
}

inline void matchManagerHunterLosesWhenSlower(MatchManager* mm, Player* player) {
    player->setIsHunter(true);
    uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeMatch(dummyMac);
    mm->setHunterDrawTime(350);
    mm->setBountyDrawTime(200);
    mm->setReceivedDrawResult();

    EXPECT_FALSE(mm->didWin());
}

inline void matchManagerBountyWinsWhenFaster(MatchManager* mm, Player* player) {
    player->setIsHunter(false);
    static const uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    MatchCommand cmd(dummyMac, MatchCmd::SEND_MATCH_ID, "match-3", "hunt", 0, true);
    mm->listenForMatchEvents(cmd);
    mm->setHunterDrawTime(400);
    mm->setBountyDrawTime(250);
    mm->setReceivedDrawResult();

    EXPECT_TRUE(mm->didWin());
}

inline void matchManagerBountyLosesWhenSlower(MatchManager* mm, Player* player) {
    player->setIsHunter(false);
    static const uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    MatchCommand cmd(dummyMac, MatchCmd::SEND_MATCH_ID, "match-4", "hunt", 0, true);
    mm->listenForMatchEvents(cmd);
    mm->setHunterDrawTime(150);
    mm->setBountyDrawTime(300);
    mm->setReceivedDrawResult();

    EXPECT_FALSE(mm->didWin());
}

inline void matchManagerHunterWinsWhenBountyNeverPressed(MatchManager* mm, Player* player) {
    player->setIsHunter(true);
    uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeMatch(dummyMac);
    mm->setHunterDrawTime(250);
    mm->setOpponentNeverPressed();

    EXPECT_TRUE(mm->didWin());
}

inline void matchManagerBountyWinsWhenHunterNeverPressed(MatchManager* mm, Player* player) {
    player->setIsHunter(false);
    static const uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    MatchCommand cmd(dummyMac, MatchCmd::SEND_MATCH_ID, "match-6", "hunt", 0, true);
    mm->listenForMatchEvents(cmd);
    mm->setBountyDrawTime(300);
    mm->setOpponentNeverPressed();

    EXPECT_TRUE(mm->didWin());
}

// ============================================
// Match State Tests
// ============================================

inline void matchManagerTracksMatchState(MatchManager* mm, Player* player) {
    player->setIsHunter(true);
    uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeMatch(dummyMac);

    EXPECT_FALSE(mm->getHasReceivedDrawResult());
    EXPECT_FALSE(mm->getHasPressedButton());
    EXPECT_FALSE(mm->matchResultsAreIn());

    mm->setReceivedButtonPush();
    EXPECT_TRUE(mm->getHasPressedButton());
    EXPECT_FALSE(mm->matchResultsAreIn());

    mm->setReceivedDrawResult();
    EXPECT_TRUE(mm->getHasReceivedDrawResult());
    EXPECT_TRUE(mm->matchResultsAreIn());
}

// ==========================================================================
// Shootout draw slots: assigned per match by MAC ordering, with the standing role
// left alone, so the two disagree routinely.
// ==========================================================================

// The production sequence across a match boundary: the finished match's MatchState
// dismounts and clears, then the next match is announced. Both halves have to
// land — a slot without a match cannot record a draw time, and the device times
// out into a forfeit whose direction that same slot decides.
inline void eachMatchIsPrimedWithItsOwnDrawSlot(MatchManagerTestSuite* suite) {
    uint8_t opponent[6] = {0x05, 0, 0, 0, 0, 0};
    suite->matchManager->initializeShootoutMatch("SHT-00000000000000000000000000000000", opponent,
                                                 false);
    ASSERT_FALSE(suite->matchManager->isLocalHunter());

    suite->matchManager->clearCurrentMatch();
    uint8_t nextOpponent[6] = {0x09, 0, 0, 0, 0, 0};
    suite->matchManager->initializeShootoutMatch("SHT-00000000000000000000000000000001",
                                                 nextOpponent, true);

    EXPECT_TRUE(suite->matchManager->isLocalHunter())
    << "the new match's draw slot was dropped; the next match resolves on the old one";
    EXPECT_TRUE(suite->matchManager->getCurrentMatch().has_value())
    << "the next match was never primed, so a button press in it is discarded";
}

inline void matchManagerShootoutDrawSlotDecidesTheWinner(MatchManager* mm, Player* player) {
    player->setIsHunter(true);
    uint8_t opponentMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeShootoutMatch("SHT-00000000000000000000000000000", opponentMac,
                                /*localIsHunter=*/false);
    ASSERT_TRUE(mm->getCurrentMatch().has_value());
    ASSERT_FALSE(mm->isLocalHunter());

    mm->setBountyDrawTime(400);  // this device
    mm->setHunterDrawTime(100);  // the opponent
    mm->setReceivedButtonPush();
    mm->setReceivedDrawResult();

    EXPECT_FALSE(mm->didWin()) << "the standing role, not the match's draw slot, decided the match";
}

// ============================================
// Spoof rejection — packet-source authentication on match commands
// ============================================
//
// Commands that mutate an active match must only be accepted from the
// match's established opponent (right MAC + right matchId). A neighbor
// device forging results for someone else's match must be ignored.

inline void matchManagerRejectsNeverPressedFromStranger(MatchManager* mm, Player* player) {
    player->setIsHunter(true);
    uint8_t opponentMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeMatch(opponentMac);
    const char* realMatchId = mm->getCurrentMatch()->getMatchId();

    mm->setHunterDrawTime(300);
    mm->setReceivedButtonPush();

    uint8_t strangerMac[6] = {0xDE, 0xAD, 0xBE, 0xEF, 0xCA, 0xFE};
    MatchCommand forged(strangerMac, MatchCmd::NEVER_PRESSED, realMatchId, "xxxx", 0, false);
    mm->listenForMatchEvents(forged);

    EXPECT_FALSE(mm->didWin());
    EXPECT_FALSE(mm->matchResultsAreIn());
}

// Commands with the wrong matchId from the right MAC must also be rejected
// (prevents stale results from a prior match confusing the current one).
inline void matchManagerRejectsWrongMatchId(MatchManager* mm, Player* player) {
    player->setIsHunter(true);
    uint8_t opponentMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeMatch(opponentMac);

    MatchCommand stale(opponentMac, MatchCmd::DRAW_RESULT, "wrong-match-id-xxxxxxxxxxxxxxxxxxxx",
                       "opp_", 222, false);
    mm->listenForMatchEvents(stale);

    EXPECT_EQ(mm->getCurrentMatch()->getBountyDrawTime(), 0u);
    EXPECT_FALSE(mm->getHasReceivedDrawResult());
}

// SEND_MATCH_ID from a MAC other than the Connected PDN on the opponent jack must
// be rejected. The fixture stubs the INPUT_JACK peer as 0x01,0x02,...; this test
// sends from a different MAC.
inline void matchManagerSendMatchIdRejectsUnknownPeer(MatchManager* mm, Player* player) {
    player->setIsHunter(false);
    uint8_t strangerMac[6] = {0xDE, 0xAD, 0xBE, 0xEF, 0xCA, 0xFE};
    MatchCommand cmd(strangerMac, MatchCmd::SEND_MATCH_ID, "match-id-000000000000000000000000000",
                     "xxxx", 0, true);
    mm->listenForMatchEvents(cmd);

    EXPECT_FALSE(mm->getCurrentMatch().has_value());
}

TEST(MatchManagerAdmission, absentHandlerDoesNotAcknowledgeConnectedHunter) {
    MockDevice device;
    QuickdrawRadioTap radio;
    radio.attach(device.mockPeerComms);
    const uint8_t* peer = MatchManagerTestSuite::INPUT_MAC;
    device.fakeRemoteDeviceCoordinator.setConnectedPdn(SerialIdentifier::INPUT_JACK, peer);
    Player bounty;
    bounty.setIsHunter(false);
    MatchManager manager(device.wirelessManager);
    manager.initialize(&bounty, device.getStorage());
    manager.setRemoteDeviceCoordinator(&device.fakeRemoteDeviceCoordinator);

    manager.listenForMatchEvents(
    MatchCommand(peer, MatchCmd::SEND_MATCH_ID, "duel", "hunt", 0, true));

    EXPECT_FALSE(manager.getCurrentMatch().has_value());
    EXPECT_TRUE(radio.sentFrames.empty());
}

// Initiation needs the opponent jack to report Connected, not Connecting.
TEST_F(MatchManagerTestSuite, sendMatchIdIgnoredUntilOpponentJackConnected) {
    player->setIsHunter(false);
    fakeRdc.setJackStatus(SerialIdentifier::INPUT_JACK, JackStatus::CONNECTING);
    MatchCommand early(INPUT_MAC, MatchCmd::SEND_MATCH_ID, "match-id-early", "hunt", 0, true);
    matchManager->listenForMatchEvents(early);

    EXPECT_FALSE(matchManager->getCurrentMatch().has_value())
    << "the bounty primed a match over a Connecting jack";
    EXPECT_TRUE(radioTap.sentFrames.empty()) << "the bounty acked over a Connecting jack";

    fakeRdc.setJackStatus(SerialIdentifier::INPUT_JACK, JackStatus::CONNECTED);
    // A fresh initiation after the connection completes.
    MatchCommand retry(INPUT_MAC, MatchCmd::SEND_MATCH_ID, "match-id-retry", "hunt", 0, true);
    matchManager->listenForMatchEvents(retry);

    ASSERT_TRUE(matchManager->getCurrentMatch().has_value());
    EXPECT_STREQ(matchManager->getCurrentMatch()->getMatchId(), "match-id-retry");
    ASSERT_EQ(radioTap.sentFrames.size(), 1u);
    EXPECT_EQ(radioTap.sentFrames[0].command, MatchCmd::MATCH_ID_ACK);
}

TEST_F(MatchManagerTestSuite, sameRoleOnLoneInputGetsMismatchInsteadOfSilence) {
    player->setIsHunter(true);
    matchManager->listenForMatchEvents(
    MatchCommand(INPUT_MAC, MatchCmd::SEND_MATCH_ID, "wrong-role", "hunt", 0, true));
    EXPECT_FALSE(matchManager->getCurrentMatch());
    ASSERT_EQ(radioTap.sentFrames.size(), 1u);
    EXPECT_EQ(radioTap.lastFrame()->command, MatchCmd::MATCH_ROLE_MISMATCH);
}

TEST_F(MatchManagerTestSuite, invitationCannotFollowPeerAcrossCableSwap) {
    player->setIsHunter(false);
    const MatchCommand forward(INPUT_MAC, MatchCmd::SEND_MATCH_ID, "normal", "hunt", 0, true);
    const MatchCommand reversed(INPUT_MAC, MatchCmd::SEND_SOLO_MATCH_ID, "solo", "hunt", 0, true);
    matchManager->listenForMatchEvents(reversed);
    EXPECT_FALSE(matchManager->getCurrentMatch());
    fakeRdc.setJackStatus(SerialIdentifier::INPUT_JACK, JackStatus::DISCONNECTED);
    fakeRdc.setPeerMac(SerialIdentifier::INPUT_JACK, nullptr);
    fakeRdc.setConnectedPdn(SerialIdentifier::OUTPUT_JACK, INPUT_MAC);
    matchManager->listenForMatchEvents(forward);
    EXPECT_FALSE(matchManager->getCurrentMatch());
    EXPECT_TRUE(radioTap.sentFrames.empty());
    matchManager->listenForMatchEvents(reversed);
    ASSERT_TRUE(matchManager->getCurrentMatch());
    EXPECT_STREQ(matchManager->getCurrentMatch()->getMatchId(), "solo");
    ASSERT_EQ(radioTap.sentFrames.size(), 1u);
    EXPECT_EQ(radioTap.lastFrame()->command, MatchCmd::MATCH_ID_ACK);
}

TEST_F(MatchManagerTestSuite, soloInvitationCannotBeReclassifiedByMatchId) {
    player->setIsHunter(false);
    fakeRdc.setJackStatus(SerialIdentifier::INPUT_JACK, JackStatus::DISCONNECTED);
    fakeRdc.setPeerMac(SerialIdentifier::INPUT_JACK, nullptr);
    fakeRdc.setConnectedPdn(SerialIdentifier::OUTPUT_JACK, INPUT_MAC);
    const char* matchId = "SHT-00000000000000000000000000000001";
    matchManager->listenForMatchEvents(
    MatchCommand(INPUT_MAC, MatchCmd::SEND_SOLO_MATCH_ID, matchId, "hunt", 0, true));
    ASSERT_TRUE(matchManager->getCurrentMatch());
    matchManager->clearShootoutMatch();
    ASSERT_TRUE(matchManager->getCurrentMatch());
    MatchCommand result(INPUT_MAC, MatchCmd::DRAW_RESULT, matchId, "hunt", 200, true);
    result.boostMs = 60;
    matchManager->listenForMatchEvents(result);
    ASSERT_TRUE(matchManager->finalizeMatch());
    EXPECT_EQ(matchManager->getLastMatchDisplay().opponentTimeMs, 200);
}

// With both jacks occupied, only the standing opponent jack can start a Duel.
TEST_F(MatchManagerTestSuite, sendMatchIdIgnoredFromOtherJack) {
    static const uint8_t SENDER_MAC[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    fakeRdc.setConnectedPdn(SerialIdentifier::OUTPUT_JACK, SENDER_MAC);
    player->setIsHunter(false);
    MatchCommand toBounty(SENDER_MAC, MatchCmd::SEND_MATCH_ID, "match-id-bounty", "hunt", 0, true);
    matchManager->listenForMatchEvents(toBounty);

    EXPECT_FALSE(matchManager->getCurrentMatch().has_value());
    EXPECT_TRUE(radioTap.sentFrames.empty()) << "a bounty answered its output jack";

    player->setIsHunter(true);
    MatchCommand toHunter(INPUT_MAC, MatchCmd::SEND_MATCH_ID, "match-id-hunter", "hunt", 0, true);
    matchManager->listenForMatchEvents(toHunter);

    EXPECT_TRUE(radioTap.sentFrames.empty()) << "a hunter answered its input jack";
}

// Only a PDN initiates a match; another device kind on the opponent jack is ignored.
TEST_F(MatchManagerTestSuite, sendMatchIdIgnoredFromNonPdnPeer) {
    player->setIsHunter(false);
    fakeRdc.setPeerDeviceType(SerialIdentifier::INPUT_JACK, DeviceType::FDN);
    MatchCommand cmd(INPUT_MAC, MatchCmd::SEND_MATCH_ID, "match-id-fdn", "hunt", 0, true);
    matchManager->listenForMatchEvents(cmd);

    EXPECT_FALSE(matchManager->getCurrentMatch().has_value());
    EXPECT_TRUE(radioTap.sentFrames.empty());
}

// Legitimate path: command with correct MAC + matchId is accepted.
inline void matchManagerAcceptsResultFromOpponent(MatchManager* mm, Player* player) {
    player->setIsHunter(true);
    uint8_t opponentMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeMatch(opponentMac);
    const char* realMatchId = mm->getCurrentMatch()->getMatchId();

    MatchCommand legit(opponentMac, MatchCmd::DRAW_RESULT, realMatchId, "opp_", 150, false);
    mm->listenForMatchEvents(legit);

    EXPECT_EQ(mm->getCurrentMatch()->getBountyDrawTime(), 150u);
    EXPECT_TRUE(mm->getHasReceivedDrawResult());
}

inline void matchManagerGracePeriodPath(MatchManager* mm, Player* player) {
    player->setIsHunter(true);
    uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeMatch(dummyMac);

    mm->setReceivedButtonPush();
    mm->setOpponentNeverPressed();

    EXPECT_TRUE(mm->matchResultsAreIn());
}

TEST_F(MatchManagerTestSuite, confirmedTimeoutIsNotAMissingOrZeroTime) {
    setupMatchAsBounty();
    matchManager->setReceivedButtonPush();
    matchManager->setBountyDrawTime(120);
    EXPECT_EQ(matchManager->shootoutTimes()[1], INT32_MIN);
    EXPECT_FALSE(matchManager->didWin());

    const MatchCommand timeout(INPUT_MAC, MatchCmd::NEVER_PRESSED, "test-match-id", "hunt", 900,
                               true);
    matchManager->listenForMatchEvents(timeout);
    EXPECT_EQ(matchManager->shootoutTimes()[1], INT32_MAX);
    EXPECT_TRUE(matchManager->didWin());

    const MatchCommand lateDraw(INPUT_MAC, MatchCmd::DRAW_RESULT, "test-match-id", "hunt", 0, true);
    matchManager->listenForMatchEvents(lateDraw);
    EXPECT_EQ(matchManager->shootoutTimes()[1], INT32_MAX);
    EXPECT_TRUE(matchManager->didWin());
}

inline void matchManagerGraceExpiredAloneFinalizes(MatchManager* mm, Player* player) {
    player->setIsHunter(true);
    uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeMatch(dummyMac);

    mm->setNeverPressed();
    EXPECT_TRUE(mm->matchResultsAreIn());
}

inline void matchManagerClearMatchResetsState(MatchManager* mm, Player* player) {
    player->setIsHunter(true);
    uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeMatch(dummyMac);
    mm->setReceivedButtonPush();
    mm->setReceivedDrawResult();
    mm->setMatchLocalStartTime(1000);

    mm->clearCurrentMatch();

    EXPECT_FALSE(mm->getCurrentMatch().has_value());
    EXPECT_FALSE(mm->getHasReceivedDrawResult());
    EXPECT_FALSE(mm->getHasPressedButton());
}

// ============================================
// Draw Time Setting Tests
// ============================================

inline void matchManagerSetDrawTimesRequiresActiveMatch(MatchManager* mm, Player* player) {
    EXPECT_FALSE(mm->setHunterDrawTime(100));
    EXPECT_FALSE(mm->setBountyDrawTime(200));

    player->setIsHunter(true);
    uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeMatch(dummyMac);
    EXPECT_TRUE(mm->setHunterDrawTime(100));
    EXPECT_TRUE(mm->setBountyDrawTime(200));

    EXPECT_EQ(mm->getCurrentMatch()->getHunterDrawTime(), 100);
    EXPECT_EQ(mm->getCurrentMatch()->getBountyDrawTime(), 200);
}

inline void matchManagerMatchStartTimeTracking(MatchManager* mm, Player* player) {
    player->setIsHunter(true);
    uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeMatch(dummyMac);

    EXPECT_EQ(mm->getMatchLocalStartTime(), 0);
    mm->setMatchLocalStartTime(5000);
    EXPECT_EQ(mm->getMatchLocalStartTime(), 5000);
}

// ============================================
// Button Masher Count Reset Test
// ============================================

inline void matchManagerClearCurrentMatchResetsMasherCount(MatchManager* mm, Player* player) {
    player->setIsHunter(true);
    uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeMatch(dummyMac);

    auto masherCallback = mm->getButtonMasher();
    masherCallback(mm);
    masherCallback(mm);
    masherCallback(mm);

    mm->clearButtonMasherCount();
    masherCallback(mm);

    mm->setMatchLocalStartTime(1000);
    mm->getMatchButtonPush()(mm);
    ASSERT_TRUE(mm->getCurrentMatch().has_value());
    EXPECT_EQ(mm->getCurrentMatch()->getHunterDrawTime(), 75u);

    masherCallback(mm);
    masherCallback(mm);
    mm->clearCurrentMatch();
    EXPECT_FALSE(mm->getCurrentMatch().has_value());

    mm->initializeMatch(dummyMac);
    ASSERT_TRUE(mm->getCurrentMatch().has_value());
    mm->setMatchLocalStartTime(1000);
    mm->getMatchButtonPush()(mm);
    EXPECT_EQ(mm->getCurrentMatch()->getHunterDrawTime(), 0u);
}

// ============================================
// matchIsReady / Handshake Flag Tests
// ============================================

// Hunter's matchIsReady is false immediately after initializeMatch — ACK not yet received.
inline void matchManagerMatchIsReadyFalseBeforeHandshake(MatchManager* mm, Player* player) {
    player->setIsHunter(true);
    uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeMatch(dummyMac);

    ASSERT_TRUE(mm->getCurrentMatch().has_value());
    EXPECT_FALSE(mm->isMatchReady());
}

// Hunter's matchIsReady becomes true once MATCH_ID_ACK arrives with the correct match ID.
inline void matchManagerHunterMatchIsReadyAfterAck(MatchManager* mm, Player* player) {
    player->setIsHunter(true);
    uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeMatch(dummyMac);

    const char* matchId = mm->getCurrentMatch()->getMatchId();
    MatchCommand ack(dummyMac, MatchCmd::MATCH_ID_ACK, matchId, "boun", 0, false);
    mm->listenForMatchEvents(ack);

    EXPECT_TRUE(mm->isMatchReady());
}

inline void matchManagerBountyReadiesWhenItsAckIsDelivered(MatchManagerTestSuite* suite) {
    suite->player->setIsHunter(false);
    static const uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    MatchCommand cmd(dummyMac, MatchCmd::SEND_MATCH_ID, "match-id-abc", "hunt", 0, true);
    suite->matchManager->listenForMatchEvents(cmd);
    EXPECT_FALSE(suite->matchManager->isMatchReady())
    << "the bounty started its countdown before the hunter could have heard the ack";

    suite->radioTap.confirmLastSend();
    EXPECT_TRUE(suite->matchManager->isMatchReady());
}

// Every match frame to this peer shares the channel, and a late report for an earlier one
// still fires the delivery callback; only the ack's own report may ready the bounty.
inline void matchManagerBountyIgnoresDeliveryOfAnotherFrame(MatchManagerTestSuite* suite) {
    static const uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    suite->player->setIsHunter(true);
    suite->fakeRdc.setConnectedPdn(SerialIdentifier::OUTPUT_JACK, dummyMac);
    MatchCommand sameRole(dummyMac, MatchCmd::SEND_MATCH_ID, "match-id-aaa", "hunt", 0, true);
    suite->matchManager->listenForMatchEvents(sameRole);
    suite->player->setIsHunter(false);
    MatchCommand cmd(dummyMac, MatchCmd::SEND_MATCH_ID, "match-id-abc", "hunt", 0, true);
    suite->matchManager->listenForMatchEvents(cmd);
    ASSERT_EQ(suite->radioTap.sentFrames.size(), 2u);
    ASSERT_EQ(suite->radioTap.sentFrames[0].command, MatchCmd::MATCH_ROLE_MISMATCH);

    suite->radioTap.confirmSend(suite->radioTap.sentFrames[0]);
    EXPECT_FALSE(suite->matchManager->isMatchReady())
    << "the role-mismatch reply's delivery was taken for the ack's";

    suite->radioTap.confirmSend(suite->radioTap.sentFrames[1]);
    EXPECT_TRUE(suite->matchManager->isMatchReady());
}

// No delivery report ever came, so the hunter may never have heard the ack.
inline void matchManagerBountyDropsTheMatchWhenItsAckIsAbandoned(MatchManagerTestSuite* suite) {
    suite->player->setIsHunter(false);
    static const uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    MatchCommand cmd(dummyMac, MatchCmd::SEND_MATCH_ID, "match-id-abc", "hunt", 0, true);
    suite->matchManager->listenForMatchEvents(cmd);
    ASSERT_TRUE(suite->matchManager->getCurrentMatch().has_value());

    suite->fakeClock->advance(Resender::RETRANSMIT_SPAN_MS + 1);
    suite->matchManager->sync();

    EXPECT_FALSE(suite->matchManager->getCurrentMatch().has_value());
    EXPECT_FALSE(suite->matchManager->isMatchReady());
}

// clearCurrentMatch resets the matchIsReady flag along with all other match state.
inline void matchManagerClearMatchResetsMatchIsReadyFlag(MatchManagerTestSuite* suite) {
    suite->setupMatchAsBounty("match-id-abc", "hunt");
    ASSERT_TRUE(suite->matchManager->isMatchReady());

    suite->matchManager->clearCurrentMatch();

    EXPECT_FALSE(suite->matchManager->isMatchReady());
    EXPECT_FALSE(suite->matchManager->getCurrentMatch().has_value());
}

// Receiving MATCH_ROLE_MISMATCH clears the initiator's active match and leaves matchIsReady false.
inline void matchManagerRoleMismatchClearsInitiatorMatch(MatchManager* mm, Player* player) {
    player->setIsHunter(true);
    uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeMatch(dummyMac);
    ASSERT_TRUE(mm->getCurrentMatch().has_value());
    ASSERT_FALSE(mm->isMatchReady());

    const char* matchId = mm->getCurrentMatch()->getMatchId();
    MatchCommand mismatch(dummyMac, MatchCmd::MATCH_ROLE_MISMATCH, matchId, "hunt2", 0, true);
    mm->listenForMatchEvents(mismatch);

    EXPECT_FALSE(mm->getCurrentMatch().has_value());
    EXPECT_FALSE(mm->isMatchReady());
}

TEST_F(MatchManagerTestSuite, bountyWaitingOnItsAckIgnoresAMatchIdAck) {
    player->setIsHunter(false);
    MatchCommand initiation(INPUT_MAC, MatchCmd::SEND_MATCH_ID, "match-id-abc", "hunt", 0, true);
    matchManager->listenForMatchEvents(initiation);
    ASSERT_EQ(radioTap.sentFrames.size(), 1u);
    ASSERT_EQ(radioTap.sentFrames[0].command, MatchCmd::MATCH_ID_ACK);
    ASSERT_FALSE(matchManager->isMatchReady());
    ASSERT_TRUE(matchManager->getCurrentMatch().has_value());
    ASSERT_STREQ(matchManager->getCurrentMatch()->getMatchId(), "match-id-abc");

    MatchCommand strayAck(INPUT_MAC, MatchCmd::MATCH_ID_ACK, "match-id-abc", "hunt", 0, true);
    matchManager->listenForMatchEvents(strayAck);
    EXPECT_FALSE(matchManager->isMatchReady()) << "the bounty counted down on a stray ack";

    fakeClock->advance(Resender::INITIAL_TIMEOUT_MS + 1);
    matchManager->sync();
    ASSERT_EQ(radioTap.sentFrames.size(), 2u) << "the stray ack stopped the bounty's ack retrying";
    EXPECT_EQ(radioTap.sentFrames[1].command, MatchCmd::MATCH_ID_ACK);
    radioTap.confirmLastSend();
    EXPECT_TRUE(matchManager->isMatchReady());
}

TEST_F(MatchManagerTestSuite, lateRoleMismatchLeavesAReadyMatchHeld) {
    setupMatchAsBounty("test-match-id");
    ASSERT_TRUE(matchManager->isMatchReady());
    ASSERT_TRUE(matchManager->getCurrentMatch().has_value());
    ASSERT_STREQ(matchManager->getCurrentMatch()->getMatchId(), "test-match-id");

    MatchCommand mismatch(INPUT_MAC, MatchCmd::MATCH_ROLE_MISMATCH, "test-match-id", "hunt", 0,
                          true);
    matchManager->listenForMatchEvents(mismatch);

    EXPECT_TRUE(matchManager->getCurrentMatch().has_value()) << "a late mismatch cleared the match";
    EXPECT_TRUE(matchManager->isMatchReady());
}

TEST_F(MatchManagerTestSuite, abandoningAHandshakeCancelsItsPendingRetries) {
    using ::testing::_;
    std::vector<int> sentCommands;
    ON_CALL(*device.mockPeerComms, sendData(_, PktType::kMatchCommand, _, _))
    .WillByDefault(::testing::Invoke(
    [&sentCommands](const uint8_t*, PktType, const uint8_t* data, const size_t len) {
        if (len == sizeof(MatchPacket)) {
            MatchPacket packet{};
            memcpy(&packet, data, sizeof(packet));
            sentCommands.push_back(packet.command);
        }
        return 1;
    }));

    uint8_t opponent[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    matchManager->initializeMatch(opponent);
    ASSERT_FALSE(sentCommands.empty()) << "initializeMatch sent no SEND_MATCH_ID";

    fakeClock->advance(Resender::INITIAL_TIMEOUT_MS + 1);
    matchManager->sync();
    const size_t beforeClear = sentCommands.size();
    ASSERT_GT(beforeClear, 1u) << "the handshake never retransmitted";

    matchManager->clearCurrentMatch();
    fakeClock->advance(Resender::INITIAL_TIMEOUT_MS * 2 + 1);
    matchManager->sync();

    EXPECT_EQ(sentCommands.size(), beforeClear)
    << "an abandoned handshake kept retransmitting its SEND_MATCH_ID";
}

TEST_F(MatchManagerTestSuite, clearingAFinishedMatchKeepsItsResultRetrying) {
    using ::testing::_;
    std::vector<int> sentCommands;
    ON_CALL(*device.mockPeerComms, sendData(_, PktType::kMatchCommand, _, _))
    .WillByDefault(::testing::Invoke(
    [&sentCommands](const uint8_t*, PktType, const uint8_t* data, const size_t len) {
        if (len == sizeof(MatchPacket)) {
            MatchPacket packet{};
            memcpy(&packet, data, sizeof(packet));
            sentCommands.push_back(packet.command);
        }
        return 1;
    }));

    uint8_t opponent[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    matchManager->initializeMatch(opponent);
    ASSERT_FALSE(sentCommands.empty());

    matchManager->setMatchLocalStartTime(fakeClock->milliseconds());
    fakeClock->advance(150);
    matchManager->getMatchButtonPush()(matchManager);
    const size_t afterResult = sentCommands.size();
    ASSERT_GT(afterResult, 0u) << "the button push sent nothing";

    matchManager->clearCurrentMatch();
    fakeClock->advance(Resender::INITIAL_TIMEOUT_MS + 1);
    matchManager->sync();

    bool resultRetried = false;
    for (size_t i = afterResult; i < sentCommands.size(); ++i) {
        if (sentCommands[i] == MatchCmd::DRAW_RESULT) resultRetried = true;
    }
    EXPECT_TRUE(resultRetried)
    << "clearing a finished match stripped the retransmits of its DRAW_RESULT";
}

// A fast draw behind a big posse goes below zero. The frame carries the raw
// time and the boost, the record the raw time, the result screen the difference.
TEST_F(MatchManagerTestSuite, boostPastTheRawTimeGoesNegativeAndStillWins) {
    static const uint8_t opponentMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    setupMatchAsHunter();
    const std::string matchId = matchManager->getCurrentMatch()->getMatchId();
    matchManager->setBoostProvider([]() -> unsigned long { return 60; });
    matchManager->setMatchLocalStartTime(fakeClock->milliseconds());
    fakeClock->advance(45);
    matchManager->getMatchButtonPush()(matchManager);

    ASSERT_NE(radioTap.lastFrame(), nullptr);
    EXPECT_EQ(radioTap.lastFrame()->command, MatchCmd::DRAW_RESULT);
    EXPECT_EQ(radioTap.lastFrame()->playerDrawTime, 45);
    EXPECT_EQ(radioTap.lastFrame()->boostMs, 60u);
    EXPECT_EQ(matchManager->getCurrentMatch()->getHunterDrawTime(), 45u);

    // The bounty drew in 10 ms with nobody behind it: faster raw, slower effective.
    MatchCommand result(opponentMac, MatchCmd::DRAW_RESULT, matchId.c_str(), "bnty", 10, false);
    matchManager->listenForMatchEvents(result);
    EXPECT_TRUE(matchManager->didWin());

    ASSERT_TRUE(matchManager->finalizeMatch());
    EXPECT_EQ(matchManager->getLastMatchDisplay().myTimeMs, -15);
    EXPECT_EQ(matchManager->getLastMatchDisplay().opponentTimeMs, 10);
}

// An opponent's boost reaches this device only in its frame, so the frame's
// boost has to decide the winner here too, and the record's.
TEST_F(MatchManagerTestSuite, opponentsBoostBeatsAFasterRawDraw) {
    std::string storedJson;
    ON_CALL(mockStorage, write(::testing::_, ::testing::_, ::testing::_))
    .WillByDefault([&storedJson](const std::string&, const std::string&, const std::string& value) {
        storedJson = value;
        return value.size();
    });
    static const uint8_t hunterMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    const char* matchId = "71111111-2222-4000-8000-333333333333";
    setupMatchAsBounty(matchId);

    MatchPacket frame{};
    frame.command = MatchCmd::DRAW_RESULT;
    IdGenerator::copyId(frame.matchId, matchId);
    IdGenerator::copyId(frame.playerId, "hunt");
    frame.isHunter = 1;
    frame.playerDrawTime = 45;
    frame.boostMs = 60;
    frame.seqId = 9;
    radioTap.deliverFrameFrom(hunterMac, &frame);

    matchManager->setMatchLocalStartTime(fakeClock->milliseconds());
    fakeClock->advance(5);
    matchManager->getMatchButtonPush()(matchManager);
    EXPECT_FALSE(matchManager->didWin()) << "5 ms beat 45 ms less a 60 ms boost";

    ASSERT_TRUE(matchManager->finalizeMatch());
    EXPECT_EQ(matchManager->getLastMatchDisplay().myTimeMs, 5);
    EXPECT_EQ(matchManager->getLastMatchDisplay().opponentTimeMs, -15);
    Match stored;
    stored.fromJson(storedJson);
    EXPECT_TRUE(stored.isWinnerHunter());
    EXPECT_EQ(stored.getHunterDrawTime(), 45u);
    EXPECT_EQ(stored.getBountyDrawTime(), 5u);
}

// With no opponent time there is nothing to be faster than, however far below
// zero the local time went.
TEST_F(MatchManagerTestSuite, negativeTimeDoesNotWinAgainstAResultThatNeverArrived) {
    std::string storedJson;
    ON_CALL(mockStorage, write(::testing::_, ::testing::_, ::testing::_))
    .WillByDefault([&storedJson](const std::string&, const std::string&, const std::string& value) {
        storedJson = value;
        return value.size();
    });
    setupMatchAsHunter();
    matchManager->setBoostProvider([]() -> unsigned long { return 60; });
    matchManager->setMatchLocalStartTime(fakeClock->milliseconds());
    fakeClock->advance(45);
    matchManager->getMatchButtonPush()(matchManager);

    EXPECT_FALSE(matchManager->didWin());
    // The record is told the same winner the device shows.
    ASSERT_TRUE(matchManager->finalizeMatch());
    Match stored;
    stored.fromJson(storedJson);
    EXPECT_FALSE(stored.isWinnerHunter());
}

// A tie is a loss on both screens, and the record names the Bounty.
TEST_F(MatchManagerTestSuite, tiedEffectiveTimesLoseOnScreenAndRecordTheBounty) {
    std::string storedJson;
    ON_CALL(mockStorage, write(::testing::_, ::testing::_, ::testing::_))
    .WillByDefault([&storedJson](const std::string&, const std::string&, const std::string& value) {
        storedJson = value;
        return value.size();
    });
    static const uint8_t hunterMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    const char* matchId = "a2222222-2222-4000-8000-333333333333";
    setupMatchAsBounty(matchId);
    MatchCommand result(hunterMac, MatchCmd::DRAW_RESULT, matchId, "hunt", 230, true);
    result.boostMs = 30;
    matchManager->listenForMatchEvents(result);
    matchManager->setBoostProvider([]() -> unsigned long { return 10; });
    matchManager->setMatchLocalStartTime(fakeClock->milliseconds());
    fakeClock->advance(210);
    matchManager->getMatchButtonPush()(matchManager);

    EXPECT_FALSE(matchManager->didWin());
    ASSERT_TRUE(matchManager->finalizeMatch());
    Match stored;
    stored.fromJson(storedJson);
    EXPECT_FALSE(stored.isWinnerHunter());
    EXPECT_EQ(stored.getBountyDrawTime(), 210u);
}

// No frame earns more than a full posse can give.
TEST_F(MatchManagerTestSuite, opponentsBoostIsHeldToAFullPosse) {
    static const uint8_t hunterMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    const char* matchId = "81111111-2222-4000-8000-333333333333";
    setupMatchAsBounty(matchId);

    MatchCommand tooFast(hunterMac, MatchCmd::DRAW_RESULT, matchId, "hunt", 300, true);
    tooFast.boostMs = 100000;
    matchManager->listenForMatchEvents(tooFast);
    ASSERT_TRUE(matchManager->finalizeMatch());
    EXPECT_EQ(PosseManager::getMaxBoostMs(), 270u);
    EXPECT_EQ(matchManager->getLastMatchDisplay().opponentTimeMs, 300 - 270);
}

// The sender holds its own boost to the same bound, or the two devices would
// compare different numbers.
TEST_F(MatchManagerTestSuite, localBoostIsHeldToAFullPosse) {
    setupMatchAsHunter();
    matchManager->setBoostProvider([]() -> unsigned long { return 100000; });
    matchManager->setMatchLocalStartTime(fakeClock->milliseconds());
    fakeClock->advance(300);
    matchManager->getMatchButtonPush()(matchManager);

    ASSERT_NE(radioTap.lastFrame(), nullptr);
    EXPECT_EQ(radioTap.lastFrame()->boostMs, 270u);
    ASSERT_TRUE(matchManager->finalizeMatch());
    EXPECT_EQ(matchManager->getLastMatchDisplay().myTimeMs, 300 - 270);
}

// A time below zero is not a reaction time; as an effective time it would
// beat every honest draw.
TEST_F(MatchManagerTestSuite, drawResultWithANegativeTimeIsIgnored) {
    static const uint8_t hunterMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    const char* matchId = "83333333-2222-4000-8000-333333333333";
    setupMatchAsBounty(matchId);

    MatchCommand negative(hunterMac, MatchCmd::DRAW_RESULT, matchId, "hunt", -5000, true);
    matchManager->listenForMatchEvents(negative);

    EXPECT_FALSE(matchManager->getHasReceivedDrawResult());
    EXPECT_EQ(matchManager->getCurrentMatch()->getHunterDrawTime(), 0u);
}

// The opponent reports its own slot; a frame naming this device's slot,
// result or never-pressed, changes nothing.
TEST_F(MatchManagerTestSuite, drawResultNamingTheLocalSlotIsIgnored) {
    static const uint8_t hunterMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    const char* matchId = "91111111-2222-4000-8000-333333333333";
    setupMatchAsBounty(matchId);
    matchManager->setMatchLocalStartTime(fakeClock->milliseconds());
    fakeClock->advance(200);
    matchManager->getMatchButtonPush()(matchManager);

    MatchCommand asBounty(hunterMac, MatchCmd::DRAW_RESULT, matchId, "hunt", 9000, false);
    matchManager->listenForMatchEvents(asBounty);
    MatchCommand neverAsBounty(hunterMac, MatchCmd::NEVER_PRESSED, matchId, "hunt", 9000, false);
    matchManager->listenForMatchEvents(neverAsBounty);

    EXPECT_FALSE(matchManager->getHasReceivedDrawResult());
    EXPECT_EQ(matchManager->getCurrentMatch()->getBountyDrawTime(), 200u);
    EXPECT_FALSE(matchManager->matchResultsAreIn());
}

// In a shootout the draw slot comes from MAC order, not the standing role: a
// standing Hunter in the Bounty slot takes the Hunter-slot result.
TEST_F(MatchManagerTestSuite, shootoutSlotNotStandingRoleDecidesTheLocalSlot) {
    static const uint8_t opponentMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    uint8_t mac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    const char* matchId = "SHT-00000000000000000000000000478";
    player->setIsHunter(true);
    matchManager->initializeShootoutMatch(matchId, mac, false);

    MatchCommand asBounty(opponentMac, MatchCmd::DRAW_RESULT, matchId, "hunt", 300, false);
    matchManager->listenForMatchEvents(asBounty);
    EXPECT_FALSE(matchManager->getHasReceivedDrawResult());

    MatchCommand asHunter(opponentMac, MatchCmd::DRAW_RESULT, matchId, "hunt", 250, true);
    matchManager->listenForMatchEvents(asHunter);
    EXPECT_TRUE(matchManager->getHasReceivedDrawResult());
    EXPECT_EQ(matchManager->getCurrentMatch()->getHunterDrawTime(), 250u);
}

TEST_F(MatchManagerTestSuite, missingSenderCannotStartMatch) {
    player->setIsHunter(false);
    MatchCommand cmd(nullptr, MatchCmd::SEND_MATCH_ID, "missing-sender", "hunt", 0, true);
    matchManager->listenForMatchEvents(cmd);
    EXPECT_FALSE(matchManager->getCurrentMatch().has_value());
    EXPECT_TRUE(radioTap.sentFrames.empty());
}
