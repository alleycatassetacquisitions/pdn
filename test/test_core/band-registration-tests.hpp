#pragma once

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "apps/player-fetch/player-fetch.hpp"
#include "connect-state-callback-tests.hpp"
#include "fdn-registration-tests.hpp"
#include "game/game-session.hpp"

#include <array>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

// ============================================
// PDN band registration, against a real FDN
// ============================================
//
// A PDN and an FDN, each a real coordinator over a mocked radio, the PDN's
// output jack cabled to the FDN's primary input jack: each radio delivers to
// the other and each jack carries the other's bytes. The PDN runs the
// registration app over a game session, as it boots; the FDN runs its
// registration manager with a fake band reader. A test can also forge what an
// FDN or another device would send the PDN.

class BandRegistrationTests : public testing::Test {
public:
    /** A PDN whose coordinator is the fixture's real one. */
    class PdnDevice : public MockDevice {
    public:
        /** @return the fixture's PDN coordinator. */
        RemoteDeviceCoordinator* getRemoteDeviceCoordinator() override { return rdc; }
        RemoteDeviceCoordinator* rdc = nullptr;
    };

    /** One device's radio: what it sent, what waits to be delivered, its handlers. */
    struct Radio {
        struct Frame {
            PktType type;
            std::array<uint8_t, 6> to;
            std::vector<uint8_t> data;
        };
        uint8_t* mac = nullptr;
        std::vector<Frame> sent;
        std::vector<Frame> outbox;
        std::map<PktType, std::pair<PeerCommsInterface::PacketCallback, void*>> handlers;
        std::map<PktType, std::pair<PeerCommsInterface::SendStatusCallback, void*>> statusHandlers;
    };

    /** Brings both coordinators up, builds the FDN manager and boots the PDN's registration app. */
    void SetUp() override {
        // A 10 s wait is hundreds of ticks of uninteresting radio calls; the
        // warnings for them run to megabytes and stall the test runner.
        savedGmockVerbose = GMOCK_FLAG_GET(verbose);
        GMOCK_FLAG_SET(verbose, "error");
        clock.setTime(1000);
        SimpleTimer::setPlatformClock(&clock);
        wireRadio(pdn, pdnRadio, pdnMac);
        wireRadio(fdn, fdnRadio, fdnMac);
        ON_CALL(*fdn.mockHttpClient, queueRequest(_))
        .WillByDefault(testing::Invoke([this](HttpRequest&& request) {
            requests.push_back(std::move(request));
            return true;
        }));
        MockDisplay* display = pdn.mockDisplay;
        ON_CALL(*display, invalidateScreen()).WillByDefault(testing::Invoke([this, display]() {
            screen.clear();
            return display;
        }));
        ON_CALL(*display, drawText(_, _, _))
        .WillByDefault(testing::Invoke([this, display](const char* text, int, int) {
            screen.emplace_back(text);
            return display;
        }));
        ON_CALL(*display, setGlyphMode(_)).WillByDefault(Return(display));
        ON_CALL(*display, drawButton(_, _, _)).WillByDefault(Return(display));
        ON_CALL(*display, renderGlyph(_, _, _)).WillByDefault(Return(display));
        ON_CALL(*display, drawImage(_)).WillByDefault(Return(display));
        ON_CALL(*pdn.mockPrimaryButton, setButtonPress(_, _, ButtonInteraction::LONG_PRESS))
        .WillByDefault(
        testing::Invoke([this](parameterizedCallbackFunction fn, void* ctx, ButtonInteraction) {
            primaryHold = fn;
            primaryHoldContext = ctx;
        }));
        ON_CALL(*pdn.mockSecondaryButton, setButtonPress(_, _, _))
        .WillByDefault(
        testing::Invoke([this](parameterizedCallbackFunction fn, void* ctx, ButtonInteraction) {
            secondaryPress = fn;
            secondaryCtx = ctx;
        }));

        pdn.serialManager->setOutputJack(&pdnOut);
        pdn.serialManager->setInputJack(&pdnIn);
        fdn.serialManager->setInputJack(&fdnIn);
        fdn.serialManager->setSecondaryInputJack(&fdnIn2);
        for (RemoteDeviceCoordinator* rdc : {&pdnRdc, &fdnRdc})
            rdc->setExternalConnectivityTask(true);
        pdnRdc.initialize(pdn.wirelessManager, pdn.serialManager, &pdn);
        fdnRdc.initialize(fdn.wirelessManager, fdn.serialManager, &fdn);
        pdn.rdc = &pdnRdc;

        manager = new FdnProvisioningManager(fdn.wirelessManager, &fdnRdc, &reader);
        manager->setOnViewChanged([this](const RegistrationView& changed) {
            fdnView = changed;
            if (changed.screen == RegistrationScreen::RESULT &&
                changed.outcome == RegistrationOutcome::REGISTERED &&
                (!playerProvider.hasPlayer() || !playerProvider.getRecordKey()->isHeld())) {
                fdnWelcomedBeforeTheConfirm = true;
            }
        });
        manager->setRegistrationScreenShown(true);
        session = new GameSession(playerProvider.getPlayer(), &pdn, nullptr);
        bandRegistration = new BandRegistration(&pdnRdc, &playerProvider);
        app = new PlayerFetchApp(nullptr, &playerProvider, bandRegistration, &pdnRdc, false);
        AppConfig apps;
        apps[StateId(PLAYER_FETCH_APP_ID)] = app;
        pdn.loadAppConfig(apps, StateId(PLAYER_FETCH_APP_ID));
        ASSERT_EQ(pdnState(), PlayerFetchStateId::PIN_ENTRY);
        ASSERT_NE(primaryHold, nullptr);
        primaryHold(primaryHoldContext);
        pdn.loop();
        ASSERT_EQ(pdnState(), PlayerFetchStateId::AWAIT_BAND);
    }

    /** Dismounts the app, then frees what borrows the coordinators. */
    void TearDown() override {
        pdn.loadAppConfig(AppConfig(), StateId(-1));
        delete app;
        delete bandRegistration;
        delete session;
        delete manager;
        SimpleTimer::setPlatformClock(nullptr);
        GMOCK_FLAG_SET(verbose, savedGmockVerbose);
    }

    /** Records @p device's sends and handlers in @p radio. */
    static void wireRadio(MockDevice& device, Radio& radio, uint8_t* mac) {
        radio.mac = mac;
        wireRadioDefaults(device, mac);
        Radio* target = &radio;
        ON_CALL(*device.mockPeerComms, sendData(_, _, _, _))
        .WillByDefault(
        testing::Invoke([target](const uint8_t* to, PktType type, const uint8_t* data, size_t len) {
            Radio::Frame frame{type, {}, std::vector<uint8_t>(data, data + len)};
            memcpy(frame.to.data(), to, 6);
            target->sent.push_back(frame);
            target->outbox.push_back(frame);
            return 1;
        }));
        ON_CALL(*device.mockPeerComms, setPacketHandler(_, _, _))
        .WillByDefault(testing::Invoke(
        [target](PktType type, PeerCommsInterface::PacketCallback callback, void* ctx) {
            target->handlers[type] = {std::move(callback), ctx};
        }));
        ON_CALL(*device.mockPeerComms, clearPacketHandler(_))
        .WillByDefault(testing::Invoke([target](PktType type) { target->handlers.erase(type); }));
        ON_CALL(*device.mockPeerComms, setSendStatusHandler(_, _, _))
        .WillByDefault(testing::Invoke(
        [target](PktType type, PeerCommsInterface::SendStatusCallback callback, void* ctx) {
            target->statusHandlers[type] = {std::move(callback), ctx};
        }));
    }

    /** Hands @p from's queued frames for @p to's MAC, or broadcast, to @p to; all are delivered. */
    static void deliver(Radio& from, Radio& to) {
        std::vector<Radio::Frame> frames;
        frames.swap(from.outbox);
        for (const Radio::Frame& frame : frames) {
            const bool forTo = memcmp(frame.to.data(), to.mac, 6) == 0 ||
                               memcmp(frame.to.data(), MockDevice::BROADCAST_MAC, 6) == 0;
            if (forTo) receive(to, from.mac, frame.type, frame.data);
            const auto status = from.statusHandlers.find(frame.type);
            if (status != from.statusHandlers.end() && status->second.first) {
                const std::pair<PeerCommsInterface::SendStatusCallback, void*> slot =
                status->second;
                slot.first(frame.to.data(), frame.data.data(), frame.data.size(), true,
                           slot.second);
            }
        }
    }

    /** One frame of @p type from @p fromMac arriving at @p radio. */
    static void receive(Radio& radio, const uint8_t* fromMac, PktType type,
                        const std::vector<uint8_t>& data) {
        // Copied: a handler may clear its own slot while it runs.
        const auto handler = radio.handlers.find(type);
        if (handler == radio.handlers.end() || !handler->second.first) return;
        const std::pair<PeerCommsInterface::PacketCallback, void*> slot = handler->second;
        slot.first(fromMac, data.data(), data.size(), slot.second);
    }

    /** One tick of @p ms: HELLOs over the cables, the radios, every sync and the PDN's loop. */
    void step(unsigned long ms = 20) {
        clock.advance(ms);
        pdnRdc.emitHello();
        fdnRdc.emitHello();
        if (fdnCabled) {
            if (dropFirstJoin)
                relayPdnWithoutFirstJoin();
            else
                pumpCable(pdnOut, fdnIn);
            if (holdFinalChunk) {
                relayWithoutFinalChunk();
            } else {
                pumpCable(fdnIn, pdnOut);
            }
        } else {
            pdnOut.clearOutput();
            fdnIn.clearOutput();
        }
        pdnIn.clearOutput();
        if (forgedPeer.has_value()) deliverFrame(pdnIn, hello(forgedPeer->data(), forgedType));
        deliver(pdnRadio, fdnRadio);
        deliver(fdnRadio, pdnRadio);
        pdnRdc.sync(&pdn);
        fdnRdc.sync(&fdn);
        manager->sync();
        manager->markViewDisplayed(fdnView);
        pdn.loop();
    }

    /** Models the peer that receives the first JOIN before entering Connected. */
    void relayPdnWithoutFirstJoin() {
        SerialFrameParser parser;
        parser.setHelloFrameHandler(
        [this](const HelloPayload& frame) { deliverFrame(fdnIn, encodeFramed(frame)); });
        parser.setApplicationFrameHandler(
        [this](const ApplicationFrameHeader& frame, const uint8_t* bytes) {
            DeskTransaction::Header header{};
            if (DeskTransaction::read(bytes, frame.length, header) &&
                header.message == DeskTransaction::Message::JOIN && dropFirstJoin) {
                dropFirstJoin = false;
                return;
            }
            deliverFrame(
            fdnIn, applicationFrameBytes(frame.kind, frame.source, {bytes, bytes + frame.length}));
        });
        const std::string waiting = pdnOut.getOutput();
        pdnOut.clearOutput();
        parser.feed(reinterpret_cast<const uint8_t*>(waiting.data()), waiting.size());
    }

    /** Keeps HELLO live while staging the exact last key/profile chunk for late delivery. */
    void relayWithoutFinalChunk() {
        SerialFrameParser parser;
        parser.setHelloFrameHandler(
        [this](const HelloPayload& helloFrame) { deliverFrame(pdnOut, encodeFramed(helloFrame)); });
        parser.setApplicationFrameHandler(
        [this](const ApplicationFrameHeader& frame, const uint8_t* bytes) {
            DeskTransaction::Header header{};
            std::vector<uint8_t> wire = applicationFrameBytes(
            frame.kind, frame.source, std::vector<uint8_t>(bytes, bytes + frame.length));
            if (DeskTransaction::read(bytes, frame.length, header)) {
                if (header.message == DeskTransaction::Message::READY) {
                    transferStartedAt = clock.milliseconds();
                } else if (header.message == DeskTransaction::Message::DATA &&
                           header.offset + frame.length - sizeof(header) ==
                           DeskTransaction::DELIVERY_SIZE) {
                    finalChunk = std::move(wire);
                    return;
                } else if (header.message == DeskTransaction::Message::FAILED) {
                    // Deliver the late data to the PDN before any FDN failure notice.
                    return;
                }
            }
            deliverFrame(pdnOut, wire);
        });
        const std::string pending = fdnIn.getOutput();
        fdnIn.clearOutput();
        parser.feed(reinterpret_cast<const uint8_t*>(pending.data()), pending.size());
    }

    /** Steps through @p ms. */
    void advance(unsigned long ms) {
        for (unsigned long elapsed = 0; elapsed < ms; elapsed += 20)
            step();
    }

    /** Unplugs the FDN and waits out the silent-link window. */
    void unplugFdn() {
        fdnCabled = false;
        advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 40);
    }

    /** Cables a device of @p type with radio MAC @p mac to the PDN's input jack, Connected. */
    void cableForgedPeer(const uint8_t* mac, DeviceType type) {
        forgedPeer.emplace();
        memcpy(forgedPeer->data(), mac, 6);
        forgedType = type;
        step();
        if (type == DeviceType::FDN) {
            FdnConnectionContext context{};
            context.seqId = ++forgedSeqId;
            receive(pdnRadio, mac, PktType::kFdnConnectionContext, bytesOf(context));
        } else {
            PdnConnectionContext context{};
            context.seqId = ++forgedSeqId;
            receive(pdnRadio, mac, PktType::kPdnConnectionContext, bytesOf(context));
        }
        advance(100);
    }

    /** A HELLO from @p mac as a device of @p type. */
    static std::vector<uint8_t> hello(const uint8_t* mac, DeviceType type) {
        HelloPayload payload{};
        memcpy(payload.source, mac, 6);
        payload.deviceType = static_cast<uint8_t>(type);
        return encodeFramed(payload);
    }

    /** The bytes of a packed wire struct. */
    template <class P> static std::vector<uint8_t> bytesOf(const P& packet) {
        const uint8_t* raw = reinterpret_cast<const uint8_t*>(&packet);
        return std::vector<uint8_t>(raw, raw + sizeof(P));
    }

    /** Injects a cable desk frame without giving the test direct access to state. */
    void injectDesk(DeskTransaction::Header header, size_t count) {
        std::vector<uint8_t> bytes = bytesOf(header);
        bytes.resize(bytes.size() + count, 0x77);
        deliverFrame(
        pdnOut, applicationFrameBytes(static_cast<uint8_t>(ApplicationFrameKind::DESK_TRANSACTION),
                                      fdnMac, bytes));
    }

    /** Taps a band at the FDN and answers its lookup with @p body. */
    void tapAndAnswer(const std::string& body) {
        reader.tapBand({0x04, 0xA2, 0x1B, 0x9C});
        advance(100);
        ASSERT_EQ(requests.size(), 1u);
        requests[0].onSuccess(body);
        advance(100);
    }

    /** @return the PDN state now mounted. */
    int pdnState() { return pdn.getActiveApp()->getCurrentState()->getStateId(); }

    /** @return true when the PDN screen drawn last holds @p text. */
    bool shows(const char* text) const {
        for (const std::string& line : screen) {
            if (line == text) return true;
        }
        return false;
    }

    /** @return the `registered` byte of the last context the PDN sent the FDN; -1 if none. */
    int lastRegisteredSentToFdn() const {
        int registered = -1;
        for (const Radio::Frame& frame : pdnRadio.sent) {
            if (frame.type != PktType::kPdnConnectionContext || memcmp(frame.to.data(), fdnMac, 6))
                continue;
            PdnConnectionContext context{};
            memcpy(&context, frame.data.data(), sizeof(context));
            registered = context.player.registered;
        }
        return registered;
    }

    /** @return true while the PDN holds a record key of bytes @p fill. */
    bool holdsKeyOf(uint8_t fill) {
        const RecordKey* key = playerProvider.getRecordKey();
        if (!key->isHeld()) return false;
        for (size_t i = 0; i < RECORD_KEY_SIZE; ++i) {
            if (key->getBytes()[i] != fill) return false;
        }
        return true;
    }

    // What the mocks' actions write into comes first, so it outlives them.
    Radio pdnRadio;
    Radio fdnRadio;
    std::vector<HttpRequest> requests;
    std::vector<std::string> screen;
    parameterizedCallbackFunction primaryHold = nullptr;
    void* primaryHoldContext = nullptr;
    parameterizedCallbackFunction secondaryPress = nullptr;
    void* secondaryCtx = nullptr;
    FakePlatformClock clock;
    PlayerProvider playerProvider;
    PdnDevice pdn;
    FdnRegistrationTests::FdnDevice fdn;
    uint8_t pdnMac[6] = {0x22, 0x02, 0x03, 0x04, 0x05, 0x06};
    uint8_t fdnMac[6] = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60};
    NativeSerialDriver pdnOut{"pdn-out"};
    NativeSerialDriver pdnIn{"pdn-in"};
    NativeSerialDriver fdnIn{"fdn-in"};
    NativeSerialDriver fdnIn2{"fdn-in-2"};
    // After the devices and jacks: their destructors unhook both.
    RemoteDeviceCoordinator pdnRdc;
    RemoteDeviceCoordinator fdnRdc;
    FakeBandReader reader;
    FdnProvisioningManager* manager = nullptr;
    GameSession* session = nullptr;
    BandRegistration* bandRegistration = nullptr;
    PlayerFetchApp* app = nullptr;
    RegistrationView fdnView;
    // A matching desk acknowledgment cannot precede local profile/key commit.
    bool fdnWelcomedBeforeTheConfirm = false;
    bool fdnCabled = true;
    bool holdFinalChunk = false;
    bool dropFirstJoin = false;
    unsigned long transferStartedAt = 0;
    std::vector<uint8_t> finalChunk;
    std::optional<std::array<uint8_t, 6>> forgedPeer;
    DeviceType forgedType = DeviceType::PDN;
    uint8_t forgedSeqId = 0;
    std::string savedGmockVerbose;
};

TEST_F(BandRegistrationTests, EarlyDroppedJoinRetriesAndNormalExitReleasesTurn) {
    dropFirstJoin = true;
    for (int tick = 0; dropFirstJoin && tick < 20; ++tick)
        step();
    ASSERT_FALSE(dropFirstJoin);
    EXPECT_EQ(fdnView.screen, RegistrationScreen::NONE);
    advance(320);
    ASSERT_EQ(fdnView.screen, RegistrationScreen::TAP_BAND);
    ASSERT_NE(secondaryPress, nullptr);
    secondaryPress(secondaryCtx);
    advance(300);
    EXPECT_EQ(pdnState(), PlayerFetchStateId::PIN_ENTRY);
    EXPECT_EQ(fdnView.screen, RegistrationScreen::NONE);
}

TEST_F(BandRegistrationTests, ImmediateExitRevokesJoinBeforeItReachesTheWire) {
    for (int tick = 0; pdnRdc.getJackSession(SerialIdentifier::OUTPUT_JACK) == 0 && tick < 20;
         ++tick)
        step();
    ASSERT_NE(pdnRdc.getJackSession(SerialIdentifier::OUTPUT_JACK), 0U);
    ASSERT_EQ(fdnView.screen, RegistrationScreen::NONE);
    ASSERT_NE(secondaryPress, nullptr);
    secondaryPress(secondaryCtx);
    pdn.loop();
    for (int tick = 0; tick < 20; ++tick) {
        step();
        EXPECT_EQ(fdnView.screen, RegistrationScreen::NONE);
    }
    EXPECT_EQ(pdnState(), PlayerFetchStateId::PIN_ENTRY);
    reader.tapBand({4, 0xA2, 0x1B, 0x9C});
    EXPECT_TRUE(requests.empty());
}

TEST_F(BandRegistrationTests, NamelessProfileAndKeyCommitBeforeDeskConfirmation) {
    advance(240);
    ASSERT_TRUE(shows("Tap band"));
    reader.tapBand({4, 0xA2, 0x1B, 0x9C});
    advance(160);
    ASSERT_EQ(requests.size(), 1U);
    std::string body = encodeTestPlayer(uuidWireBytes(TEST_PLAYER_ID), "");
    appendTestBytesField(body, alleycat_device_DevicePlayerResponse_record_key_tag,
                         std::string(RECORD_KEY_SIZE, static_cast<char>(0xA5)));
    requests[0].onSuccess(body);
    advance(2200);
    ASSERT_EQ(pdnState(), PlayerFetchStateId::WELCOME);
    EXPECT_TRUE(holdsKeyOf(0xA5));
    EXPECT_STREQ(playerProvider.getPlayer()->getServerPlayerName(), "");
    EXPECT_EQ(playerProvider.getPlayer()->getServerPlayerId(), makeTestUuid(TEST_PLAYER_ID));
    EXPECT_EQ(fdnView.outcome, RegistrationOutcome::REGISTERED);
    EXPECT_FALSE(fdnWelcomedBeforeTheConfirm);
}

TEST_F(BandRegistrationTests, OldAndWrongTransactionPiecesDoNotSurviveReplug) {
    advance(240);
    tapAndAnswer(encodeTestPlayerWithKey(RECORD_KEY_SIZE));
    ASSERT_EQ(pdnState(), PlayerFetchStateId::FETCH_USER);
    injectDesk({DeskTransaction::Message::DATA, 1, 999, 0}, DeskTransaction::CHUNK_SIZE);
    step();
    EXPECT_FALSE(playerProvider.hasPlayer());
    unplugFdn();
    fdnCabled = true;
    advance(FETCH_FAILURE_PAGE_TIMEOUT_MS + 200);
    ASSERT_EQ(pdnState(), PlayerFetchStateId::AWAIT_BAND);
    injectDesk({DeskTransaction::Message::DATA, 1, 1, 0}, DeskTransaction::CHUNK_SIZE);
    advance(120);
    EXPECT_FALSE(playerProvider.hasPlayer());
    EXPECT_FALSE(playerProvider.getRecordKey()->isHeld());
}

TEST_F(BandRegistrationTests, LateChunkCannotCommitEvenBeforeExpiryTick) {
    holdFinalChunk = true;
    advance(240);
    tapAndAnswer(encodeTestPlayerWithKey(RECORD_KEY_SIZE));
    for (int i = 0; i < 100 && finalChunk.empty(); ++i)
        step();
    ASSERT_FALSE(finalChunk.empty());
    ASSERT_EQ(pdnState(), PlayerFetchStateId::FETCH_USER);
    const unsigned long end = transferStartedAt + DeskTransaction::DELIVERY_TIMEOUT_MS;
    while (clock.milliseconds() + 20 <= end)
        step();
    ASSERT_EQ(pdnState(), PlayerFetchStateId::FETCH_USER);
    deliverFrame(pdnOut, finalChunk);
    step();
    EXPECT_FALSE(playerProvider.hasPlayer());
    EXPECT_FALSE(playerProvider.getRecordKey()->isHeld());
    EXPECT_TRUE(shows("Unable to"));
}

TEST_F(BandRegistrationTests, KeylessLookupReturnsToOptInWithoutProfile) {
    advance(240);
    tapAndAnswer(encodeTestPlayerWithKey(0));
    EXPECT_EQ(pdnState(), PlayerFetchStateId::FETCH_USER);
    EXPECT_TRUE(shows("Unable to"));
    advance(FETCH_FAILURE_PAGE_TIMEOUT_MS + 200);
    EXPECT_EQ(pdnState(), PlayerFetchStateId::AWAIT_BAND);
    EXPECT_FALSE(playerProvider.hasPlayer());
    EXPECT_FALSE(playerProvider.getRecordKey()->isHeld());
}

inline void bandRegistrationDemoHoldLeadsToChooseTeamThenWelcome(BandRegistrationTests* suite) {
    suite->advance(PLAYER_FETCH_DEMO_HOLD_MS);
    ON_CALL(*suite->pdn.mockPrimaryButton, longPressedMillis())
    .WillByDefault(Return(PLAYER_FETCH_DEMO_HOLD_MS - 1));
    suite->step();
    EXPECT_EQ(suite->pdnState(), PlayerFetchStateId::AWAIT_BAND);
    ON_CALL(*suite->pdn.mockPrimaryButton, longPressedMillis())
    .WillByDefault(Return(PLAYER_FETCH_DEMO_HOLD_MS));
    suite->step();
    ASSERT_EQ(suite->pdnState(), PlayerFetchStateId::CHOOSE_TEAM);
    ON_CALL(*suite->pdn.mockPrimaryButton, longPressedMillis()).WillByDefault(Return(0));

    suite->injectDesk({DeskTransaction::Message::DATA, 1, 1, 0}, DeskTransaction::CHUNK_SIZE);
    suite->step();
    EXPECT_FALSE(suite->playerProvider.getRecordKey()->isHeld());

    ASSERT_NE(suite->secondaryPress, nullptr);
    suite->secondaryPress(suite->secondaryCtx);
    suite->step();
    EXPECT_EQ(suite->pdnState(), PlayerFetchStateId::WELCOME);
    EXPECT_STREQ(suite->playerProvider.getPlayer()->getServerPlayerName(), "Demo");
    EXPECT_TRUE(suite->playerProvider.getPlayer()->getServerPlayerId().isZero());
    EXPECT_EQ(suite->lastRegisteredSentToFdn(), 1);
    suite->advance(200);
    EXPECT_EQ(suite->fdnView.screen, RegistrationScreen::NONE);
}
