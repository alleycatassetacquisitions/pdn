#pragma once

#include "alleycat-server/fdn-provisioning-manager.hpp"
#include "device-player-codec-tests.hpp"
#include "fake-band-reader.hpp"
#include "rdc-application-frame-tests.hpp"

class FdnRegistrationTests : public testing::Test {
public:
    using Message = DeskTransaction::Message;
    using Header = DeskTransaction::Header;
    static constexpr uint8_t PDN_A[6] = {0xA1, 2, 3, 4, 5, 6};
    static constexpr uint8_t PDN_B[6] = {0xB1, 2, 3, 4, 5, 6};

    class FdnDevice : public MockDevice {
    public:
        /** The provisioner runs against the actual FDN coordinator. */
        DeviceType getDeviceType() override { return DeviceType::FDN; }
    };

    /** Captures HTTP and drives the real cable parser with synthetic frames. */
    void SetUp() override {
        clock.setTime(1000);
        SimpleTimer::setPlatformClock(&clock);
        wireRadioDefaults(device, fdnMac);
        ON_CALL(*device.mockPeerComms, setPacketHandler(PktType::kPdnConnectionContext, _, _))
        .WillByDefault(
        testing::DoAll(testing::SaveArg<1>(&context), testing::SaveArg<2>(&contextArg)));
        ON_CALL(*device.mockHttpClient, queueRequest(_))
        .WillByDefault(testing::Invoke([this](HttpRequest&& request) {
            requests.push_back(std::move(request));
            return true;
        }));
        device.serialManager->setInputJack(&jack1);
        device.serialManager->setSecondaryInputJack(&jack2);
        rdc.setExternalConnectivityTask(true);
        rdc.initialize(device.wirelessManager, device.serialManager, &device);
        manager = new FdnProvisioningManager(device.wirelessManager, &rdc, &reader,
                                             [this](SerialIdentifier selected) {
                                                 if (selected == SerialIdentifier::INPUT_JACK)
                                                     jack1.exec();
                                                 else
                                                     jack2.exec();
                                             });
        manager->setRegistrationScreenShown(true);
        manager->setOnViewChanged([this](const RegistrationView& changed) { view = changed; });
    }

    /** Stops the provisioner before its coordinator. */
    void TearDown() override {
        delete manager;
        SimpleTimer::setPlatformClock(nullptr);
    }

    /** Delivers the peer's next HELLO on the selected cable. */
    void hello(NativeSerialDriver& jack, const uint8_t* mac) {
        HelloPayload frame{};
        memcpy(frame.source, mac, 6);
        frame.deviceType = static_cast<uint8_t>(DeviceType::PDN);
        deliverFrame(jack, encodeFramed(frame));
    }

    /** Delivers a real parsed context rather than simulating a registration acknowledgement. */
    void profile(const uint8_t* mac, bool registered) {
        PdnConnectionContext frame{};
        frame.seqId = ++seq;
        frame.player.registered = registered;
        context(mac, reinterpret_cast<const uint8_t*>(&frame), sizeof(frame), contextArg);
    }

    /** Establishes HELLO plus normal PDN profile on one jack. */
    void connect(NativeSerialDriver& jack, const uint8_t* mac) {
        hello(jack, mac);
        rdc.sync(&device);
        profile(mac, false);
        step();
    }

    /** Steps the real coordinator and desk after input parsing. */
    void step() {
        rdc.sync(&device);
        manager->sync();
    }

    /** Delivers an exact synthetic cable control frame. */
    void input(NativeSerialDriver& jack, const uint8_t* mac, Header header) {
        const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&header);
        deliverFrame(
        jack, applicationFrameBytes(static_cast<uint8_t>(ApplicationFrameKind::DESK_TRANSACTION),
                                    mac, std::vector<uint8_t>(bytes, bytes + sizeof(header))));
    }

    /** Collects the next actual cable write and releases its transmit slot. */
    std::vector<uint8_t> output(NativeSerialDriver& jack) {
        rdc.emitHello();
        step();
        DecodedJackOutput decoded = decodeJackOutput(jack);
        if (decoded.payloads.empty()) return {};
        EXPECT_EQ(decoded.payloads.size(), 1U);
        return decoded.payloads.front();
    }

    /** Opens a real lookup after the displayed turn is acknowledged on the wire. */
    Header begin() {
        connect(jack1, PDN_A);
        input(jack1, PDN_A, {Message::JOIN, 11, 0, 0});
        step();
        manager->markViewDisplayed(view);
        reader.tapBand({4, 0xA2, 0x1B, 0x9C});
        const std::vector<uint8_t> sent = output(jack1);
        Header offer{};
        EXPECT_TRUE(DeskTransaction::read(sent.data(), sent.size(), offer));
        EXPECT_EQ(offer.message, Message::OFFER);
        input(jack1, PDN_A, {Message::ACCEPT, offer.join, offer.transaction, 0});
        step();
        EXPECT_EQ(requests.size(), 1U);
        return offer;
    }

    class SteppedReceiveClock : public FakePlatformClock {
    public:
        /** Advances one millisecond just before the selected subsequent clock sample. */
        unsigned long milliseconds() override {
            if (samplesUntilStep != 0 && --samplesUntilStep == 0) advance(1);
            return FakePlatformClock::milliseconds();
        }

        unsigned samplesUntilStep = 0;
    };

    SteppedReceiveClock clock;
    FdnDevice device;
    uint8_t fdnMac[6] = {1, 2, 3, 4, 5, 6};
    NativeSerialDriver jack1{"desk-primary"};
    NativeSerialDriver jack2{"desk-secondary"};
    RemoteDeviceCoordinator rdc;
    FakeBandReader reader;
    FdnProvisioningManager* manager = nullptr;
    RegistrationView view;
    std::vector<HttpRequest> requests;
    PeerCommsInterface::PacketCallback context;
    void* contextArg = nullptr;
    uint8_t seq = 0;
    /** Delivers all but the final write outcome, which production settles after the FDN tick. */
    void writeFinalDataWithoutSettling(const Header& offer) {
        requests[0].onSuccess(encodeTestPlayerWithKey(RECORD_KEY_SIZE));
        step();
        ASSERT_FALSE(output(jack1).empty());
        for (size_t offset = 0; offset < DeskTransaction::DELIVERY_SIZE;
             offset += DeskTransaction::CHUNK_SIZE) {
            input(jack1, PDN_A,
                  {Message::PULL, offer.join, offer.transaction, static_cast<uint16_t>(offset)});
            step();
            rdc.emitHello();
            const DecodedJackOutput decoded = decodeJackOutput(jack1);
            ASSERT_EQ(decoded.payloads.size(), 1U);
            EXPECT_EQ(decoded.payloads[0].size(),
                      sizeof(Header) + DeskTransaction::chunkLength(offset));
        }
    }
};

TEST_F(FdnRegistrationTests, NoOptInOrNoDisplayedTurnDoesNotStartLookup) {
    connect(jack1, PDN_A);
    reader.tapBand({4, 0xA2, 0x1B, 0x9C});
    EXPECT_EQ(view.screen, RegistrationScreen::NONE);
    input(jack1, PDN_A, {Message::JOIN, 11, 0, 0});
    step();
    EXPECT_EQ(view.screen, RegistrationScreen::TAP_BAND);
    reader.tapBand({4, 0xA2, 0x1B, 0x9C});
    EXPECT_TRUE(output(jack1).empty());
    EXPECT_TRUE(requests.empty());
}

TEST_F(FdnRegistrationTests, QueuedReplacementCannotTakeTheDisplayedTurn) {
    connect(jack1, PDN_A);
    input(jack1, PDN_A, {Message::JOIN, 11, 0, 0});
    step();
    manager->markViewDisplayed(view);
    connect(jack2, PDN_B);
    input(jack2, PDN_B, {Message::JOIN, 22, 0, 0});
    step();
    input(jack1, PDN_A, {Message::LEAVE, 11, 0, 0});
    rdc.sync(&device);
    reader.tapBand({4, 0xA2, 0x1B, 0x9C});
    step();
    EXPECT_EQ(view.jack, SerialIdentifier::INPUT_JACK_SECONDARY);
    EXPECT_TRUE(output(jack2).empty());
    EXPECT_TRUE(requests.empty());
}

TEST_F(FdnRegistrationTests, LateHttpAndSameMacReplugDoNotIssueKey) {
    begin();
    ASSERT_EQ(requests.size(), 1U);
    clock.advance(FdnProvisioningManager::LOOKUP_TIMEOUT_MS + 1);
    requests[0].onSuccess(encodeTestPlayerWithKey(RECORD_KEY_SIZE));
    step();
    EXPECT_NE(view.outcome, RegistrationOutcome::REGISTERED);
    connect(jack1, PDN_A);
    input(jack1, PDN_A, {Message::JOIN, 12, 0, 0});
    step();
    requests[0].onSuccess(encodeTestPlayerWithKey(RECORD_KEY_SIZE));
    step();
    EXPECT_TRUE(output(jack1).empty());
}

TEST_F(FdnRegistrationTests, ColdAssociationStillProcessesHelloAndCancelsBeforeWrite) {
    const Header offer = begin();
    ASSERT_EQ(requests.size(), 1U);
    for (int tick = 0; tick < 5; ++tick) {
        clock.advance(RemoteDeviceCoordinator::HELLO_CADENCE_MS);
        hello(jack1, PDN_A);
        step();
        rdc.emitHello();
        const DecodedJackOutput written = decodeJackOutput(jack1);
        EXPECT_EQ(written.opcodes, std::vector<uint8_t>{OP_HELLO});
    }
    ASSERT_TRUE(requests[0].authorizeDispatch());
    const Header leave{Message::LEAVE, offer.join, 0, 0};
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&leave);
    jack1.injectBytes(
    applicationFrameBytes(static_cast<uint8_t>(ApplicationFrameKind::DESK_TRANSACTION), PDN_A,
                          {bytes, bytes + sizeof(leave)}));
    EXPECT_FALSE(requests[0].authorizeDispatch());
    step();
    EXPECT_EQ(view.outcome, RegistrationOutcome::PDN_LEFT);
}

TEST_F(FdnRegistrationTests, LeaveRevokesDataAlreadyQueuedForTheUart) {
    const Header offer = begin();
    ASSERT_EQ(requests.size(), 1U);
    requests[0].onSuccess(encodeTestPlayerWithKey(RECORD_KEY_SIZE));
    step();
    ASSERT_FALSE(output(jack1).empty());
    input(jack1, PDN_A, {Message::PULL, offer.join, offer.transaction, 0});
    step();
    input(jack1, PDN_A, {Message::LEAVE, offer.join, 0, 0});
    rdc.emitHello();
    EXPECT_TRUE(decodeJackOutput(jack1).payloads.empty());
    step();
    EXPECT_EQ(view.outcome, RegistrationOutcome::PDN_LEFT);
}

TEST_F(FdnRegistrationTests, WrongJoinDoesNotRevokeQueuedData) {
    const Header offer = begin();
    ASSERT_EQ(requests.size(), 1U);
    requests[0].onSuccess(encodeTestPlayerWithKey(RECORD_KEY_SIZE));
    step();
    ASSERT_FALSE(output(jack1).empty());
    input(jack1, PDN_A, {Message::PULL, offer.join, offer.transaction, 0});
    step();
    input(jack1, PDN_A, {Message::LEAVE, offer.join + 1, 0, 0});
    EXPECT_EQ(output(jack1).size(), sizeof(Header) + DeskTransaction::chunkLength(0));
}

TEST_F(FdnRegistrationTests, ReplacementRevokesBeforeLinkDismountCallsBack) {
    const Header offer = begin();
    ASSERT_EQ(requests.size(), 1U);
    requests[0].onSuccess(encodeTestPlayerWithKey(RECORD_KEY_SIZE));
    step();
    ASSERT_FALSE(output(jack1).empty());
    input(jack1, PDN_A, {Message::PULL, offer.join, offer.transaction, 0});
    step();
    bool emittedDuringDismount = false;
    rdc.setOnJackChange([&](SerialIdentifier jack, bool connected) {
        if (jack == SerialIdentifier::INPUT_JACK && !connected) {
            emittedDuringDismount = true;
            rdc.emitHello();
            EXPECT_TRUE(decodeJackOutput(jack1).payloads.empty());
        }
    });
    hello(jack1, PDN_B);
    EXPECT_TRUE(emittedDuringDismount);
    rdc.setOnJackChange(nullptr);
    step();
    EXPECT_EQ(view.outcome, RegistrationOutcome::PDN_LEFT);
}

TEST_F(FdnRegistrationTests, WriterDropsQueuedDataAtDeadlineEvenWithoutAnotherDeskTick) {
    const Header offer = begin();
    ASSERT_EQ(requests.size(), 1U);
    requests[0].onSuccess(encodeTestPlayerWithKey(RECORD_KEY_SIZE));
    step();
    ASSERT_FALSE(output(jack1).empty());
    for (unsigned long elapsed = 20; elapsed < DeskTransaction::DELIVERY_TIMEOUT_MS;
         elapsed += 20) {
        clock.advance(20);
        hello(jack1, PDN_A);
    }
    input(jack1, PDN_A, {Message::PULL, offer.join, offer.transaction, 0});
    step();
    clock.advance(20);
    EXPECT_TRUE(output(jack1).empty());
}

TEST_F(FdnRegistrationTests, WriterCannotAcquireDataDuringSilenceDismount) {
    const Header offer = begin();
    ASSERT_EQ(requests.size(), 1U);
    requests[0].onSuccess(encodeTestPlayerWithKey(RECORD_KEY_SIZE));
    step();
    ASSERT_FALSE(output(jack1).empty());
    input(jack1, PDN_A, {Message::PULL, offer.join, offer.transaction, 0});
    step();

    constexpr unsigned long RECEIVED_AT = 1020;
    clock.setTime(RECEIVED_AT);
    // The byte-at-a-time parser samples once for the first byte and twice per
    // remaining byte. Then straddle a tick between the old watchdog and writer
    // timestamp samples (the second and third reads in the HELLO callback).
    clock.samplesUntilStep = 2 * HELLO_FRAME_LEN + 2;
    hello(jack1, PDN_A);
    clock.samplesUntilStep = 0;

    clock.setTime(RECEIVED_AT + RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS);
    EXPECT_NE(rdc.getJackSession(SerialIdentifier::INPUT_JACK), 0U);
    bool dismounted = false;
    rdc.setOnJackChange([&](SerialIdentifier jack, bool connected) {
        if (jack == SerialIdentifier::INPUT_JACK && !connected) {
            dismounted = true;
            rdc.emitHello();
            EXPECT_TRUE(decodeJackOutput(jack1).payloads.empty());
        }
    });
    clock.advance(1);
    rdc.sync(&device);
    rdc.setOnJackChange(nullptr);
    EXPECT_TRUE(dismounted);
    manager->sync();
    EXPECT_EQ(view.outcome, RegistrationOutcome::PDN_LEFT);
}

TEST_F(FdnRegistrationTests, QueuedPullCannotCrossSameMacSilence) {
    const Header offer = begin();
    ASSERT_EQ(requests.size(), 1U);
    requests[0].onSuccess(encodeTestPlayerWithKey(RECORD_KEY_SIZE));
    step();
    ASSERT_FALSE(output(jack1).empty());
    input(jack1, PDN_A, {Message::PULL, offer.join, offer.transaction, 0});
    clock.advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    hello(jack1, PDN_A);
    step();
    EXPECT_TRUE(output(jack1).empty()) << "a pre-unplug pull released a key on the new session";
    EXPECT_EQ(view.outcome, RegistrationOutcome::PDN_LEFT);
}

TEST_F(FdnRegistrationTests, OnlyCurrentPullsAndTransactionConfirmationCompleteDesk) {
    const Header offer = begin();
    ASSERT_EQ(requests.size(), 1U);
    requests[0].onSuccess(encodeTestPlayerWithKey(RECORD_KEY_SIZE));
    step();
    Header ready{};
    const std::vector<uint8_t> received = output(jack1);
    ASSERT_TRUE(DeskTransaction::read(received.data(), received.size(), ready));
    ASSERT_EQ(ready.message, Message::READY);
    input(jack1, PDN_A, {Message::PULL, offer.join, offer.transaction + 1, 0});
    step();
    EXPECT_TRUE(output(jack1).empty());
    for (size_t offset = 0; offset < DeskTransaction::DELIVERY_SIZE;
         offset += DeskTransaction::CHUNK_SIZE) {
        input(jack1, PDN_A,
              {Message::PULL, offer.join, offer.transaction, static_cast<uint16_t>(offset)});
        step();
        const std::vector<uint8_t> chunk = output(jack1);
        ASSERT_EQ(chunk.size(), sizeof(Header) + DeskTransaction::chunkLength(offset));
        if (offset == 0) EXPECT_EQ(chunk[sizeof(Header)], 0xA5);
    }
    profile(PDN_A, true);
    step();
    EXPECT_EQ(view.screen, RegistrationScreen::CONFIRMING);
    input(jack1, PDN_A,
          {Message::CONFIRM, offer.join, offer.transaction + 1, DeskTransaction::DELIVERY_SIZE});
    step();
    EXPECT_EQ(view.screen, RegistrationScreen::CONFIRMING);
    input(jack1, PDN_A,
          {Message::CONFIRM, offer.join, offer.transaction, DeskTransaction::DELIVERY_SIZE});
    step();
    EXPECT_EQ(view.screen, RegistrationScreen::RESULT);
    EXPECT_EQ(view.outcome, RegistrationOutcome::REGISTERED);
}

TEST_F(FdnRegistrationTests, FirmwareTickAcceptsBufferedConfirmBeforeCoordinatorSettlement) {
    const Header offer = begin();
    ASSERT_EQ(requests.size(), 1U);
    writeFinalDataWithoutSettling(offer);
    input(jack1, PDN_A,
          {Message::CONFIRM, offer.join, offer.transaction, DeskTransaction::DELIVERY_SIZE});
    input(jack1, PDN_A, {Message::LEAVE, offer.join, 0, 0});
    manager->sync();
    rdc.sync(&device);
    EXPECT_EQ(view.screen, RegistrationScreen::RESULT);
    EXPECT_EQ(view.outcome, RegistrationOutcome::REGISTERED);
}

TEST_F(FdnRegistrationTests, FirmwareTickReportsWithdrawalAfterFinalDataAsUnconfirmed) {
    const Header offer = begin();
    ASSERT_EQ(requests.size(), 1U);
    writeFinalDataWithoutSettling(offer);
    input(jack1, PDN_A, {Message::LEAVE, offer.join, 0, 0});
    manager->sync();
    rdc.sync(&device);
    EXPECT_EQ(view.screen, RegistrationScreen::RESULT);
    EXPECT_EQ(view.outcome, RegistrationOutcome::PDN_LEFT_UNCONFIRMED);
}

TEST_F(FdnRegistrationTests, ConfirmBeforeReplacementKeepsTheCompletedTransaction) {
    const Header offer = begin();
    ASSERT_EQ(requests.size(), 1U);
    writeFinalDataWithoutSettling(offer);
    input(jack1, PDN_A,
          {Message::CONFIRM, offer.join, offer.transaction, DeskTransaction::DELIVERY_SIZE});
    hello(jack1, PDN_B);
    manager->sync();
    EXPECT_EQ(view.outcome, RegistrationOutcome::REGISTERED);
}

TEST_F(FdnRegistrationTests, ConfirmAfterReplacementCannotCompleteOldTransaction) {
    const Header offer = begin();
    ASSERT_EQ(requests.size(), 1U);
    writeFinalDataWithoutSettling(offer);
    hello(jack1, PDN_B);
    input(jack1, PDN_A,
          {Message::CONFIRM, offer.join, offer.transaction, DeskTransaction::DELIVERY_SIZE});
    manager->sync();
    EXPECT_EQ(view.outcome, RegistrationOutcome::PDN_LEFT_UNCONFIRMED);
}

TEST_F(FdnRegistrationTests, ConfirmAtTheSharedDeadlineIsTooLate) {
    const Header offer = begin();
    ASSERT_EQ(requests.size(), 1U);
    writeFinalDataWithoutSettling(offer);
    for (unsigned long elapsed = 0; elapsed < DeskTransaction::DELIVERY_TIMEOUT_MS; elapsed += 20) {
        clock.advance(20);
        hello(jack1, PDN_A);
    }
    input(jack1, PDN_A,
          {Message::CONFIRM, offer.join, offer.transaction, DeskTransaction::DELIVERY_SIZE});
    manager->sync();
    EXPECT_EQ(view.outcome, RegistrationOutcome::NOT_CONFIRMED);
}

TEST_F(FdnRegistrationTests, ChunkedResponseIsBoundedBeforeAppend) {
    begin();
    ASSERT_EQ(requests.size(), 1U);
    HttpRequest& request = requests.front();
    const std::string chunk(2048, 'a');
    request.appendResponseData(chunk.data(), chunk.size());
    EXPECT_FALSE(request.responseTooLarge);
    request.appendResponseData(chunk.data(), chunk.size());
    EXPECT_FALSE(request.responseTooLarge);
    request.appendResponseData(chunk.data(), 1);
    EXPECT_TRUE(request.responseTooLarge);
    EXPECT_EQ(request.responseData.size(), 4096U);
}

class FdnRegistrationOverflowTests : public FdnRegistrationTests,
                                     public testing::WithParamInterface<int> {};

TEST_P(FdnRegistrationOverflowTests, OnlyAnOversizedParsed404ShowsSeeDesk) {
    begin();
    ASSERT_EQ(requests.size(), 1U);
    HttpRequest& request = requests.front();
    const std::string validPrefix = encodeTestPlayerWithKey(RECORD_KEY_SIZE);
    request.appendResponseData(validPrefix.data(), validPrefix.size());
    const std::string excess(request.maxResponseBytes, 'a');
    request.appendResponseData(excess.data(), excess.size());
    ASSERT_TRUE(request.responseTooLarge);
    EXPECT_EQ(request.responseData, validPrefix);

    const int status = GetParam();
    request.onError(httpResponseOverflow(status));
    step();
    EXPECT_EQ(view.screen, RegistrationScreen::RESULT);
    if (status == 404) {
        EXPECT_EQ(view.outcome, RegistrationOutcome::NO_PLAYER);
        const RegistrationScreenLines lines = getRegistrationScreenLines(view);
        EXPECT_STREQ(lines.top, "SEE DESK");
        EXPECT_STREQ(lines.bottom, "JACK 1");
    } else {
        EXPECT_EQ(view.outcome, RegistrationOutcome::LOOKUP_FAILED);
    }
}

INSTANTIATE_TEST_SUITE_P(FdnRegistrationStatus, FdnRegistrationOverflowTests,
                         testing::Values(404, 200, 503, -1));

TEST_F(FdnRegistrationTests, TimeoutWithoutStatusIsNotAnUnlinkedBand) {
    begin();
    ASSERT_EQ(requests.size(), 1U);
    requests.front().onError({WirelessError::TIMEOUT, "Request timed out"});
    step();
    EXPECT_EQ(view.outcome, RegistrationOutcome::LOOKUP_FAILED);
}

TEST(FdnRegistration, ScreenUsesTheActualJackLabel) {
    RegistrationView view;
    view.screen = RegistrationScreen::TAP_BAND;
    view.jack = SerialIdentifier::INPUT_JACK_SECONDARY;
    EXPECT_STREQ(getRegistrationScreenLines(view).bottom, "JACK 2");
}

TEST(FdnRegistration, ProvisionCodecEncodesTheRegistrationFields) {
    Player player;
    Team team;
    team.id = makeTestUuid(TEST_PLAYER_ID);
    strcpy(team.name, "Hunter");
    std::vector<Affiliation> affiliations(4);
    affiliations[2].affiliationId.bytes[0] = 13;
    player.applyRegistrationProfile(makeTestUuid(TEST_PLAYER_ID), "Ada", team, affiliations);
    const PlayerProvisionPacket packet = PlayerProvisionCodec::encode(player);
    EXPECT_STREQ(packet.playerName, "Ada");
    EXPECT_STREQ(packet.teamName, "Hunter");
    ASSERT_EQ(packet.affiliationCount, PlayerLimits::MAX_AFFILIATIONS);
    EXPECT_EQ(packet.affiliations[2].affiliationId[0], 13);
}
