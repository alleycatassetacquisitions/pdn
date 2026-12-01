#pragma once

#include <gtest/gtest.h>
#include <gmock/gmock.h>
#include "game/match-manager.hpp"
#include "game/player.hpp"
#include "device-mock.hpp"
#include "device/drivers/native/native-prefs-driver.hpp"
#include "device/drivers/peer-send-queue.hpp"
#include "game/ndn-match-store.hpp"
#include "utility-tests.hpp"

// ============================================
// MatchManager Test Fixture
// ============================================

class MatchManagerTestSuite : public testing::Test {
public:
    void SetUp() override {
        fakeClock = new FakePlatformClock();
        SimpleTimer::setPlatformClock(fakeClock);
        fakeClock->setTime(1000);

        using ::testing::_;
        radioTap.attach(device.mockPeerComms);

        matchManager = new MatchManager(device.wirelessManager);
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
        // Bounty-side tests that feed SEND_MATCH_ID via setupMatchAsBounty use
        // this dummyMac as the fake hunter. Stub the RDC to accept it as a
        // direct peer so the MAC-peering gate passes.
        uint8_t defaultHunterMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
        fakeRdc.setPeerMac(SerialIdentifier::INPUT_JACK, defaultHunterMac);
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

class OfflineMatchQueueTests : public MatchManagerTestSuite {
public:
    NativePrefsDriver storage{"local-matches", {MATCHES_PREFS_NAMESPACE}};
};

TEST_F(OfflineMatchQueueTests, keepsUnindexedLegacyPayloadAndRefusesWhenFull) {
    matchManager->initialize(player, &storage);
    const std::string older = Match("f2818c84-dd16-4a12-a021-6e5c06c17bc6", "old1", true).toJson();
    ASSERT_EQ(storage.write(MATCHES_PREFS_NAMESPACE, "match_0", older), older.size());
    // A legacy boot wrote its payload but reset before committing count.
    setupMatchAsHunter();
    ASSERT_TRUE(matchManager->finalizeMatch());
    EXPECT_EQ(matchManager->getStoredMatchCount(), 2u);
    EXPECT_EQ(storage.read(MATCHES_PREFS_NAMESPACE, "match_0", ""), older);
    EXPECT_FALSE(storage.read(MATCHES_PREFS_NAMESPACE, "match_1", "").empty());
    EXPECT_NE(matchManager->toJson().find("f2818c84-dd16-4a12-a021-6e5c06c17bc6"),
              std::string::npos);

    ASSERT_EQ(storage.writeUChar(MATCHES_PREFS_NAMESPACE, "count", 254), 1u);
    ASSERT_EQ(storage.write(MATCHES_PREFS_NAMESPACE, "match_254", older), older.size());
    setupMatchAsHunter();
    EXPECT_FALSE(matchManager->finalizeMatch());
    EXPECT_EQ(matchManager->getStoredMatchCount(), 255u);
    EXPECT_EQ(storage.read(MATCHES_PREFS_NAMESPACE, "match_254", ""), older);
}

TEST_F(OfflineMatchQueueTests, demoUsesOnlyLegacyStore) {
    NativePrefsDriver pendingStorage("receipt-matches", {NDN_MATCH_NAMESPACE});
    NdnMatchStore pending(pendingStorage);
    matchManager->initialize(player, &storage);
    matchManager->setNdnMatchStore(&pending, []() { return true; });
    setupMatchAsHunter();
    ASSERT_TRUE(matchManager->finalizeMatch());
    uint32_t number = 0;
    NdnMatchRecord record{};
    EXPECT_FALSE(pending.readPending(number, record));
    EXPECT_FALSE(storage.read(MATCHES_PREFS_NAMESPACE, "match_0", "").empty());
}

TEST_F(OfflineMatchQueueTests, legacyGameplayStillCompletesWithARegisteredSuccessor) {
    NativePrefsDriver pendingStorage("receipt-matches", {NDN_MATCH_NAMESPACE});
    NdnMatchStore pending(pendingStorage);
    matchManager->initialize(player, &storage);
    matchManager->setNdnMatchStore(&pending, []() { return true; });
    UUIDBytes hunter;
    ASSERT_TRUE(UUIDBytes::parse("8f2818c8-dd16-4a12-a021-6e5c06c17bc6", hunter));
    player->applyRegistrationProfile(hunter, "Hunter", Team{}, {});
    EXPECT_CALL(*device.mockPeerComms,
                sendData(::testing::_, PktType::kMatchCommand, ::testing::_, sizeof(MatchPacket)))
    .Times(1);
    setupMatchAsHunter();
    ASSERT_NE(radioTap.lastFrame(), nullptr);

    // The original receiver only accepts sizeof(MatchPacket), no registration metadata.
    Resender legacyResender(nullptr);
    ReliableChannel<MatchPacket> legacy(nullptr, &legacyResender, PktType::kMatchCommand, nullptr);
    MatchPacket received{};
    legacy.onReceive([&received](const uint8_t*, const MatchPacket& packet) { received = packet; });
    const uint8_t peer[6] = {1, 2, 3, 4, 5, 6};
    ASSERT_TRUE(legacy.deliverBytes(peer, reinterpret_cast<const uint8_t*>(radioTap.lastFrame()),
                                    sizeof(MatchPacket)));
    ASSERT_EQ(received.command, MatchCmd::SEND_MATCH_ID);
    EXPECT_EQ(received.boostMs, MatchCmd::REGISTRATION_OFFER);
    // The old SEND_MATCH_ID handler never interprets boostMs and generates an ordinary ACK.
    received.seqId = 0;
    received.command = MatchCmd::MATCH_ID_ACK;
    received.isHunter = false;
    received.boostMs = 0;
    IdGenerator::copyId(received.playerId, "bnty");
    radioTap.deliverFrameFrom(peer, &received);
    ASSERT_TRUE(matchManager->isMatchReady());
    received.command = MatchCmd::DRAW_RESULT;
    received.playerDrawTime = 340;
    radioTap.deliverFrameFrom(peer, &received);
    matchManager->setHunterDrawTime(220);
    ASSERT_TRUE(matchManager->finalizeMatch());
    EXPECT_EQ(matchManager->getStoredMatchCount(), 1u);
    uint32_t number = 0;
    NdnMatchRecord record{};
    EXPECT_FALSE(pending.readPending(number, record));
}

struct CapturedMatchFrame {
    std::array<uint8_t, sizeof(RegisteredMatchPacket)> bytes{};
    size_t length = 0;

    /** Returns the prefix shared by both wire lengths. */
    MatchPacket getGameplay() const {
        MatchPacket gameplay;
        std::memcpy(&gameplay, bytes.data(), sizeof(gameplay));
        return gameplay;
    }

    /** Delivers these bytes to the addressed peer's receive handler. */
    void deliver(QuickdrawRadioTap& destination, const uint8_t* source) const {
        destination.deliverBytesTo(source, bytes.data(), length);
    }

    /** Reports this attempt on the sending peer's own radio. */
    void confirm(QuickdrawRadioTap& sender, const uint8_t* destination, bool success = true) const {
        sender.confirmBytesTo(destination, bytes.data(), length, success);
    }
};

class RegisteredMatchHandshakeTests : public OfflineMatchQueueTests {
public:
    /** Starts two cable-peered devices with registered Hunter and Bounty profiles. */
    void SetUp() override {
        OfflineMatchQueueTests::SetUp();
        bountyTap.attach(bountyDevice.mockPeerComms);
        bountyManager.emplace(bountyDevice.wirelessManager);
        char bountyCode[] = "bnty";
        bountyPlayer.setUserID(bountyCode);
        bountyRdc.setPeerMac(SerialIdentifier::INPUT_JACK, hunterMac);
        bountyManager->setRemoteDeviceCoordinator(&bountyRdc);
        bountyManager->initialize(&bountyPlayer, &bountyStorage);
        bountyManager->setNdnMatchStore(&bountyPending, []() { return true; });
        matchManager->initialize(player, &storage);
        matchManager->setNdnMatchStore(&hunterPending, []() { return true; });
        capture(device.mockPeerComms, hunterFrames);
        capture(bountyDevice.mockPeerComms, bountyFrames);
        ASSERT_TRUE(UUIDBytes::parse("8f2818c8-dd16-4a12-a021-6e5c06c17bc6", hunterId));
        ASSERT_TRUE(UUIDBytes::parse("af2818c8-dd16-4a12-a021-6e5c06c17bc6", bountyId));
        ASSERT_TRUE(UUIDBytes::parse("b02818c8-dd16-4a12-a021-6e5c06c17bc6", hunterTeam.id));
        ASSERT_TRUE(UUIDBytes::parse("c02818c8-dd16-4a12-a021-6e5c06c17bc6", bountyTeam.id));
        player->applyRegistrationProfile(hunterId, "Hunter", hunterTeam, {});
        bountyPlayer.applyRegistrationProfile(bountyId, "Bounty", bountyTeam, {});
    }

    /** Captures frames so the test can decide which peer sees each transmission. */
    static void capture(MockPeerComms* radio, std::vector<CapturedMatchFrame>& frames) {
        using ::testing::_;
        ON_CALL(*radio, sendData(_, PktType::kMatchCommand, _, _))
        .WillByDefault([&frames](const uint8_t*, PktType, const uint8_t* bytes, size_t length) {
            if (length > sizeof(RegisteredMatchPacket)) return -1;
            CapturedMatchFrame& frame = frames.emplace_back();
            frame.length = length;
            std::memcpy(frame.bytes.data(), bytes, length);
            return 1;
        });
    }

    /** Delivers the capability exchange, leaving the registered offer in flight. */
    void negotiate() {
        setupMatchAsHunter();
        ASSERT_EQ(hunterFrames.size(), 1u);
        ASSERT_EQ(hunterFrames.front().length, sizeof(MatchPacket));
        hunterFrames.front().deliver(bountyTap, hunterMac);
        hunterFrames.front().confirm(radioTap, bountyMac);
        ASSERT_EQ(bountyFrames.size(), 1u);
        ASSERT_EQ(bountyFrames.front().length, sizeof(MatchPacket));
        EXPECT_EQ(bountyFrames.front().getGameplay().command, MatchCmd::ACCEPT_REGISTRATION);
        bountyFrames.front().deliver(radioTap, bountyMac);
        bountyFrames.front().confirm(bountyTap, hunterMac);
        EXPECT_FALSE(matchManager->isMatchReady());
        EXPECT_FALSE(bountyManager->isMatchReady());
        ASSERT_EQ(hunterFrames.size(), 2u);
        ASSERT_EQ(hunterFrames.back().length, sizeof(RegisteredMatchPacket));
        EXPECT_EQ(hunterFrames.back().getGameplay().command, MatchCmd::SEND_REGISTERED_MATCH_ID);
    }

    uint8_t hunterMac[6] = {6, 5, 4, 3, 2, 1};
    const uint8_t bountyMac[6] = {1, 2, 3, 4, 5, 6};
    MockDevice bountyDevice;
    QuickdrawRadioTap bountyTap;
    Player bountyPlayer;
    FakeRemoteDeviceCoordinator bountyRdc;
    UUIDBytes hunterId;
    UUIDBytes bountyId;
    Team hunterTeam{{}, "Hunter"};
    Team bountyTeam{{}, "Bounty"};
    NativePrefsDriver bountyStorage{"bounty-local-matches", {MATCHES_PREFS_NAMESPACE}};
    NativePrefsDriver hunterPendingStorage{"hunter-pending", {NDN_MATCH_NAMESPACE}};
    NativePrefsDriver bountyPendingStorage{"bounty-pending", {NDN_MATCH_NAMESPACE}};
    NdnMatchStore hunterPending{hunterPendingStorage};
    NdnMatchStore bountyPending{bountyPendingStorage};
    std::vector<CapturedMatchFrame> hunterFrames;
    std::vector<CapturedMatchFrame> bountyFrames;
    std::optional<MatchManager> bountyManager;
};

TEST_F(RegisteredMatchHandshakeTests, onlyRetriedRegisteredAckReadiesAndIdentifiesBothPeers) {
    ASSERT_NO_FATAL_FAILURE(negotiate());

    MatchPacket legacyAck = bountyFrames.front().getGameplay();
    legacyAck.command = MatchCmd::MATCH_ID_ACK;
    legacyAck.seqId = 0;
    radioTap.deliverFrameFrom(bountyMac, &legacyAck);
    EXPECT_FALSE(matchManager->isMatchReady());
    // The former experimental extension cannot stand in for the negotiated ACK either.
    RegisteredMatchPacket draftAck{};
    draftAck.gameplay = legacyAck;
    std::memcpy(draftAck.registeredPlayer, bountyId.bytes, UUIDBytes::SIZE);
    radioTap.deliverBytesTo(bountyMac, reinterpret_cast<const uint8_t*>(&draftAck),
                            sizeof(draftAck));
    EXPECT_FALSE(matchManager->isMatchReady());

    // Out-of-order repetitions must neither replace the registered offer nor create a legacy ACK.
    bountyFrames.front().deliver(radioTap, bountyMac);
    hunterFrames.front().deliver(bountyTap, hunterMac);
    ASSERT_EQ(hunterFrames.size(), 2u);
    ASSERT_EQ(bountyFrames.size(), 1u);
    hunterFrames.back().deliver(bountyTap, hunterMac);
    hunterFrames.back().confirm(radioTap, bountyMac);
    ASSERT_EQ(bountyFrames.size(), 2u);
    const CapturedMatchFrame firstAck = bountyFrames.back();
    ASSERT_EQ(firstAck.length, sizeof(RegisteredMatchPacket));
    ASSERT_EQ(firstAck.getGameplay().command, MatchCmd::REGISTERED_MATCH_ID_ACK);
    hunterFrames.front().deliver(bountyTap, hunterMac);
    hunterFrames.back().deliver(bountyTap, hunterMac);
    ASSERT_EQ(bountyFrames.size(), 2u);

    firstAck.confirm(bountyTap, hunterMac, false);
    EXPECT_FALSE(matchManager->isMatchReady());
    EXPECT_FALSE(bountyManager->isMatchReady());
    fakeClock->advance(Resender::INITIAL_TIMEOUT_MS + 1);
    bountyManager->sync();
    ASSERT_EQ(bountyFrames.size(), 3u);
    EXPECT_EQ(bountyFrames.back().bytes, firstAck.bytes);

    // The one registered ACK is the only gameplay ACK either radio sees on the wire.
    bountyFrames.back().deliver(radioTap, bountyMac);
    ASSERT_TRUE(matchManager->isMatchReady());
    EXPECT_FALSE(bountyManager->isMatchReady());
    bountyFrames.back().confirm(bountyTap, hunterMac);
    ASSERT_TRUE(bountyManager->isMatchReady());

    for (MatchManager* manager : {matchManager, &*bountyManager}) {
        manager->setHunterDrawTime(220);
        manager->setBountyDrawTime(340);
        manager->setReceivedDrawResult();
        ASSERT_TRUE(manager->finalizeMatch());
        EXPECT_EQ(manager->getStoredMatchCount(), 0u);
    }
    for (NdnMatchStore* queue : {&hunterPending, &bountyPending}) {
        uint32_t number = 0;
        NdnMatchRecord record{};
        ASSERT_TRUE(queue->readPending(number, record));
        EXPECT_EQ(number, 1u);
        EXPECT_EQ(record.hunterId, hunterId);
        EXPECT_EQ(record.bountyId, bountyId);
        EXPECT_EQ(record.hunterTeamId, hunterTeam.id);
        EXPECT_EQ(record.bountyTeamId, bountyTeam.id);
        EXPECT_EQ(record.winnerId, hunterId);
        EXPECT_EQ(record.occurredAtUnixMs, 0);
    }
}

TEST_F(RegisteredMatchHandshakeTests, deliveredAcceptanceCannotStartMatchWithoutRegisteredOffer) {
    ASSERT_NO_FATAL_FAILURE(negotiate());
    // Give the registered offer its full retry window, but drop every copy.
    fakeClock->advance(Resender::INITIAL_TIMEOUT_MS + 1);
    matchManager->sync();
    ASSERT_EQ(hunterFrames.size(), 3u);
    fakeClock->advance(2 * Resender::STALE_AFTER_MS + 251);
    bountyManager->sync();
    EXPECT_FALSE(bountyManager->getCurrentMatch());
    EXPECT_EQ(bountyFrames.size(), 1u);
    EXPECT_FALSE(matchManager->isMatchReady());
    matchManager->sync();
    EXPECT_FALSE(matchManager->getCurrentMatch());
}

TEST_F(RegisteredMatchHandshakeTests, registeredBountyRepliesToOriginalHunterWithOnlyLegacyAck) {
    MatchPacket original{};
    IdGenerator::copyId(original.matchId, "a1111111-2222-4000-8000-333333333333");
    IdGenerator::copyId(original.playerId, "hunt");
    original.isHunter = true;
    original.command = MatchCmd::SEND_MATCH_ID;
    original.seqId = 1;
    bountyTap.deliverFrameFrom(hunterMac, &original);
    ASSERT_EQ(bountyFrames.size(), 1u);
    ASSERT_EQ(bountyFrames.front().length, sizeof(MatchPacket));
    EXPECT_EQ(bountyFrames.front().getGameplay().command, MatchCmd::MATCH_ID_ACK);
    EXPECT_FALSE(bountyManager->isMatchReady());
    bountyFrames.front().confirm(bountyTap, hunterMac);
    EXPECT_TRUE(bountyManager->isMatchReady());
    ASSERT_TRUE(bountyManager->finalizeMatch());
    EXPECT_EQ(bountyManager->getStoredMatchCount(), 1u);
    uint32_t number = 0;
    NdnMatchRecord record{};
    EXPECT_FALSE(bountyPending.readPending(number, record));
}

TEST_F(RegisteredMatchHandshakeTests, unregisteredSuccessorAnswersOfferWithoutNegotiating) {
    bountyPlayer.clearRegistrationProfile();
    setupMatchAsHunter();
    ASSERT_EQ(hunterFrames.size(), 1u);
    ASSERT_EQ(hunterFrames.front().getGameplay().boostMs, MatchCmd::REGISTRATION_OFFER);
    hunterFrames.front().deliver(bountyTap, hunterMac);

    ASSERT_EQ(bountyFrames.size(), 1u);
    ASSERT_EQ(bountyFrames.front().length, sizeof(MatchPacket));
    EXPECT_EQ(bountyFrames.front().getGameplay().command, MatchCmd::MATCH_ID_ACK);
    bountyFrames.front().deliver(radioTap, bountyMac);
    bountyFrames.front().confirm(bountyTap, hunterMac);
    ASSERT_TRUE(matchManager->isMatchReady());
    ASSERT_TRUE(bountyManager->isMatchReady());
    for (MatchManager* manager : {matchManager, &*bountyManager}) {
        ASSERT_TRUE(manager->finalizeMatch());
        EXPECT_EQ(manager->getStoredMatchCount(), 1u);
    }
    uint32_t number = 0;
    NdnMatchRecord record{};
    EXPECT_FALSE(hunterPending.readPending(number, record));
    EXPECT_FALSE(bountyPending.readPending(number, record));
}

class QueuedMatchHandshakeTests : public RegisteredMatchHandshakeTests {
public:
    /** Routes the Bounty's matching radio calls through the real software queue. */
    void useBountyQueue() {
        using ::testing::_;
        ON_CALL(*bountyDevice.mockPeerComms,
                sendDataWithDeadline(_, PktType::kMatchCommand, _, _, _))
        .WillByDefault(
        [this](const uint8_t* dst, PktType type, const uint8_t* data, size_t length,
               SimpleTimer deadline) { return enqueue(dst, type, data, length, deadline); });
        ON_CALL(*bountyDevice.mockPeerComms, sendData(_, PktType::kMatchCommand, _, _))
        .WillByDefault([this](const uint8_t* dst, PktType type, const uint8_t* data,
                              size_t length) { return enqueue(dst, type, data, length, {}); });
        ON_CALL(*bountyDevice.mockPeerComms, cancelPendingSends(_, _, _, _))
        .WillByDefault(
        [this](const uint8_t* dst, PktType type, const uint8_t* data, size_t length) {
            bountyQueue.cancelIf(
            [=](const PeerSendFrame& frame) { return frame.matches(dst, type, data, length); });
        });
    }

    /** Makes radio-owned frame bytes of exactly the shape that ESP-NOW queues. */
    int enqueue(const uint8_t* dst, PktType type, const uint8_t* data, size_t length,
                SimpleTimer deadline) {
        PeerSendFrame frame{};
        std::memcpy(frame.dstMac, dst, sizeof(frame.dstMac));
        frame.len = sizeof(DataPktHdr) + length;
        frame.ptr = static_cast<uint8_t*>(std::malloc(frame.len));
        if (frame.ptr == nullptr) return -1;
        reinterpret_cast<DataPktHdr*>(frame.ptr)->packetType = type;
        std::memcpy(frame.ptr + sizeof(DataPktHdr), data, length);
        frame.deadline = deadline;
        bountyQueue.enqueue(frame);
        return 0;
    }

    /** Hands the next frame to the simulated radio, which can deliver it to the Hunter. */
    bool submitBountyFrame(bool deliver) {
        if (!bountyQueue.claimNext([](const PeerSendFrame&) { return true; })) return false;
        if (deliver) {
            const PeerSendFrame& frame = bountyQueue.getInFlight();
            radioTap.deliverBytesTo(bountyMac, frame.ptr + sizeof(DataPktHdr),
                                    frame.len - sizeof(DataPktHdr));
        }
        return true;
    }

    /** Only the simulated radio completion releases the claimed slot. */
    void completeBountyFrame() { std::free(bountyQueue.releaseInFlight().ptr); }

    /** Reads the shared match packet prefix of a submitted match frame. */
    MatchPacket getBountyFrameGameplay() const {
        MatchPacket packet{};
        std::memcpy(&packet, bountyQueue.getInFlight().ptr + sizeof(DataPktHdr), sizeof(packet));
        return packet;
    }

    /** Destroys the manager before the queue and its mocked callbacks. */
    void TearDown() override {
        bountyManager.reset();
        RegisteredMatchHandshakeTests::TearDown();
    }

    PeerSendQueue bountyQueue;
};

TEST_F(QueuedMatchHandshakeTests, expiredQueuedFinalAckCannotStartTheHunterOnTheDriverFirstTick) {
    ASSERT_NO_FATAL_FAILURE(negotiate());
    useBountyQueue();

    // The radio is busy through the ACK's original send and its first resend.
    const uint8_t blocker = 0;
    ASSERT_EQ(enqueue(hunterMac, PktType::kCrashRecord, &blocker, sizeof(blocker), {}), 0);
    ASSERT_TRUE(submitBountyFrame(false));
    hunterFrames.back().deliver(bountyTap, hunterMac);
    hunterFrames.back().confirm(radioTap, bountyMac);
    ASSERT_TRUE(bountyManager->getCurrentMatch());
    EXPECT_FALSE(bountyManager->isMatchReady());
    fakeClock->advance(Resender::INITIAL_TIMEOUT_MS + 1);
    bountyManager->sync();

    const unsigned long remaining = Resender::RETRANSMIT_SPAN_MS - Resender::INITIAL_TIMEOUT_MS;
    fakeClock->advance(remaining);
    completeBountyFrame();
    EXPECT_FALSE(submitBountyFrame(true));

    bountyManager->sync();
    EXPECT_FALSE(bountyManager->getCurrentMatch());
    ASSERT_TRUE(matchManager->getCurrentMatch());
    EXPECT_FALSE(matchManager->isMatchReady());
}

TEST_F(QueuedMatchHandshakeTests, clearingTheFinalAckKeepsTheSlotAndUnrelatedResultRetries) {
    bountyManager->initializeShootoutMatch("shootout-previous", hunterMac, false);
    bountyManager->sendNeverPressed(4000);
    bountyManager->clearCurrentMatch();
    ASSERT_EQ(bountyFrames.size(), 1u);
    ASSERT_EQ(bountyFrames.back().getGameplay().command, MatchCmd::NEVER_PRESSED);
    bountyFrames.clear();

    ASSERT_NO_FATAL_FAILURE(negotiate());
    useBountyQueue();
    hunterFrames.back().deliver(bountyTap, hunterMac);
    hunterFrames.back().confirm(radioTap, bountyMac);
    ASSERT_TRUE(submitBountyFrame(false));
    ASSERT_EQ(getBountyFrameGameplay().command, MatchCmd::REGISTERED_MATCH_ID_ACK);
    ASSERT_TRUE(bountyQueue.canSubmitInFlight());
    fakeClock->advance(Resender::INITIAL_TIMEOUT_MS + 1);
    bountyManager->sync();

    bountyManager->clearCurrentMatch();
    EXPECT_FALSE(bountyManager->getCurrentMatch());
    EXPECT_FALSE(bountyQueue.canSubmitInFlight());
    ASSERT_TRUE(bountyQueue.hasInFlight());
    EXPECT_FALSE(submitBountyFrame(true));
    completeBountyFrame();

    // A previous match's result to the same MAC and packet type is not part of the handshake.
    ASSERT_TRUE(submitBountyFrame(true));
    EXPECT_EQ(getBountyFrameGameplay().command, MatchCmd::NEVER_PRESSED);
    completeBountyFrame();
    EXPECT_FALSE(submitBountyFrame(true));
    EXPECT_FALSE(matchManager->isMatchReady());

    fakeClock->advance(2 * Resender::INITIAL_TIMEOUT_MS + 1);
    bountyManager->sync();
    ASSERT_TRUE(submitBountyFrame(true));
    EXPECT_EQ(getBountyFrameGameplay().command, MatchCmd::NEVER_PRESSED);
    completeBountyFrame();
    EXPECT_FALSE(submitBountyFrame(true));
}

TEST_F(QueuedMatchHandshakeTests, abandonedFinalAckCannotRetryOrReleaseItsSlotEarly) {
    ASSERT_NO_FATAL_FAILURE(negotiate());
    useBountyQueue();
    hunterFrames.back().deliver(bountyTap, hunterMac);
    hunterFrames.back().confirm(radioTap, bountyMac);
    ASSERT_TRUE(submitBountyFrame(false));
    ASSERT_EQ(getBountyFrameGameplay().command, MatchCmd::REGISTERED_MATCH_ID_ACK);

    fakeClock->advance(Resender::RETRANSMIT_SPAN_MS + 1);
    EXPECT_FALSE(bountyQueue.canSubmitInFlight());
    bountyManager->sync();
    EXPECT_FALSE(bountyManager->getCurrentMatch());
    ASSERT_TRUE(bountyQueue.hasInFlight());
    EXPECT_TRUE(bountyQueue.isInFlightCancelled());

    const PeerSendFrame frame = bountyQueue.releaseInFlight();
    bountyTap.confirmBytesTo(frame.dstMac, frame.ptr + sizeof(DataPktHdr),
                             frame.len - sizeof(DataPktHdr), false);
    std::free(frame.ptr);
    EXPECT_FALSE(submitBountyFrame(true));
    EXPECT_FALSE(matchManager->isMatchReady());
}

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
    suite->matchManager->initializeShootoutMatch(
        "SHT-00000000000000000000000000000000", opponent, false);
    ASSERT_FALSE(suite->matchManager->isLocalHunter());

    suite->matchManager->clearCurrentMatch();
    uint8_t nextOpponent[6] = {0x09, 0, 0, 0, 0, 0};
    suite->matchManager->initializeShootoutMatch(
        "SHT-00000000000000000000000000000001", nextOpponent, true);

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

// NEVER_PRESSED forged by a non-opponent MAC must not set opponentNeverPressed
// (which would otherwise force didWin() to true).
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

// SEND_MATCH_ID from a MAC that isn't an RDC direct peer must be rejected.
// The fixture stubs INPUT_JACK peer to 0x01,0x02,...; this test sends from a
// different MAC and verifies the gate refuses it.
inline void matchManagerSendMatchIdRejectsUnknownPeer(MatchManager* mm, Player* player) {
    player->setIsHunter(false);
    uint8_t strangerMac[6] = {0xDE, 0xAD, 0xBE, 0xEF, 0xCA, 0xFE};
    MatchCommand cmd(strangerMac, MatchCmd::SEND_MATCH_ID, "match-id-000000000000000000000000000",
                     "xxxx", 0, true);
    mm->listenForMatchEvents(cmd);

    EXPECT_FALSE(mm->getCurrentMatch().has_value());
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

// Regression guard for the both-timed-out deadlock: if our grace expired and
// the opponent's NEVER_PRESSED packet dropped, we previously stayed stuck
// because no clause in matchResultsAreIn fired. The deadlock-escape clause
// `|| gracePeriodExpiredNoResult` must let us finalize from our own state.
inline void matchManagerGraceExpiredAloneFinalizes(MatchManager* mm, Player* player) {
    player->setIsHunter(true);
    uint8_t dummyMac[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};
    mm->initializeMatch(dummyMac);

    // Simulate: grace expired on our side (setNeverPressed sets the flag),
    // but the opponent's NEVER_PRESSED never arrived (so neither
    // hasReceivedDrawResult nor opponentNeverPressed is set), and we never
    // pressed (hasPressedButton stays false).
    mm->setNeverPressed();

    // Pre-fix: all three clauses in matchResultsAreIn returned false → stuck.
    // Post-fix: the 4th escape clause (gracePeriodExpiredNoResult alone) fires.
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
