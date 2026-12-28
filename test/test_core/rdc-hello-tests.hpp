#pragma once

#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include "device-mock.hpp"
#include "utility-tests.hpp"
#include "device/remote-device-coordinator.hpp"
#include "device/serial-frame-parser.hpp"
#include "device/drivers/native/native-serial-driver.hpp"
#include "protocol-constants.hpp"

#include <cstring>
#include <limits>
#include <vector>

using ::testing::_;
using ::testing::Return;

// ============================================
// RDC per-jack HELLO connectivity (#155)
// ============================================
//
// Drives HELLO through the real production feed path: RDC wires the jack byte
// callback, bytes are pushed into the native driver's RX and drained by exec()
// into the SerialFrameParser. Single-threaded via setExternalConnectivityTask —
// the test calls emitHello()/sync() itself instead of the FreeRTOS task.

// Radio mock defaults shared by the fixture and the standalone ring nodes:
// sends and peer-table ops succeed, the device reports `mac` as its own.
inline void wireRadioDefaults(MockDevice& device, uint8_t* mac) {
    ON_CALL(*device.mockPeerComms, sendData(_, _, _, _)).WillByDefault(Return(1));
    ON_CALL(*device.mockPeerComms, getMacAddress()).WillByDefault(Return(mac));
    ON_CALL(*device.mockPeerComms, getPeerCommsState())
    .WillByDefault(Return(PeerCommsState::ENABLED));
}

// One direction of a cable: drains `from`'s emitted bytes into `to`'s RX and
// runs the real exec() pump.
inline void pumpCable(NativeSerialDriver& from, NativeSerialDriver& to) {
    const std::string bytes = from.getOutput();
    from.clearOutput();
    if (bytes.empty()) return;
    to.injectBytes(std::vector<uint8_t>(bytes.begin(), bytes.end()));
    to.exec();
}

// Pushes a frame into a jack's RX and drains it via the real exec() pump.
inline void deliverFrame(NativeSerialDriver& jack, const std::vector<uint8_t>& frame) {
    jack.injectBytes(frame);
    jack.exec();
}

class RDCHelloTests : public testing::Test {
public:
    /**
     * Fake clock, mocked radio, native jacks swapped in, RDC in HELLO mode with
     * the emit task externalized so the test drives it single-threaded.
     */
    void SetUp() override {
        fakeClock = new FakePlatformClock();
        SimpleTimer::setPlatformClock(fakeClock);
        fakeClock->setTime(1000);

        wireRadioDefaults(device, localMac);

        device.serialManager->setOutputJack(&outJack);
        device.serialManager->setInputJack(&inJack);
        device.serialManager->setSecondaryInputJack(&secondaryJack);

        rdc.setExternalConnectivityTask(true);
        rdc.initialize(device.wirelessManager, device.serialManager, &device);
        rdc.setOnJackChange([this](SerialIdentifier jack, bool connected) {
            if (connected) {
                connectCount++;
                lastConnectJack = jack;
            } else {
                disconnectCount++;
                lastDisconnectJack = jack;
            }
        });
    }

    /** Restores the real platform clock. */
    void TearDown() override {
        SimpleTimer::setPlatformClock(nullptr);
        delete fakeClock;
    }

    /** A HELLO frame from a `type` peer whose source MAC starts with firstByte (rest fixed). */
    std::vector<uint8_t> helloFrame(uint8_t firstByte, DeviceType type = DeviceType::PDN) {
        HelloPayload hello{};
        hello.source[0] = firstByte;
        hello.source[1] = 0x02;
        hello.source[2] = 0x03;
        hello.source[3] = 0x04;
        hello.source[4] = 0x05;
        hello.source[5] = 0x06;
        hello.deviceType = static_cast<uint8_t>(type);
        return encodeFramed(hello);
    }

    /** Pushes a frame into a jack's RX and drains it via the real exec() pump. */
    void deliverHello(NativeSerialDriver& jack, const std::vector<uint8_t>& frame) {
        deliverFrame(jack, frame);
    }

    /**
     * The RDC's owned transport, reached via friendship so a test can inject
     * SEND_SUCCESS (onSendResult) and inbound contexts (deliverIncoming) without a
     * radio. Not part of the production API.
     */
    ReliableTransport* transport() { return rdc.transport; }

    /** Writes `publishedHelloState` directly without updating main-loop chain state. */
    void overridePublishedHelloState(const uint8_t* headMac, bool cut, bool ringClosed) {
        uint64_t snapshot =
        headMac != nullptr ? (MacToUInt64(headMac) & RemoteDeviceCoordinator::HEAD_MAC_MASK) : 0;
        if (cut) snapshot |= RemoteDeviceCoordinator::CUT_BIT;
        if (ringClosed) snapshot |= RemoteDeviceCoordinator::RING_CLOSED_BIT;
        rdc.publishedHelloState.store(snapshot);
    }

    MockDevice device;
    FakePlatformClock* fakeClock = nullptr;
    NativeSerialDriver outJack{"hello-out"};
    NativeSerialDriver inJack{"hello-in"};
    NativeSerialDriver secondaryJack{"hello-sec"};
    // Declared after the jacks so it is destroyed FIRST: the RDC dtor clears the
    // byte callbacks on the jacks, which must still be alive (mirrors production,
    // where the serial drivers outlive the RDC).
    RemoteDeviceCoordinator rdc;
    uint8_t localMac[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};

    int connectCount = 0;
    int disconnectCount = 0;
    SerialIdentifier lastConnectJack = SerialIdentifier::OUTPUT_JACK;
    SerialIdentifier lastDisconnectJack = SerialIdentifier::OUTPUT_JACK;
};

// Drives a jack Idle -> Connecting -> Connected. Each transition commits on a
// sync() tick, and the context exchange only advances a Connecting link.
inline void connectJack(RDCHelloTests* suite, NativeSerialDriver& jack, SerialIdentifier id,
                        const std::vector<uint8_t>& firstHello) {
    suite->deliverHello(jack, firstHello);
    suite->rdc.sync(&suite->device);
    suite->rdc.onContextExchangeComplete(id);
    suite->rdc.sync(&suite->device);
}

// A looped-back own HELLO or an all-zero-source (open-jack) HELLO must not open a
// link: on real hardware the output TX pin bleeds back through the TRS contacts,
// and treating that as a peer would keep a dead cable "alive". A genuine distinct
// peer must still connect, so the guard is not over-broad.
inline void rdcHelloRejectsSelfAndZeroSource(RDCHelloTests* suite) {
    HelloPayload zero{};
    zero.deviceType = static_cast<uint8_t>(DeviceType::PDN);
    suite->deliverHello(suite->outJack, encodeFramed(zero));
    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);

    HelloPayload self{};
    for (int i = 0; i < 6; ++i)
        self.source[i] = suite->localMac[i];
    self.deviceType = static_cast<uint8_t>(DeviceType::PDN);
    suite->deliverHello(suite->outJack, encodeFramed(self));
    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);

    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1));
    suite->rdc.sync(&suite->device);
    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING);
}

TEST_F(RDCHelloTests, cableBounceDoesNotOpenLinkOrHideNextHello) {
    const SerialIdentifier jack = SerialIdentifier::OUTPUT_JACK;
    const std::vector<uint8_t> hello = helloFrame(0xE4);
    deliverHello(outJack, {hello[0], hello[1]});
    rdc.sync(&device);
    ASSERT_EQ(rdc.getHelloLinkState(jack), RemoteDeviceCoordinator::HelloLinkState::IDLE);
    ASSERT_EQ(rdc.getPeerMac(jack), nullptr);

    fakeClock->advance(RemoteDeviceCoordinator::HELLO_CADENCE_MS);
    deliverHello(outJack, hello);
    rdc.sync(&device);
    EXPECT_EQ(rdc.getHelloLinkState(jack), RemoteDeviceCoordinator::HelloLinkState::CONNECTING);
}

inline void rdcHelloWatchdogFiresAcrossClockRollover(RDCHelloTests* suite) {
    // Drive to CONNECTED so only sinceHello() (not contextTimeoutMs) can transition to IDLE.
    suite->fakeClock->setTime(std::numeric_limits<unsigned long>::max() - 10);
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xA1));
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);

    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 11);
    suite->rdc.sync(&suite->device);

    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);
    EXPECT_EQ(suite->rdc.getJackStatus(SerialIdentifier::OUTPUT_JACK), JackStatus::DISCONNECTED);
    EXPECT_EQ(suite->disconnectCount, 1);
}

// (a) A HELLO from a new MAC drives that jack Idle -> Connecting.
inline void rdcHelloNewMacDrivesConnecting(RDCHelloTests* suite) {
    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);

    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1));
    suite->rdc.sync(&suite->device);

    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING);
    EXPECT_EQ(suite->rdc.getJackStatus(SerialIdentifier::OUTPUT_JACK), JackStatus::CONNECTING);
    // A distinct jack is untouched.
    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);
}

// (b) onContextExchangeComplete drives Connecting -> Connected and fires jack-connect.
inline void rdcHelloContextCompleteConnects(RDCHelloTests* suite) {
    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING);

    suite->rdc.onContextExchangeComplete(SerialIdentifier::OUTPUT_JACK);
    suite->rdc.sync(&suite->device);

    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    EXPECT_EQ(suite->rdc.getJackStatus(SerialIdentifier::OUTPUT_JACK), JackStatus::CONNECTED);
    EXPECT_EQ(suite->connectCount, 1);
    EXPECT_EQ(suite->lastConnectJack, SerialIdentifier::OUTPUT_JACK);
    EXPECT_EQ(suite->disconnectCount, 0);
}

// (c) Clock past silent-link with no HELLO drives Connected -> Idle, fires disconnect.
inline void rdcHelloSilentLinkDisconnects(RDCHelloTests* suite) {
    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1));
    suite->rdc.sync(&suite->device);
    suite->rdc.onContextExchangeComplete(SerialIdentifier::OUTPUT_JACK);
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);

    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->rdc.sync(&suite->device);

    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);
    EXPECT_EQ(suite->rdc.getJackStatus(SerialIdentifier::OUTPUT_JACK), JackStatus::DISCONNECTED);
    EXPECT_EQ(suite->disconnectCount, 1);
    EXPECT_EQ(suite->lastDisconnectJack, SerialIdentifier::OUTPUT_JACK);
}

// (d) The emit step produces HELLO frame bytes on both jacks, carrying our MAC.
inline void rdcHelloEmitProducesFramesOnBothJacks(RDCHelloTests* suite) {
    suite->outJack.clearOutput();
    suite->inJack.clearOutput();

    suite->rdc.emitHello();

    for (const std::string& out : {suite->outJack.getOutput(), suite->inJack.getOutput()}) {
        ASSERT_GE(out.size(), static_cast<size_t>(HELLO_PAYLOAD_LEN));
        EXPECT_EQ(static_cast<uint8_t>(out[0]), FRAME_PREAMBLE_0);
        EXPECT_EQ(static_cast<uint8_t>(out[1]), FRAME_PREAMBLE_1);

        // Decode the emitted bytes back through the parser: it must be a valid
        // HELLO carrying this device's MAC and type.
        SerialFrameParser parser;
        int frames = 0;
        HelloPayload got{};
        parser.setHelloFrameHandler([&](const HelloPayload& h) {
            got = h;
            frames++;
        });
        std::vector<uint8_t> bytes(out.begin(), out.end());
        parser.feed(bytes.data(), bytes.size());

        ASSERT_EQ(frames, 1);
        EXPECT_EQ(0, memcmp(got.source, suite->localMac, 6));
        EXPECT_EQ(got.deviceType, static_cast<uint8_t>(DeviceType::PDN));
    }
}

// (e) A new HELLO MAC on EITHER jack sends this device's context (pending entry
// created): every jack initiates its own context on connecting.
inline void rdcHelloEveryJackInitiatesContext(RDCHelloTests* suite) {
    const uint8_t outPeer[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t inPeer[6] = {0xB1, 0x02, 0x03, 0x04, 0x05, 0x06};

    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1));
    suite->deliverHello(suite->inJack, suite->helloFrame(0xB1));
    suite->rdc.sync(&suite->device);

    EXPECT_TRUE(suite->rdc.isContextSendPending(outPeer));
    EXPECT_TRUE(suite->rdc.isContextSendPending(inPeer));
    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING);
}

// A PdnConnectionContext carrying the given chainRole + userId, serialized to its
// wire bytes for deliverIncoming.
inline std::vector<uint8_t> pdnContextBytes(uint8_t chainRole, uint16_t userId, uint8_t seqId,
                                            uint8_t gameRole = 0) {
    PdnConnectionContext ctx{};
    ctx.seqId = seqId;
    ctx.chainRole = chainRole;
    ctx.player.userId = userId;
    ctx.player.gameRole = gameRole;
    std::vector<uint8_t> bytes(sizeof(ctx));
    memcpy(bytes.data(), &ctx, sizeof(ctx));
    return bytes;
}

// (a)+(b) A new OUT-jack HELLO MAC sends context (pending), and the #152
// SEND_SUCCESS onSendResult clears that pending entry.
inline void rdcContextSendClearedBySendSuccess(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};

    // Capture the exact bytes handed to the radio so the echoed seqId can be
    // fed back through onSendResult, exactly as the driver's send callback does.
    std::vector<uint8_t> sentPayload;
    ON_CALL(*suite->device.mockPeerComms, sendData(_, PktType::PDN_CONNECTION_CONTEXT, _, _))
    .WillByDefault(testing::DoAll(
    testing::Invoke([&sentPayload](const uint8_t*, PktType, const uint8_t* data, size_t len) {
        sentPayload.assign(data, data + len);
    }),
    Return(1)));

    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1));
    suite->rdc.sync(&suite->device);  // drive Idle->Connecting; fires onContextRequest
    ASSERT_TRUE(suite->rdc.isContextSendPending(peer));
    ASSERT_EQ(sentPayload.size(), sizeof(PdnConnectionContext));

    suite->transport()->onSendResult(PktType::PDN_CONNECTION_CONTEXT, peer, sentPayload.data(),
                                     sentPayload.size(), true);

    EXPECT_FALSE(suite->rdc.isContextSendPending(peer));
}

// (c) Receiving a peer's context registers it, records chainRole, fires the
// opaque profile callback with the matched jack, and drives that jack
// CONNECTING -> CONNECTED.
inline void rdcContextReceiveConnectsJack(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};

    SerialIdentifier cbJack = SerialIdentifier::INPUT_JACK;
    DeviceType cbType = DeviceType::UNKNOWN;
    uint16_t cbUserId = 0;
    int cbCount = 0;
    suite->rdc.setOnContextReceived(
    [&](SerialIdentifier jack, DeviceType type, const uint8_t* profile, size_t len) {
        cbCount++;
        cbJack = jack;
        cbType = type;
        ASSERT_EQ(len, sizeof(PlayerProfile));
        PlayerProfile p{};
        memcpy(&p, profile, len);
        cbUserId = p.userId;
    });

    // The OUT jack must already know the peer MAC (from its HELLO) for the
    // received context to match a jack.
    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1));
    suite->rdc.sync(&suite->device);  // drive Idle->Connecting; fires onContextRequest
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING);

    std::vector<uint8_t> ctx = pdnContextBytes(/*chainRole=*/2, /*userId=*/4242, /*seqId=*/9);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, ctx.data(),
                                        ctx.size());
    suite->rdc.sync(&suite->device);  // commit Connecting->Connected

    EXPECT_EQ(cbCount, 1);
    EXPECT_EQ(cbJack, SerialIdentifier::OUTPUT_JACK);
    EXPECT_EQ(cbType, DeviceType::PDN);
    EXPECT_EQ(cbUserId, 4242);
    EXPECT_EQ(suite->rdc.getPeerChainRole(SerialIdentifier::OUTPUT_JACK), 2);
    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    EXPECT_EQ(suite->connectCount, 1);
    EXPECT_EQ(suite->lastConnectJack, SerialIdentifier::OUTPUT_JACK);
}

// (f) Every jack initiates: a HELLO on the INPUT jack sends our context just like
// the OUT jack does, and receiving the peer's context completes that jack. No
// reply step, so two devices whose jacks face each other can't ping-pong.
inline void rdcContextInputJackInitiates(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xB1, 0x02, 0x03, 0x04, 0x05, 0x06};

    ON_CALL(*suite->device.mockPeerComms, sendData(_, _, _, _)).WillByDefault(Return(1));

    // Peer arrives on the INPUT jack; the jack initiates its own context on connecting.
    suite->deliverHello(suite->inJack, suite->helloFrame(0xB1));
    suite->rdc.sync(&suite->device);  // drive Idle->Connecting; input jack initiates
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING);
    ASSERT_TRUE(suite->rdc.isContextSendPending(peer));

    // Receiving the peer's context completes the input jack; nothing is sent back.
    std::vector<uint8_t> ctx = pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/3);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, ctx.data(),
                                        ctx.size());
    suite->rdc.sync(&suite->device);  // commit Connecting->Connected

    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
}

// A 2-node ring cables the same peer to BOTH jacks. One received context must
// complete BOTH links; if the un-matched one is left CONNECTING it silent-links to
// IDLE and opens the ring.
inline void rdcContextCompletesBothJacksForSamePeer(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xB1, 0x02, 0x03, 0x04, 0x05, 0x06};

    ON_CALL(*suite->device.mockPeerComms, sendData(_, _, _, _)).WillByDefault(Return(1));
    int contextSends = 0;
    ON_CALL(*suite->device.mockPeerComms, sendData(_, PktType::PDN_CONNECTION_CONTEXT, _, _))
    .WillByDefault(
    testing::DoAll(testing::InvokeWithoutArgs([&contextSends]() { contextSends++; }), Return(1)));

    suite->deliverHello(suite->outJack, suite->helloFrame(0xB1));
    suite->deliverHello(suite->inJack, suite->helloFrame(0xB1));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING);
    // Both jacks face the same peer, but our context goes out ONCE, not twice.
    EXPECT_EQ(contextSends, 1);

    std::vector<uint8_t> ctx = pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/3);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, ctx.data(),
                                        ctx.size());
    suite->rdc.sync(&suite->device);

    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
}

// A context that beats its own HELLO (arrives while the jack is still IDLE) must be
// buffered and applied when the jack connects, not dropped — else the link half-opens.
inline void rdcContextBeforeConnectingIsBufferedAndApplied(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xB1, 0x02, 0x03, 0x04, 0x05, 0x06};

    ON_CALL(*suite->device.mockPeerComms, sendData(_, _, _, _)).WillByDefault(Return(1));

    // Context arrives BEFORE any HELLO: the input jack is still Idle, so it can't be
    // completed yet — but it must be held, not discarded.
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);
    std::vector<uint8_t> ctx = pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/3);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, ctx.data(),
                                        ctx.size());
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);

    // The HELLO finally arrives: the jack connects and the buffered context completes
    // it (no re-send from the peer needed).
    suite->deliverHello(suite->inJack, suite->helloFrame(0xB1));
    suite->rdc.sync(&suite->device);  // Idle->Connecting drains the buffer
    suite->rdc.sync(&suite->device);  // commit Connecting->Connected

    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
}

inline void rdcContextEvictionOrdersByAgeAcrossRollover(RDCHelloTests* suite) {
    ON_CALL(*suite->device.mockPeerComms, sendData(_, _, _, _)).WillByDefault(Return(1));
    std::vector<uint8_t> ctx = pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/3);

    // 0xC1..0xC5 stamp pre-wrap and 0xC6..0xC8 post-wrap, giving 0xC6 the smallest raw stamp.
    suite->fakeClock->setTime(std::numeric_limits<unsigned long>::max() - 40);
    for (uint8_t firstByte = 0xC1; firstByte <= 0xC8; ++firstByte) {
        const uint8_t peer[6] = {firstByte, 0x02, 0x03, 0x04, 0x05, 0x06};
        suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, ctx.data(),
                                            ctx.size());
        suite->fakeClock->advance(10);
    }

    const uint8_t ninth[6] = {0xC9, 0x02, 0x03, 0x04, 0x05, 0x06};
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, ninth, ctx.data(),
                                        ctx.size());

    suite->deliverHello(suite->outJack, suite->helloFrame(0xC1));
    suite->deliverHello(suite->inJack, suite->helloFrame(0xC6));
    suite->deliverHello(suite->secondaryJack, suite->helloFrame(0xC9));
    suite->rdc.sync(&suite->device);
    suite->rdc.sync(&suite->device);

    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING);
    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK_SECONDARY),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
}

// A 2-node ring (same peer on BOTH jacks) whose context beats both HELLOs: it is
// cached while both jacks are still IDLE, then the jacks enter CONNECTING one at a
// time (sync drives OUTPUT before INPUT). The first to connect must NOT consume the
// cache out from under the second — both links must reach CONNECTED, and each jack's
// context callback must fire exactly once. Regression: a per-arrival consume left the
// second jack CONNECTING until it silent-linked to IDLE, half-opening the ring.
inline void rdcCachedContextCompletesBoth2NodeRingJacks(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xB1, 0x02, 0x03, 0x04, 0x05, 0x06};

    ON_CALL(*suite->device.mockPeerComms, sendData(_, _, _, _)).WillByDefault(Return(1));

    int outCb = 0;
    int inCb = 0;
    suite->rdc.setOnContextReceived([&](SerialIdentifier jack, DeviceType, const uint8_t*, size_t) {
        if (jack == SerialIdentifier::OUTPUT_JACK)
            outCb++;
        else if (jack == SerialIdentifier::INPUT_JACK)
            inCb++;
    });

    // Context arrives before EITHER jack is CONNECTING: both are Idle, so it is cached.
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);
    std::vector<uint8_t> ctx = pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/3);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, ctx.data(),
                                        ctx.size());

    // Both HELLOs arrive from the same peer; one sync drives both jacks Idle->Connecting
    // (OUTPUT first). OUTPUT drains the cache, and INPUT — connecting right after — must
    // still find it.
    suite->deliverHello(suite->outJack, suite->helloFrame(0xB1));
    suite->deliverHello(suite->inJack, suite->helloFrame(0xB1));
    suite->rdc.sync(&suite->device);  // both drain the cache as they connect
    suite->rdc.sync(&suite->device);  // commit Connecting->Connected

    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    EXPECT_EQ(outCb, 1);
    EXPECT_EQ(inCb, 1);
}

// A different source MAC on a still-CONNECTED jack means the cable was swapped
// inside the silent-link window. Teardown must run BEFORE the new MAC is
// recorded: it acts on whatever peer the link tracks, so overwriting first would
// tear down the arriving peer instead of the departing one.
inline void rdcPeerSwapDropsTheOldLinkThenAdoptsNew(RDCHelloTests* suite) {
    const uint8_t arriving[6] = {0xB1, 0x02, 0x03, 0x04, 0x05, 0x06};

    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xA1));
    ASSERT_EQ(suite->connectCount, 1);

    suite->deliverHello(suite->outJack, suite->helloFrame(0xB1));
    suite->rdc.sync(&suite->device);

    EXPECT_EQ(suite->disconnectCount, 1);
    EXPECT_EQ(suite->lastDisconnectJack, SerialIdentifier::OUTPUT_JACK);
    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING);
    EXPECT_TRUE(suite->rdc.isContextSendPending(arriving))
    << "the arriving peer was never addressed";

    suite->rdc.onContextExchangeComplete(SerialIdentifier::OUTPUT_JACK);
    suite->rdc.sync(&suite->device);
    EXPECT_EQ(suite->connectCount, 2);
    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
}

// Link death must drop the half-read frame: the parser's 50ms stall window is
// refreshed by every arriving byte, so a dribbling contact keeps the prefix alive
// to splice onto the next device's bytes into a CRC-valid HELLO nobody sent.
inline void rdcJackDeathDropsHalfReadFrame(RDCHelloTests* suite) {
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xA1));
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);

    // Everything but the trailing CRC of a HELLO from a second peer, fed one tick
    // before the link dies so the parser's own stall window is nowhere near
    // expiring when the tail lands.
    const std::vector<uint8_t> frame = suite->helloFrame(0xC1);
    const size_t crcStart = frame.size() - 2;
    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS);
    deliverFrame(suite->outJack, std::vector<uint8_t>(frame.begin(), frame.begin() + crcStart));

    suite->fakeClock->advance(1);
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);

    deliverFrame(suite->outJack, std::vector<uint8_t>(frame.begin() + crcStart, frame.end()));
    suite->rdc.sync(&suite->device);

    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);
}

// Link death must cancel the pending context send: the exchange is per-jack, so
// a retry outliving the last jack facing that peer is talking to nobody.
inline void rdcLinkDeathCancelsPendingContextSend(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};

    int contextSends = 0;
    ON_CALL(*suite->device.mockPeerComms, sendData(_, PktType::PDN_CONNECTION_CONTEXT, _, _))
    .WillByDefault(
    testing::DoAll(testing::InvokeWithoutArgs([&contextSends]() { contextSends++; }), Return(1)));

    // Send goes out but is never acked, so it sits pending on the Resender.
    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1));
    suite->rdc.sync(&suite->device);
    ASSERT_TRUE(suite->rdc.isContextSendPending(peer));

    // The exchange never completes; the link dies.
    suite->fakeClock->advance(RemoteDeviceCoordinator::CONTEXT_EXCHANGE_TIMEOUT_MS + 1);
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);
    EXPECT_FALSE(suite->rdc.isContextSendPending(peer));

    // Pumping the retransmit timers after death must produce no further sends.
    const int sendsAtDeath = contextSends;
    for (int i = 0; i < 4; ++i) {
        suite->fakeClock->advance(400);
        suite->rdc.sync(&suite->device);
    }
    EXPECT_EQ(contextSends, sendsAtDeath);
}

// A replug right after a failed exchange must run a fresh full exchange: register
// the slot again and send our context again (the dead attempt's pending entry must
// not short-circuit the new one), ending CONNECTED.
inline void rdcReplugAfterFailedExchangeRecovers(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};

    int contextSends = 0;
    ON_CALL(*suite->device.mockPeerComms, sendData(_, PktType::PDN_CONNECTION_CONTEXT, _, _))
    .WillByDefault(
    testing::DoAll(testing::InvokeWithoutArgs([&contextSends]() { contextSends++; }), Return(1)));

    // First exchange: send never acked, link dies with the send still un-acked.
    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1));
    suite->rdc.sync(&suite->device);
    suite->fakeClock->advance(RemoteDeviceCoordinator::CONTEXT_EXCHANGE_TIMEOUT_MS + 1);
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);
    const int sendsBeforeReplug = contextSends;

    // Replug: the fresh exchange must re-send its context, then complete.
    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING);
    EXPECT_EQ(contextSends, sendsBeforeReplug + 1);

    std::vector<uint8_t> ctx = pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/3);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, ctx.data(),
                                        ctx.size());
    suite->rdc.sync(&suite->device);
    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
}

// Half-open recovery: we are CONNECTED but the peer never got our context (lost
// app-side, or it rebooted). Its retry arrives from a MAC our CONNECTED jack already
// tracks; we must resend our context so its cycle can complete, and stay CONNECTED.
inline void rdcConnectedPeerRetryTriggersContextResend(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t stranger[6] = {0xD1, 0x02, 0x03, 0x04, 0x05, 0x06};

    int contextSends = 0;
    std::vector<uint8_t> sentPayload;
    ON_CALL(*suite->device.mockPeerComms, sendData(_, PktType::PDN_CONNECTION_CONTEXT, _, _))
    .WillByDefault(
    testing::DoAll(testing::Invoke([&](const uint8_t*, PktType, const uint8_t* data, size_t len) {
                       contextSends++;
                       sentPayload.assign(data, data + len);
                   }),
                   Return(1)));

    // Full connect on the OUT jack; SEND_SUCCESS clears our pending send.
    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(contextSends, 1);
    suite->transport()->onSendResult(PktType::PDN_CONNECTION_CONTEXT, peer, sentPayload.data(),
                                     sentPayload.size(), true);
    ASSERT_FALSE(suite->rdc.isContextSendPending(peer));

    std::vector<uint8_t> ctx = pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/3);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, ctx.data(),
                                        ctx.size());
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    ASSERT_EQ(contextSends, 1);

    // The peer retries (fresh seqId): we resend our context and stay CONNECTED.
    std::vector<uint8_t> retry = pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/4);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, retry.data(),
                                        retry.size());
    suite->rdc.sync(&suite->device);
    EXPECT_EQ(contextSends, 2);
    EXPECT_TRUE(suite->rdc.isContextSendPending(peer));
    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);

    // A context from a MAC no jack tracks is buffered only — no resend to strangers.
    std::vector<uint8_t> unknown = pdnContextBytes(/*chainRole=*/1, /*userId=*/9, /*seqId=*/5);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, stranger, unknown.data(),
                                        unknown.size());
    EXPECT_EQ(contextSends, 2);
}

// Two CONNECTED sides can answer each other's recovery resends forever (every send
// stamps a fresh seqId, so dedup never brakes), so the resend is throttled to one
// per exchange window, per jack.
inline void rdcConnectedRetryResendThrottled(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};

    int contextSends = 0;
    std::vector<uint8_t> sentPayload;
    ON_CALL(*suite->device.mockPeerComms, sendData(_, PktType::PDN_CONNECTION_CONTEXT, _, _))
    .WillByDefault(
    testing::DoAll(testing::Invoke([&](const uint8_t*, PktType, const uint8_t* data, size_t len) {
                       contextSends++;
                       sentPayload.assign(data, data + len);
                   }),
                   Return(1)));

    // Full connect, initial send acked.
    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(contextSends, 1);
    suite->transport()->onSendResult(PktType::PDN_CONNECTION_CONTEXT, peer, sentPayload.data(),
                                     sentPayload.size(), true);
    std::vector<uint8_t> ctx = pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/3);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, ctx.data(),
                                        ctx.size());
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);

    // First retry resends; ack it so pending cannot mask the throttle.
    std::vector<uint8_t> retry1 = pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/4);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, retry1.data(),
                                        retry1.size());
    ASSERT_EQ(contextSends, 2);
    suite->transport()->onSendResult(PktType::PDN_CONNECTION_CONTEXT, peer, sentPayload.data(),
                                     sentPayload.size(), true);
    ASSERT_FALSE(suite->rdc.isContextSendPending(peer));

    // Second retry inside the window: throttled, exactly one resend total.
    std::vector<uint8_t> retry2 = pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/5);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, retry2.data(),
                                        retry2.size());
    EXPECT_EQ(contextSends, 2);

    // Window expired: a genuine still-CONNECTING peer's next cycle resends again.
    suite->fakeClock->advance(RemoteDeviceCoordinator::CONTEXT_EXCHANGE_TIMEOUT_MS + 1);
    std::vector<uint8_t> retry3 = pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/6);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, retry3.data(),
                                        retry3.size());
    EXPECT_EQ(contextSends, 3);
}

// The departed peer's chainRole must not survive link death: #156 reads
// getPeerChainRole during the NEXT peer's CONNECTING window, and the header
// promises 0 until that peer's context arrives.
inline void rdcLinkDeathClearsPeerChainRole(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};

    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1));
    suite->rdc.sync(&suite->device);
    std::vector<uint8_t> ctx = pdnContextBytes(/*chainRole=*/2, /*userId=*/7, /*seqId=*/3);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, ctx.data(),
                                        ctx.size());
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    ASSERT_EQ(suite->rdc.getPeerChainRole(SerialIdentifier::OUTPUT_JACK), 2);

    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);
    EXPECT_EQ(suite->rdc.getPeerChainRole(SerialIdentifier::OUTPUT_JACK), 0);
}

inline void rdcDuplicateContextSameTickFiresCallbackOnce(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};

    int callbacks = 0;
    suite->rdc.setOnContextReceived(
    [&](SerialIdentifier, DeviceType, const uint8_t*, size_t) { callbacks++; });

    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING);

    std::vector<uint8_t> first =
    pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/3, /*gameRole=*/0);
    std::vector<uint8_t> second =
    pdnContextBytes(/*chainRole=*/2, /*userId=*/99, /*seqId=*/4, /*gameRole=*/1);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, first.data(),
                                        first.size());
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, second.data(),
                                        second.size());
    EXPECT_EQ(callbacks, 1);

    suite->rdc.sync(&suite->device);
    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    EXPECT_EQ(callbacks, 1);
    EXPECT_EQ(suite->rdc.getPeerChainRole(SerialIdentifier::OUTPUT_JACK), 2);
    EXPECT_EQ(suite->rdc.getPeerUserId(SerialIdentifier::OUTPUT_JACK), 99);
    size_t profileLen = 0;
    const uint8_t* raw = suite->rdc.getPeerProfile(SerialIdentifier::OUTPUT_JACK, profileLen);
    ASSERT_NE(raw, nullptr);
    ASSERT_EQ(profileLen, sizeof(PlayerProfile));
    PlayerProfile recorded{};
    memcpy(&recorded, raw, sizeof(recorded));
    EXPECT_EQ(recorded.gameRole, 1);
}

// (f) With a byte callback set the driver exec() routes RX bytes to it and does
// NOT assemble strings; with no byte callback the legacy string path is intact.
inline void rdcHelloByteModeSuppressesStringAssembly() {
    NativeSerialDriver jack("f");
    int bytes = 0;
    bool stringFired = false;
    jack.setStringCallback([&](std::string) { stringFired = true; });
    jack.setByteCallback([&](uint8_t) { bytes++; });

    // Bytes that WOULD delimit a legacy string (STRING_START ... STRING_TERM).
    const std::string legacy = std::string(1, STRING_START) + "hello" + STRING_TERM;
    jack.injectBytes(std::vector<uint8_t>(legacy.begin(), legacy.end()));
    jack.exec();

    EXPECT_EQ(bytes, static_cast<int>(legacy.size()));
    EXPECT_FALSE(stringFired);

    // No byte callback: the legacy string delivery path still fires.
    NativeSerialDriver legacyJack("f-legacy");
    bool legacyString = false;
    legacyJack.setStringCallback([&](std::string) { legacyString = true; });
    legacyJack.injectInput(std::string(1, STRING_START) + "hi" + STRING_TERM);
    EXPECT_TRUE(legacyString);
}

// ============================================
// Device-level chain state machine (#156)
// ============================================

// A framed HELLO carrying a source MAC and, optionally, an advertised head
// and flag bits.
inline std::vector<uint8_t> chainHelloFrame(const uint8_t* source, const uint8_t* head,
                                            uint8_t flags = 0) {
    HelloPayload hello{};
    memcpy(hello.source, source, 6);
    hello.deviceType = static_cast<uint8_t>(DeviceType::PDN);
    if (head != nullptr) memcpy(hello.headMac, head, 6);
    hello.flags = flags;
    return encodeFramed(hello);
}

// Decodes a jack's emitted output back into a single HelloPayload.
inline HelloPayload parseEmittedHello(const std::string& out) {
    SerialFrameParser parser;
    HelloPayload got{};
    parser.setHelloFrameHandler([&](const HelloPayload& h) { got = h; });
    std::vector<uint8_t> bytes(out.begin(), out.end());
    parser.feed(bytes.data(), bytes.size());
    return got;
}

// Chain role is a local read of PDN-facing jack presence: OUTPUT connected = HEAD,
// INPUT connected = CHILD (dominates), neither = STANDALONE.
inline void rdcChainRoleReadsJackPresence(RDCHelloTests* suite) {
    EXPECT_EQ(suite->rdc.getChainRole(), ChainRole::STANDALONE);

    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    EXPECT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);

    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK, suite->helloFrame(0xA1));
    EXPECT_EQ(suite->rdc.getChainRole(), ChainRole::CHILD);
}

// Downstream inheritance: adopt the upstream peer's effective head and
// re-advertise it. Head inheritance is synchronous on HELLO receipt.
inline void rdcChainInheritsAndReadvertisesHead(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t head[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};

    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(upstream, head));
    ASSERT_NE(suite->rdc.getHeadMac(), nullptr);
    EXPECT_EQ(0, memcmp(suite->rdc.getHeadMac(), head, 6));

    suite->outJack.clearOutput();
    suite->rdc.emitHello();
    HelloPayload emitted = parseEmittedHello(suite->outJack.getOutput());
    EXPECT_EQ(0, memcmp(emitted.headMac, head, 6));
    EXPECT_EQ(0, memcmp(emitted.source, suite->localMac, 6));

    const uint8_t zero[6] = {0, 0, 0, 0, 0, 0};
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, zero));
    ASSERT_NE(suite->rdc.getHeadMac(), nullptr);
    EXPECT_EQ(0, memcmp(suite->rdc.getHeadMac(), upstream, 6));
}

// A structural head whose MAC is NOT the lowest still latches the ring, because
// inheritance carries its own MAC around the ring unchallenged.
inline void rdcChainNonLowestHeadDetectsRing(RDCHelloTests* suite) {
    int ringClosedCount = 0;
    suite->rdc.setOnRingClosed([&]() { ringClosedCount++; });

    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);

    const uint8_t lowNeighbour[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
    suite->deliverHello(suite->inJack, chainHelloFrame(lowNeighbour, suite->localMac));

    EXPECT_EQ(ringClosedCount, 1);
    EXPECT_EQ(suite->rdc.getChainRole(), ChainRole::RING);
}

// A ring claim heard over a link this device has not established is not its
// ring to join. The upstream keeps sending HELLOs while its context exchange
// never answers (the one-way-cable shape), so no head is ever adopted — and
// relaying a closure from a peer that has never acknowledged us would put a
// device into the shootout topology over a cable that only works one way.
inline void rdcRingClaimOverUnestablishedUpstreamIsIgnored(RDCHelloTests* suite) {
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);

    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t foreignHead[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};
    suite->deliverHello(suite->inJack,
                        chainHelloFrame(upstream, foreignHead, HELLO_FLAG_RING_CLOSED));
    suite->rdc.sync(&suite->device);

    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING);
    ASSERT_EQ(suite->rdc.getHeadMac(), nullptr) << "an unestablished upstream was adopted";
    EXPECT_FALSE(suite->rdc.isInRing());

    suite->outJack.clearOutput();
    suite->rdc.emitHello();
    EXPECT_EQ(parseEmittedHello(suite->outJack.getOutput()).flags & HELLO_FLAG_RING_CLOSED, 0)
    << "the unearned claim was passed downstream";
}

// Head transfer: when the INPUT peer drops while an OUTPUT peer remains, this
// device becomes the new head and clears its inherited (now phantom) head.
inline void rdcChainHeadTransferClearsInheritedHead(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t head[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};
    const uint8_t downstream[6] = {0xC1, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6};

    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(upstream, head));
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK,
                chainHelloFrame(downstream, nullptr));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::CHILD);
    ASSERT_NE(suite->rdc.getHeadMac(), nullptr);

    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->deliverHello(suite->outJack, chainHelloFrame(downstream, nullptr));
    suite->rdc.sync(&suite->device);

    EXPECT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);
    EXPECT_EQ(suite->rdc.getHeadMac(), nullptr);

    suite->outJack.clearOutput();
    suite->rdc.emitHello();
    HelloPayload emitted = parseEmittedHello(suite->outJack.getOutput());
    const uint8_t zero[6] = {0, 0, 0, 0, 0, 0};
    EXPECT_EQ(0, memcmp(emitted.headMac, zero, 6));
}

// Phantom-head clear: a pure child whose upstream vanishes falls back to
// STANDALONE and stops advertising the vanished head.
inline void rdcChainPhantomHeadClearedOnSupplierLoss(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t head[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};

    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(upstream, head));
    ASSERT_NE(suite->rdc.getHeadMac(), nullptr);

    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->rdc.sync(&suite->device);

    EXPECT_EQ(suite->rdc.getChainRole(), ChainRole::STANDALONE);
    EXPECT_EQ(suite->rdc.getHeadMac(), nullptr);

    suite->outJack.clearOutput();
    suite->rdc.emitHello();
    HelloPayload emitted = parseEmittedHello(suite->outJack.getOutput());
    const uint8_t zero[6] = {0, 0, 0, 0, 0, 0};
    EXPECT_EQ(0, memcmp(emitted.headMac, zero, 6));
}

// Ring opens when the INPUT peer drops: the latch clears and the role falls back
// to a plain read of jack presence.
inline void rdcChainRingOpensOnInputDrop(RDCHelloTests* suite) {
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    const uint8_t lowNeighbour[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
    suite->deliverHello(suite->inJack, chainHelloFrame(lowNeighbour, suite->localMac));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::RING);

    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->deliverHello(suite->outJack, suite->helloFrame(0xB1));
    suite->rdc.sync(&suite->device);

    EXPECT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);
}

// Ring opens when the peer drops on the OUTPUT side, not just the INPUT side: a
// closed ring breaks whichever link fails.
inline void rdcChainRingOpensOnOutputDrop(RDCHelloTests* suite) {
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    const uint8_t lowNeighbour[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
    suite->deliverHello(suite->inJack, chainHelloFrame(lowNeighbour, suite->localMac));
    suite->rdc.sync(&suite->device);
    suite->rdc.onContextExchangeComplete(SerialIdentifier::INPUT_JACK);
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::RING);

    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->deliverHello(suite->inJack, chainHelloFrame(lowNeighbour, suite->localMac));
    suite->rdc.sync(&suite->device);

    EXPECT_EQ(suite->rdc.getChainRole(), ChainRole::CHILD);
}

// Non-adjacent break: the INPUT peer stays put but, having lost ITS own upstream,
// stops echoing our head and advertises itself. The head returning on INPUT no
// longer matches ours, so the ring must open even though neither of our links
// dropped — the break was further around the ring.
inline void rdcChainRingOpensWhenReturnedHeadChanges(RDCHelloTests* suite) {
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    const uint8_t upstream[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(upstream, suite->localMac));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::RING);

    // Same upstream source, now advertising itself as head (absent head_mac).
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, nullptr));
    suite->rdc.sync(&suite->device);

    EXPECT_NE(suite->rdc.getChainRole(), ChainRole::RING);
    ASSERT_NE(suite->rdc.getHeadMac(), nullptr);
    EXPECT_EQ(0, memcmp(suite->rdc.getHeadMac(), upstream, 6));
}

// Merge-in-the-middle: two already-connected sub-chains join into a ring, so our
// own head first returns on an INPUT jack that is ALREADY connected. Latching must
// gate on OUTPUT presence, not role==HEAD (which demands a disconnected INPUT).
inline void rdcChainRingLatchesOnMergeWithConnectedInput(RDCHelloTests* suite) {
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    const uint8_t upstream[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
    const uint8_t foreignHead[6] = {0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC};
    // INPUT fully connects first, under some other head (role CHILD).
    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(upstream, foreignHead));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::CHILD);

    // The far side of the merge now carries our own MAC back around.
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, suite->localMac));
    suite->rdc.sync(&suite->device);

    EXPECT_EQ(suite->rdc.getChainRole(), ChainRole::RING);
    // Latching means we are the head: the head adopted while the ring was forming
    // must be dropped, not advertised on into the closed ring.
    EXPECT_EQ(suite->rdc.getHeadMac(), nullptr);
}

// An in-flight context exchange must not resurrect a head superseded
// while the closing cable was still connecting.
inline void rdcRingClosesBeforeInputContext(RDCHelloTests* suite) {
    const uint8_t peer[6] = {1}, foreignHead[6] = {2};
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK,
                chainHelloFrame(peer, nullptr));
    suite->deliverHello(suite->inJack, chainHelloFrame(peer, foreignHead));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING);

    suite->deliverHello(suite->inJack, chainHelloFrame(peer, suite->localMac));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::RING);
    EXPECT_EQ(suite->rdc.getRingRosterStatus(), RingRosterStatus::INCOMPLETE);
    suite->rdc.onContextExchangeComplete(SerialIdentifier::INPUT_JACK);
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    EXPECT_EQ(suite->rdc.getHeadMac(), nullptr);

    suite->deliverHello(suite->inJack,
                        chainHelloFrame(peer, suite->localMac, HELLO_FLAG_RING_CLOSED));
    EXPECT_EQ(suite->rdc.getRingRosterStatus(), RingRosterStatus::READY);
    suite->outJack.clearOutput();
    suite->rdc.emitHello();
    EXPECT_EQ(MacToUInt64(parseEmittedHello(suite->outJack.getOutput()).headMac), 0u);
}

// The FDN secondary input jack is a symbol link, not part of the chain, so its
// loss must not open a ring closed over the INPUT/OUTPUT jacks.
inline void rdcChainSecondaryJackLossKeepsRing(RDCHelloTests* suite) {
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    const uint8_t upstream[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, suite->localMac));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::RING);

    connectJack(suite, suite->secondaryJack, SerialIdentifier::INPUT_JACK_SECONDARY,
                suite->helloFrame(0xD1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::RING);

    // Let ONLY the secondary jack silent-link out; keep the two chain jacks alive.
    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->deliverHello(suite->outJack, suite->helloFrame(0xB1));
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, suite->localMac));
    suite->rdc.sync(&suite->device);

    EXPECT_EQ(suite->rdc.getChainRole(), ChainRole::RING);
}

// A different source MAC on a still-live INPUT jack (peer swapped before the
// silent-link watchdog fired) tears the link down and re-derives: the stale ring
// latch and the head inherited from the vanished peer cannot survive.
inline void rdcChainPeerSwapClearsStaleRing(RDCHelloTests* suite) {
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    const uint8_t peerA[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
    suite->deliverHello(suite->inJack, chainHelloFrame(peerA, suite->localMac));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::RING);

    const uint8_t peerB[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x02};
    const uint8_t foreignHead[6] = {0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC};
    suite->deliverHello(suite->inJack, chainHelloFrame(peerB, foreignHead));
    EXPECT_NE(suite->rdc.getChainRole(), ChainRole::RING);

    // getHeadMac only surfaces the adopted head once the fresh link completes.
    suite->rdc.sync(&suite->device);
    suite->rdc.onContextExchangeComplete(SerialIdentifier::INPUT_JACK);
    suite->rdc.sync(&suite->device);
    ASSERT_NE(suite->rdc.getHeadMac(), nullptr);
    EXPECT_EQ(0, memcmp(suite->rdc.getHeadMac(), foreignHead, 6));
}

// Non-adjacent break where the replacement head has a HIGHER MAC than ours:
// lower-MAC stand-down alone would hold the latch forever. The latch is
// evidence-based — once our own MAC stops returning on INPUT for the evidence
// window, the device must stand down and adopt the propagated head.
inline void rdcChainRingYieldsToHigherHeadAfterEvidenceTimeout(RDCHelloTests* suite) {
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    const uint8_t upstream[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(upstream, suite->localMac));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::RING);

    const uint8_t higherHead[6] = {0xEE, 0xEE, 0xEE, 0xEE, 0xEE, 0xEE};

    // Inside the evidence window a higher claim reads as a merge transient:
    // the latch holds.
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, higherHead));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::RING);

    // Both links stay alive at HELLO cadence but no self-return ever arrives;
    // past the window the latch must yield.
    unsigned long elapsed = 0;
    while (elapsed <= RemoteDeviceCoordinator::RING_EVIDENCE_TIMEOUT_MS) {
        suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_CADENCE_MS);
        elapsed += RemoteDeviceCoordinator::HELLO_CADENCE_MS;
        suite->deliverHello(suite->outJack, suite->helloFrame(0xB1));
        suite->deliverHello(suite->inJack, chainHelloFrame(upstream, higherHead));
        suite->rdc.sync(&suite->device);
    }

    EXPECT_NE(suite->rdc.getChainRole(), ChainRole::RING);
    ASSERT_NE(suite->rdc.getHeadMac(), nullptr);
    EXPECT_EQ(0, memcmp(suite->rdc.getHeadMac(), higherHead, 6));

    suite->outJack.clearOutput();
    suite->rdc.emitHello();
    HelloPayload emitted = parseEmittedHello(suite->outJack.getOutput());
    EXPECT_EQ(0, memcmp(emitted.headMac, higherHead, 6));
}

// One node bundling an RDC, its device and jacks, for the two-live-RDC ring test.
struct ChainRingNode {
    /** Wires the node's RDC to its own jacks under the given MAC. */
    explicit ChainRingNode(const uint8_t m[6]) {
        memcpy(mac, m, 6);
        wireRadioDefaults(device, mac);
        device.serialManager->setOutputJack(&out);
        device.serialManager->setInputJack(&in);
        rdc.setExternalConnectivityTask(true);
        rdc.initialize(device.wirelessManager, device.serialManager, &device);
        rdc.setOnRingClosed([this]() { ringClosedCount++; });
    }

    MockDevice device;
    NativeSerialDriver out{"ring-out"};
    NativeSerialDriver in{"ring-in"};
    RemoteDeviceCoordinator rdc;
    uint8_t mac[6] = {};
    int ringClosedCount = 0;
};

// Two live RDCs cross-wired into a 2-device ring (A.out<->B.in, B.out<->A.in). A's
// head MAC propagates to B by inheritance, returns on A's INPUT jack, and latches
// the ring on A with no coordination message and no MAC election.
inline void rdcChainTwoNodeRingCloses() {
    FakePlatformClock clock;
    SimpleTimer::setPlatformClock(&clock);
    clock.setTime(1000);

    const uint8_t macA[6] = {0xAA, 0x00, 0x00, 0x00, 0x00, 0x02};
    const uint8_t macB[6] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x03};
    ChainRingNode A(macA);
    ChainRingNode B(macB);

    // Cable 1: A.out -> B.in. B inherits A as its head.
    A.rdc.emitHello();
    pumpCable(A.out, B.in);
    B.rdc.sync(&B.device);

    // A.out hears B on the return leg; bring both ends to Connected so A is the
    // structural HEAD and B a CHILD.
    B.rdc.emitHello();
    pumpCable(B.in, A.out);
    A.rdc.sync(&A.device);
    A.rdc.onContextExchangeComplete(SerialIdentifier::OUTPUT_JACK);
    A.rdc.sync(&A.device);
    B.rdc.onContextExchangeComplete(SerialIdentifier::INPUT_JACK);
    B.rdc.sync(&B.device);
    ASSERT_EQ(A.rdc.getChainRole(), ChainRole::HEAD);
    ASSERT_EQ(B.rdc.getChainRole(), ChainRole::CHILD);
    ASSERT_NE(B.rdc.getHeadMac(), nullptr);
    EXPECT_EQ(0, memcmp(B.rdc.getHeadMac(), macA, 6));

    // Cable 2 closes the ring: B.out -> A.in carries B's HELLO advertising head=A.
    B.out.clearOutput();
    B.rdc.emitHello();
    pumpCable(B.out, A.in);

    EXPECT_EQ(A.ringClosedCount, 1);
    EXPECT_EQ(A.rdc.getChainRole(), ChainRole::RING);

    SimpleTimer::setPlatformClock(nullptr);
}

// Symmetric double-latch: both devices of a 2-ring latch RING in the same
// exchange (each hears its own MAC return before reading the other's claim).
// Lower MAC wins the head conflict: only the higher-MAC device stands down, the
// lower keeps its latch, and ringClosed never re-fires once settled.
inline void rdcChainDualLatchSettlesByLowerMac() {
    FakePlatformClock clock;
    SimpleTimer::setPlatformClock(&clock);
    clock.setTime(1000);

    const uint8_t macA[6] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x02};  // lower: keeps latch
    const uint8_t macB[6] = {0xAA, 0x00, 0x00, 0x00, 0x00, 0x03};
    ChainRingNode A(macA);
    ChainRingNode B(macB);

    // Bring both OUTPUT jacks to Connected: each hears the other's HELLO on the
    // return leg of its own out-cable.
    B.rdc.emitHello();
    pumpCable(B.in, A.out);
    A.rdc.sync(&A.device);
    A.rdc.onContextExchangeComplete(SerialIdentifier::OUTPUT_JACK);
    A.rdc.sync(&A.device);
    A.rdc.emitHello();
    pumpCable(A.in, B.out);
    B.rdc.sync(&B.device);
    B.rdc.onContextExchangeComplete(SerialIdentifier::OUTPUT_JACK);
    B.rdc.sync(&B.device);
    A.out.clearOutput();
    A.in.clearOutput();
    B.out.clearOutput();
    B.in.clearOutput();

    // Both latch in one exchange: each INPUT delivers the device's own MAC as
    // the returned head while the other side is doing the same.
    deliverFrame(A.in, chainHelloFrame(macB, macA));
    deliverFrame(B.in, chainHelloFrame(macA, macB));
    ASSERT_EQ(A.rdc.getChainRole(), ChainRole::RING);
    ASSERT_EQ(B.rdc.getChainRole(), ChainRole::RING);
    ASSERT_EQ(A.ringClosedCount, 1);
    ASSERT_EQ(B.ringClosedCount, 1);

    // Complete both INPUT links so advancing time below exercises only the ring
    // evidence window, not the context-exchange timeout.
    A.rdc.sync(&A.device);
    A.rdc.onContextExchangeComplete(SerialIdentifier::INPUT_JACK);
    A.rdc.sync(&A.device);
    B.rdc.sync(&B.device);
    B.rdc.onContextExchangeComplete(SerialIdentifier::INPUT_JACK);
    B.rdc.sync(&B.device);

    // Emit-before-deliver models the real concurrency: both HELLOs are in
    // flight before either side processes one. Must converge, not oscillate,
    // and running past the evidence window pins that the survivor's own
    // self-returns keep its latch alive.
    for (int i = 0; i < 40; ++i) {
        clock.advance(RemoteDeviceCoordinator::HELLO_CADENCE_MS);
        A.rdc.emitHello();
        B.rdc.emitHello();
        pumpCable(A.out, B.in);
        pumpCable(B.out, A.in);
        pumpCable(A.in, B.out);  // reverse legs keep the OUT jacks alive
        pumpCable(B.in, A.out);
        A.rdc.sync(&A.device);
        B.rdc.sync(&B.device);
    }

    EXPECT_EQ(A.ringClosedCount, 1);
    EXPECT_EQ(B.ringClosedCount, 1);
    EXPECT_EQ(A.rdc.getChainRole(), ChainRole::RING);
    EXPECT_EQ(B.rdc.getChainRole(), ChainRole::CHILD);

    SimpleTimer::setPlatformClock(nullptr);
}

// One HELLO cycle over a set of plugged cables, each written (upper, lower)
// meaning upper's OUTPUT into lower's INPUT. Unpumped jack output is dropped —
// an unplugged jack transmits into open air. These nodes share no radio, so the
// ESP-NOW context exchange is stood in for the moment a jack starts one.
inline void pumpChainCycle(const std::vector<ChainRingNode*>& nodes,
                           const std::vector<std::pair<size_t, size_t>>& cables) {
    for (ChainRingNode* n : nodes)
        n->rdc.emitHello();
    for (const std::pair<size_t, size_t>& cable : cables) {
        pumpCable(nodes[cable.first]->out, nodes[cable.second]->in);
        pumpCable(nodes[cable.second]->in, nodes[cable.first]->out);
    }
    for (ChainRingNode* n : nodes) {
        n->out.clearOutput();
        n->in.clearOutput();
    }
    for (ChainRingNode* n : nodes) {
        n->rdc.sync(&n->device);
        for (SerialIdentifier jack :
             {SerialIdentifier::OUTPUT_JACK, SerialIdentifier::INPUT_JACK}) {
            if (n->rdc.getHelloLinkState(jack) ==
                RemoteDeviceCoordinator::HelloLinkState::CONNECTING) {
                n->rdc.onContextExchangeComplete(jack);
            }
        }
        n->rdc.sync(&n->device);
    }
}

// Ring closure is visible at exactly one device — the one whose own MAC comes
// back around — yet every member has to know it sits on a ring or the game layer
// keeps running 1v1 matches inside the shootout's topology. Three devices, because
// two is the case a per-jack peer comparison can still get right by accident:
// here B and C never see their own MAC return and can only learn from A.
inline void rdcRingMembershipReachesEveryMember() {
    FakePlatformClock clock;
    SimpleTimer::setPlatformClock(&clock);
    clock.setTime(1000);

    const uint8_t macA[6] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x0A};
    const uint8_t macB[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x0B};
    const uint8_t macC[6] = {0x03, 0x00, 0x00, 0x00, 0x00, 0x0C};
    ChainRingNode a(macA);
    ChainRingNode b(macB);
    ChainRingNode c(macC);
    const std::vector<ChainRingNode*> nodes = {&a, &b, &c};

    std::vector<std::pair<size_t, size_t>> cables;
    auto run = [&](int rounds) {
        for (int i = 0; i < rounds; ++i) {
            pumpChainCycle(nodes, cables);
            clock.advance(RemoteDeviceCoordinator::HELLO_CADENCE_MS);
        }
    };

    cables.push_back({0, 1});  // A.out -> B.in
    run(4);
    cables.push_back({1, 2});  // B.out -> C.in
    run(4);
    ASSERT_EQ(a.rdc.getChainRole(), ChainRole::HEAD);
    ASSERT_FALSE(a.rdc.isInRing()) << "an open chain is not a ring";
    ASSERT_FALSE(c.rdc.isInRing());

    cables.push_back({2, 0});  // C.out -> A.in closes the ring
    run(6);

    EXPECT_EQ(a.ringClosedCount, 1);
    // Only the closing device holds the RING role: it is the roster and
    // coordinator authority, and that stays singular.
    EXPECT_EQ(a.rdc.getChainRole(), ChainRole::RING);
    EXPECT_EQ(b.rdc.getChainRole(), ChainRole::CHILD);
    EXPECT_EQ(c.rdc.getChainRole(), ChainRole::CHILD);
    // Membership is not singular: all three are on the ring.
    EXPECT_TRUE(a.rdc.isInRing());
    EXPECT_TRUE(b.rdc.isInRing()) << "closure never reached the first relay";
    EXPECT_TRUE(c.rdc.isInRing()) << "closure never reached the far side";

    // The claim really is on the wire, not just in each device's head.
    a.out.clearOutput();
    a.rdc.emitHello();
    EXPECT_EQ(parseEmittedHello(a.out.getOutput()).flags & HELLO_FLAG_RING_CLOSED,
              HELLO_FLAG_RING_CLOSED);

    // Pull the B-C cable. B and C each lose a chain link, so the ring provably
    // cannot run through them any more and they drop membership on their own
    // evidence — not by waiting for A, whose latch is still inside its window.
    cables.erase(cables.begin() + 1);
    run(6);  // past HELLO_SILENT_LINK_MS, well inside RING_EVIDENCE_TIMEOUT_MS

    EXPECT_FALSE(b.rdc.isInRing()) << "a dead downstream cable still claimed the ring";
    EXPECT_FALSE(c.rdc.isInRing()) << "a dead upstream cable still claimed the ring";
    ASSERT_TRUE(a.rdc.isInRing()) << "A gave up its latch before its evidence expired";

    // A's own MAC stops coming back, so its evidence times out and the claim
    // leaves the wire. The window does not start at the cable pull: C keeps
    // relaying A as head until its own silent-link detector fires, so this has to
    // outlast both that and the evidence timeout — 30 rounds between them. The
    // rest is slack, not arithmetic: a hop also costs the receiving device's
    // exec()-to-parse gap, which nothing caps, so the count is spelled out rather
    // than derived from the two constants.
    run(40);
    EXPECT_FALSE(a.rdc.isInRing()) << "the latch outlived the ring";
    a.out.clearOutput();
    a.rdc.emitHello();
    EXPECT_EQ(parseEmittedHello(a.out.getOutput()).flags & HELLO_FLAG_RING_CLOSED, 0);

    SimpleTimer::setPlatformClock(nullptr);
}

// A faulty TRRS cable with one dead conductor: B's HELLO reaches A's INPUT jack
// while A's HELLO reaches nobody, so B never opens a link and never sends its
// context. A must not be left a ghost child of a peer that has never heard of
// it. The edge that has to fire is the context-exchange timeout, NOT the liveness
// watchdog: B's HELLO keeps arriving at cadence, so the silent-link gap never
// grows past its window and only the incomplete exchange can end the link.
inline void rdcHelloOneWayCableTimesOutInsteadOfGhostChild() {
    FakePlatformClock clock;
    SimpleTimer::setPlatformClock(&clock);
    clock.setTime(1000);

    const uint8_t macA[6] = {0xAA, 0x00, 0x00, 0x00, 0x00, 0x02};
    const uint8_t macB[6] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x03};
    ChainRingNode A(macA);
    ChainRingNode B(macB);

    // The one live conductor, B.out -> A.in: A hears an upstream peer and opens a
    // link, but stays STANDALONE — CHILD demands a CONNECTED input.
    B.rdc.emitHello();
    pumpCable(B.out, A.in);
    A.rdc.sync(&A.device);
    B.rdc.sync(&B.device);
    ASSERT_EQ(A.rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING);
    ASSERT_EQ(A.rdc.getJackStatus(SerialIdentifier::INPUT_JACK), JackStatus::CONNECTING);
    ASSERT_EQ(A.rdc.getChainRole(), ChainRole::STANDALONE);

    // Hold the link at HELLO cadence right up to the context timeout.
    unsigned long connectingMs = 0;
    while (connectingMs < RemoteDeviceCoordinator::CONTEXT_EXCHANGE_TIMEOUT_MS) {
        clock.advance(RemoteDeviceCoordinator::HELLO_CADENCE_MS);
        connectingMs += RemoteDeviceCoordinator::HELLO_CADENCE_MS;
        A.rdc.emitHello();
        B.rdc.emitHello();
        pumpCable(B.out, A.in);
        A.in.clearOutput();  // the cut conductor: A's frames reach no one
        A.rdc.sync(&A.device);
        B.rdc.sync(&B.device);
        ASSERT_EQ(A.rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
                  RemoteDeviceCoordinator::HelloLinkState::CONNECTING)
        << "connecting for " << connectingMs << "ms";
    }

    // One cadence step past the timeout ends it, with the HELLO still fresh.
    clock.advance(RemoteDeviceCoordinator::HELLO_CADENCE_MS);
    B.rdc.emitHello();
    pumpCable(B.out, A.in);
    A.rdc.sync(&A.device);

    EXPECT_EQ(A.rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);
    EXPECT_EQ(A.rdc.getJackStatus(SerialIdentifier::INPUT_JACK), JackStatus::DISCONNECTED);
    EXPECT_EQ(A.rdc.getChainRole(), ChainRole::STANDALONE);
    EXPECT_EQ(A.rdc.getHeadMac(), nullptr);
    // The head adopted from that HELLO is off the wire too: A must stop telling
    // its downstream it sits under B.
    A.out.clearOutput();
    A.rdc.emitHello();
    HelloPayload emitted = parseEmittedHello(A.out.getOutput());
    EXPECT_EQ(0, memcmp(emitted.source, macA, 6));  // a frame really was parsed
    EXPECT_EQ(MacToUInt64(emitted.headMac), 0u);

    // One assertion for B, not five: nothing is ever injected into its jacks and a
    // link leaves Idle only on a received HELLO, so its link states and counters are
    // still the constructed defaults and would hold however A behaved. B earns its
    // place by being the production emitter feeding A's production parser.
    EXPECT_EQ(B.rdc.getChainRole(), ChainRole::STANDALONE);

    SimpleTimer::setPlatformClock(nullptr);
}

// ============================================
// Head roster management (#158)
// ============================================

// A reverse HELLO may extend only the contiguous prefix of an established link.
inline void rdcRosterRejectsGapsAndDuplicates(RDCHelloTests* suite) {
    using Mac = std::array<uint8_t, 6>;
    const Mac child{1}, middle{2}, tail{3};
    int changes = 0;
    suite->rdc.setOnMembershipChange([&]() { ++changes; });
    auto send = [&](uint8_t slot, const uint8_t* member) {
        suite->deliverHello(suite->outJack, chainHelloFrame(child.data(), member, slot << 2));
    };
    send(1, middle.data());
    suite->rdc.sync(&suite->device);
    EXPECT_TRUE(suite->rdc.getChainMembers().empty());
    suite->rdc.onContextExchangeComplete(SerialIdentifier::OUTPUT_JACK);
    suite->rdc.sync(&suite->device);
    const std::vector<Mac> direct{child};
    ASSERT_EQ(suite->rdc.getChainMembers(), direct);

    send(2, tail.data());
    send(1, suite->localMac);
    send(1, child.data());
    send(1, nullptr);
    EXPECT_EQ(suite->rdc.getChainMembers(), direct);
    send(1, middle.data());
    send(1, tail.data());
    send(2, middle.data());
    send(2, tail.data());
    const std::vector<Mac> full{child, middle, tail};
    EXPECT_EQ(suite->rdc.getChainMembers(), full);
    EXPECT_EQ(changes, 3);

    const Mac retainOne{0, 0, 0, 0, 0, 1};
    send(0, retainOne.data());
    send(0, retainOne.data());
    const std::vector<Mac> prefix{child, middle};
    EXPECT_EQ(suite->rdc.getChainMembers(), prefix);
    send(0, nullptr);
    EXPECT_EQ(suite->rdc.getChainMembers(), direct);
    EXPECT_EQ(changes, 5);
    suite->rdc.setOnMembershipChange(nullptr);
}

inline void rdcHeadDirectChildLossClearsWholeRoster(RDCHelloTests* suite) {
    const std::array<uint8_t, 6> child{1}, tail{2};
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK,
                chainHelloFrame(child.data(), nullptr));
    suite->deliverHello(suite->outJack, chainHelloFrame(child.data(), tail.data(), 1 << 2));
    ASSERT_EQ(suite->rdc.getChainMembers().size(), 2u);

    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::STANDALONE);
    EXPECT_TRUE(suite->rdc.getChainMembers().empty());
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK,
                chainHelloFrame(child.data(), nullptr));
    const std::vector<std::array<uint8_t, 6>> direct{child};
    EXPECT_EQ(suite->rdc.getChainMembers(), direct);
}

inline void rdcRosterHoldsFullEventChain(RDCHelloTests* suite) {
    using Mac = std::array<uint8_t, 6>;
    const Mac child{1};
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK,
                chainHelloFrame(child.data(), nullptr));
    std::vector<Mac> expected{child};
    for (uint8_t slot = 1; slot < MAX_CHAIN_MEMBERS; ++slot) {
        const Mac member{static_cast<uint8_t>(slot + 1)};
        suite->deliverHello(suite->outJack,
                            chainHelloFrame(child.data(), member.data(), slot << 2));
        expected.push_back(member);
    }
    ASSERT_EQ(suite->rdc.getChainMembers(), expected);
    suite->outJack.clearOutput();
    suite->rdc.emitHello();
    EXPECT_EQ(parseEmittedHello(suite->outJack.getOutput()).flags >> 2, MAX_CHAIN_MEMBERS - 1);

    // A full downstream list leaves no slot for the head in the proposal.
    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(expected.back().data(), suite->localMac, HELLO_FLAG_RING_CLOSED));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::RING);
    suite->deliverHello(suite->inJack, chainHelloFrame(expected.back().data(), suite->localMac,
                                                       HELLO_FLAG_RING_CLOSED));
    EXPECT_EQ(suite->rdc.getRingRosterStatus(), RingRosterStatus::OVERSIZED);
}

// Drop one address, then its acknowledgement. The next HELLO must fill the
// gap even if several copies of the same acknowledgement arrive together.
inline void rdcRosterRetriesLostAddressAndAck(RDCHelloTests* suite) {
    const uint8_t parent[6] = {1}, child[6] = {2}, tail[6] = {3};
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK,
                chainHelloFrame(child, nullptr));
    suite->deliverHello(suite->outJack, chainHelloFrame(child, tail, 1 << 2));
    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(parent, nullptr));
    auto ack = [&](uint8_t count) {
        suite->deliverHello(suite->inJack, chainHelloFrame(parent, nullptr, count << 2));
    };
    auto emitted = [&]() {
        suite->inJack.clearOutput();
        suite->rdc.emitHello();
        return parseEmittedHello(suite->inJack.getOutput());
    };
    ack(0);
    ack(0);
    ack(0);
    EXPECT_EQ(emitted().flags >> 2, 1);
    EXPECT_EQ(memcmp(emitted().headMac, child, 6), 0);
    ack(0);
    EXPECT_EQ(emitted().flags >> 2, 1);
    ack(1);
    EXPECT_EQ(emitted().flags >> 2, 2);
    EXPECT_EQ(memcmp(emitted().headMac, tail, 6), 0);
    ack(2);
    EXPECT_EQ(emitted().flags >> 2, 0);
    EXPECT_EQ(emitted().headMac[5], 2);
}

// Exercise both directions of each real HELLO link. A live suffix changes
// heads, replaces its middle without changing length and closes a ring.
inline void rdcRosterFollowsCableChanges(RDCHelloTests* suite) {
    using Mac = std::array<uint8_t, 6>;
    const Mac first{1}, second{2}, middle{3}, last{4}, replacement{5};
    ChainRingNode a(first.data()), b(second.data()), c(middle.data()), d(last.data()),
    e(replacement.data());
    const std::vector<ChainRingNode*> nodes{&a, &b, &c, &d, &e};
    auto run = [&](const std::vector<std::pair<size_t, size_t>>& cables) {
        for (int i = 0; i < 16; ++i) {
            pumpChainCycle(nodes, cables);
            suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_CADENCE_MS);
        }
    };

    run({{1, 2}, {2, 3}});
    EXPECT_EQ(b.rdc.getChainMembers(), std::vector<Mac>({middle, last}));
    run({{0, 1}, {1, 2}, {2, 3}});
    EXPECT_TRUE(b.rdc.getChainMembers().empty());
    EXPECT_EQ(a.rdc.getChainMembers(), std::vector<Mac>({second, middle, last}));
    run({{0, 1}, {1, 4}, {4, 3}});
    const std::vector<Mac> changed{second, replacement, last};
    ASSERT_EQ(a.rdc.getChainMembers(), changed);
    run({{0, 1}, {1, 4}, {4, 3}, {3, 0}});
    EXPECT_EQ(a.rdc.getRingRosterStatus(), RingRosterStatus::READY);
    EXPECT_EQ(a.rdc.getChainMembers(), changed);
    run({{0, 1}, {4, 3}});
    EXPECT_EQ(a.rdc.getRingRosterStatus(), RingRosterStatus::INCOMPLETE);
    EXPECT_EQ(a.rdc.getChainMembers(), std::vector<Mac>({second}));
    EXPECT_EQ(e.rdc.getChainMembers(), std::vector<Mac>({last}));
    run({{0, 1}, {1, 4}, {4, 3}});
    EXPECT_EQ(a.rdc.getChainMembers(), changed);
}

// A peer that is also the held head must still lose its context retries when the
// jack dies: those retries belong to the jack's exchange, not to the head role,
// and no jack faces the peer once the link is down.
inline void rdcInputHeadLinkDeathCancelsPendingContextSend(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};

    // The INPUT peer advertises no head, so it IS the head this device adopts.
    suite->deliverHello(suite->inJack, chainHelloFrame(peer, nullptr));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING);
    ASSERT_TRUE(suite->rdc.isContextSendPending(peer));

    // The exchange never completes (no SEND_SUCCESS); the link dies.
    suite->fakeClock->advance(RemoteDeviceCoordinator::CONTEXT_EXCHANGE_TIMEOUT_MS + 1);
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);

    EXPECT_FALSE(suite->rdc.isContextSendPending(peer));
}

// ============================================
// Public API surface (#159)
// ============================================

// getPeerMac must read the per-jack HELLO link: the game layer addresses its
// neighbour with this. Served from CONNECTING (the MAC is known from the first
// HELLO) and cleared on link death, per jack.
inline void rdcPeerMacReadsHelloLink(RDCHelloTests* suite) {
    const uint8_t outPeer[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};

    EXPECT_EQ(suite->rdc.getPeerMac(SerialIdentifier::OUTPUT_JACK), nullptr);

    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING);
    ASSERT_NE(suite->rdc.getPeerMac(SerialIdentifier::OUTPUT_JACK), nullptr);
    EXPECT_EQ(0, memcmp(suite->rdc.getPeerMac(SerialIdentifier::OUTPUT_JACK), outPeer, 6));
    EXPECT_TRUE(suite->rdc.isDirectPeer(outPeer));
    // Per-jack: the OUTPUT peer must not show up on the INPUT jack.
    EXPECT_EQ(suite->rdc.getPeerMac(SerialIdentifier::INPUT_JACK), nullptr);

    suite->rdc.onContextExchangeComplete(SerialIdentifier::OUTPUT_JACK);
    suite->rdc.sync(&suite->device);
    EXPECT_EQ(0, memcmp(suite->rdc.getPeerMac(SerialIdentifier::OUTPUT_JACK), outPeer, 6));

    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->rdc.sync(&suite->device);
    EXPECT_EQ(suite->rdc.getPeerMac(SerialIdentifier::OUTPUT_JACK), nullptr);
    EXPECT_FALSE(suite->rdc.isDirectPeer(outPeer));
}

// getPeerUserId lifts the userId out of the peer's PlayerProfile — absent until
// the context lands, present while connected, gone again on link death so the
// next peer on the jack cannot inherit it.
inline void rdcPeerUserIdLiftedFromContext(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};

    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1));
    suite->rdc.sync(&suite->device);
    EXPECT_EQ(suite->rdc.getPeerUserId(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::PEER_USER_ID_NONE);

    std::vector<uint8_t> ctx = pdnContextBytes(/*chainRole=*/1, /*userId=*/4242, /*seqId=*/9);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, ctx.data(),
                                        ctx.size());
    suite->rdc.sync(&suite->device);

    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    EXPECT_EQ(suite->rdc.getPeerUserId(SerialIdentifier::OUTPUT_JACK), 4242);
    // Lifted per jack, not device-wide.
    EXPECT_EQ(suite->rdc.getPeerUserId(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::PEER_USER_ID_NONE);

    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->rdc.sync(&suite->device);
    EXPECT_EQ(suite->rdc.getPeerUserId(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::PEER_USER_ID_NONE);
}

// An FDN peer carries no player id, so its context must leave the jack's id
// absent rather than lifting the first bytes of an FdnProfile.
inline void rdcPeerUserIdAbsentForFdnContext(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};

    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1, DeviceType::FDN));
    suite->rdc.sync(&suite->device);

    FdnConnectionContext fdn{};
    fdn.seqId = 4;
    fdn.chainRole = 1;
    fdn.fdn.utcUnixMs = 0x7F;
    std::vector<uint8_t> ctx(sizeof(fdn));
    memcpy(ctx.data(), &fdn, sizeof(fdn));
    suite->transport()->deliverIncoming(PktType::kFdnConnectionContext, peer, ctx.data(),
                                        ctx.size());
    suite->rdc.sync(&suite->device);

    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    EXPECT_EQ(suite->rdc.getPeerUserId(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::PEER_USER_ID_NONE);
}

// The role observer must fire on the way DOWN as well as up. A child whose
// upstream link dies is STANDALONE again, and the game layer only learns that
// from this callback — a missed edge leaves it acting as a chain member forever.
inline void rdcChainRoleChangeFiresOnConnectAndLinkDeath(RDCHelloTests* suite) {
    std::vector<ChainRole> roles;
    suite->rdc.setOnChainRoleChange([&](ChainRole role) { roles.push_back(role); });

    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK, suite->helloFrame(0xA1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::CHILD);
    ASSERT_EQ(roles.size(), 1u);
    EXPECT_EQ(roles[0], ChainRole::CHILD);

    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->rdc.sync(&suite->device);

    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::STANDALONE);
    ASSERT_EQ(roles.size(), 2u);
    EXPECT_EQ(roles[1], ChainRole::STANDALONE);

    // Edge-triggered: a steady role re-fires nothing.
    suite->rdc.sync(&suite->device);
    EXPECT_EQ(roles.size(), 2u);
}

// Ring closure reaches the role observer too (the shootout coordinator claim
// reads getChainRole() when onRingClosed fires), and the latch opening on a
// broken ring reports the fallback role.
inline void rdcChainRoleChangeReportsRingLatch(RDCHelloTests* suite) {
    std::vector<ChainRole> roles;
    suite->rdc.setOnChainRoleChange([&](ChainRole role) { roles.push_back(role); });
    int ringClosedCount = 0;
    suite->rdc.setOnRingClosed([&]() { ringClosedCount++; });

    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    ASSERT_EQ(roles.size(), 1u);
    EXPECT_EQ(roles[0], ChainRole::HEAD);

    // Our own MAC returns as the INPUT peer's head: the ring closed through us.
    const uint8_t lowNeighbour[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
    suite->deliverHello(suite->inJack, chainHelloFrame(lowNeighbour, suite->localMac));
    suite->rdc.sync(&suite->device);
    suite->rdc.onContextExchangeComplete(SerialIdentifier::INPUT_JACK);
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(ringClosedCount, 1);
    ASSERT_EQ(roles.size(), 2u);
    EXPECT_EQ(roles[1], ChainRole::RING);

    // The OUTPUT link dies: the ring is broken and only the INPUT link remains.
    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->deliverHello(suite->inJack, chainHelloFrame(lowNeighbour, suite->localMac));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(roles.size(), 3u);
    EXPECT_EQ(roles[2], ChainRole::CHILD);
}

// A one-way cable: the upstream's HELLOs arrive but this device's own side of the
// exchange never completes, so its link cycles Connecting -> Idle forever. That
// upstream is unproven, and a head with a roster must not act on it — no head
// advertised downstream, no roster shipped to a peer that cannot answer.
inline void rdcUnprovenUpstreamIsNeverAdopted(RDCHelloTests* suite) {
    const uint8_t deafUpstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};

    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);
    ASSERT_EQ(suite->rdc.getChainMembers().size(), 1u);

    // Past two full context-exchange timeouts, so the INPUT link has cycled back
    // to Idle and re-armed more than once.
    unsigned long elapsed = 0;
    while (elapsed <= 2 * RemoteDeviceCoordinator::CONTEXT_EXCHANGE_TIMEOUT_MS) {
        suite->deliverHello(suite->inJack, chainHelloFrame(deafUpstream, nullptr));
        suite->deliverHello(suite->outJack, suite->helloFrame(0xB1));
        suite->rdc.sync(&suite->device);
        suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_CADENCE_MS);
        elapsed += RemoteDeviceCoordinator::HELLO_CADENCE_MS;
    }

    EXPECT_NE(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    EXPECT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);
    EXPECT_EQ(suite->rdc.getChainMembers().size(), 1u);
    EXPECT_EQ(suite->rdc.getHeadMac(), nullptr);

    // Nothing downstream may be told to route to that peer either.
    suite->outJack.clearOutput();
    suite->rdc.emitHello();
    EXPECT_EQ(parseEmittedHello(suite->inJack.getOutput()).flags >> 2, 0);
    const uint8_t zero[6] = {0, 0, 0, 0, 0, 0};
    EXPECT_EQ(0, memcmp(parseEmittedHello(suite->outJack.getOutput()).headMac, zero, 6));
}

inline void connectFdnOnOutput(RDCHelloTests* suite, const uint8_t* fdn) {
    HelloPayload hello{};
    memcpy(hello.source, fdn, 6);
    hello.deviceType = static_cast<uint8_t>(DeviceType::FDN);
    suite->deliverHello(suite->outJack, encodeFramed(hello));
    suite->rdc.sync(&suite->device);
    FdnConnectionContext context{};
    context.seqId = 1;
    suite->transport()->deliverIncoming(PktType::kFdnConnectionContext, fdn,
                                        reinterpret_cast<const uint8_t*>(&context),
                                        sizeof(context));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
}

inline void rdcPdnCabledOnlyToAnFdnStaysStandalone(RDCHelloTests* suite) {
    const uint8_t fdn[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};
    connectFdnOnOutput(suite, fdn);

    EXPECT_EQ(suite->rdc.getChainRole(), ChainRole::STANDALONE)
    << "an FDN downstream made this PDN a chain head and roster authority";
}

inline void rdcFdnLeavingTheOutputJackIsNotReportedToTheHead(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t head[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};
    const uint8_t fdn[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};
    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(upstream, head));
    connectFdnOnOutput(suite, fdn);

    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, head));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);

    suite->inJack.clearOutput();
    suite->rdc.emitHello();
    const HelloPayload roster = parseEmittedHello(suite->inJack.getOutput());
    EXPECT_EQ(roster.flags >> 2, 0);
    EXPECT_EQ(roster.headMac[5], 0);
}

inline void rdcContextOfAnotherKindDoesNotRetypeAConnectedPeer(RDCHelloTests* suite) {
    const uint8_t pdn[6] = {0xB1, 0x02, 0x03, 0x04, 0x05, 0x06};
    suite->deliverHello(suite->outJack, suite->helloFrame(0xB1));
    suite->rdc.sync(&suite->device);
    PdnConnectionContext real{};
    real.seqId = 1;
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, pdn,
                                        reinterpret_cast<const uint8_t*>(&real), sizeof(real));
    FdnConnectionContext forged{};
    suite->transport()->deliverIncoming(PktType::kFdnConnectionContext, pdn,
                                        reinterpret_cast<const uint8_t*>(&forged), sizeof(forged));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);

    suite->transport()->deliverIncoming(PktType::kFdnConnectionContext, pdn,
                                        reinterpret_cast<const uint8_t*>(&forged), sizeof(forged));

    EXPECT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD)
    << "one frame under a neighbour's MAC took this head's roster authority away";
}

inline void rdcFdnOnTheOutputJackEndsRelayedRingMembership(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t head[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};
    const uint8_t fdn[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};
    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(upstream, head, HELLO_FLAG_RING_CLOSED));
    connectFdnOnOutput(suite, fdn);

    EXPECT_FALSE(suite->rdc.isInRing())
    << "a ring cannot run through an FDN, yet this PDN still relays the upstream's closure";
}

// Match the incoming context against its own jack, even when the other peer is an FDN.
inline void rdcFdnOnOneJackLetsAPdnConnectOnTheOther(RDCHelloTests* suite) {
    const uint8_t fdn[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    connectFdnOnOutput(suite, fdn);

    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, nullptr));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING);
    std::vector<uint8_t> ctx = pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/3);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, upstream, ctx.data(),
                                        ctx.size());
    suite->rdc.sync(&suite->device);

    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED)
    << "the FDN on the output jack turned away the upstream PDN's context";
    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    EXPECT_EQ(suite->rdc.getChainRole(), ChainRole::CHILD);
}

inline void rdcFdnNeverAdoptsItsPdnsChainHead() {
    class MockFdnDevice : public MockDevice {
    public:
        /** @return DeviceType::FDN, so the coordinator under test runs as an FDN. */
        DeviceType getDeviceType() override { return DeviceType::FDN; }
    };
    FakePlatformClock clock;
    SimpleTimer::setPlatformClock(&clock);
    clock.setTime(1000);
    MockFdnDevice fdnDevice;
    uint8_t fdnMac[6] = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60};
    wireRadioDefaults(fdnDevice, fdnMac);
    // The clock reads pre-2025, so the context must carry 0 rather than a bogus time.
    clock.setUnixTimeMs(1000);
    std::vector<int64_t> sentUtc;
    ON_CALL(*fdnDevice.mockPeerComms, sendData(_, PktType::kFdnConnectionContext, _, _))
    .WillByDefault(testing::DoAll(
    testing::Invoke([&sentUtc](const uint8_t*, PktType, const uint8_t* data, size_t len) {
        FdnConnectionContext ctx{};
        memcpy(&ctx, data, len < sizeof(ctx) ? len : sizeof(ctx));
        sentUtc.push_back(ctx.fdn.utcUnixMs);
    }),
    Return(1)));
    NativeSerialDriver inJack{"fdn-in"};
    fdnDevice.serialManager->setInputJack(&inJack);
    RemoteDeviceCoordinator fdnRdc;
    fdnRdc.setExternalConnectivityTask(true);
    fdnRdc.initialize(fdnDevice.wirelessManager, fdnDevice.serialManager, &fdnDevice);

    const uint8_t pdn[6] = {0xB1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t head[6] = {0xC1, 0x02, 0x03, 0x04, 0x05, 0x06};
    deliverFrame(inJack, chainHelloFrame(pdn, head));
    fdnRdc.sync(&fdnDevice);
    fdnRdc.onContextExchangeComplete(SerialIdentifier::INPUT_JACK);
    fdnRdc.sync(&fdnDevice);
    EXPECT_EQ(fdnRdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);

    EXPECT_EQ(fdnRdc.getHeadMac(), nullptr)
    << "the FDN adopted a chain head, so it announces itself into that head's roster";
    EXPECT_EQ(fdnRdc.getChainRole(), ChainRole::STANDALONE);
    EXPECT_FALSE(sentUtc.empty());
    for (int64_t utc : sentUtc)
        EXPECT_EQ(utc, 0) << "an unsynchronized FDN sent its raw clock";

    SimpleTimer::setPlatformClock(nullptr);
}

// Reads the PlayerProfile back out of a captured PdnConnectionContext frame.
inline PlayerProfile profileFromContextBytes(const std::vector<uint8_t>& bytes) {
    PdnConnectionContext ctx{};
    memcpy(&ctx, bytes.data(), sizeof(ctx) < bytes.size() ? sizeof(ctx) : bytes.size());
    return ctx.player;
}

// Reads the sender's chainRole back out of a captured PdnConnectionContext frame.
inline uint8_t chainRoleFromContextBytes(const std::vector<uint8_t>& bytes) {
    PdnConnectionContext ctx{};
    memcpy(&ctx, bytes.data(), sizeof(ctx) < bytes.size() ? sizeof(ctx) : bytes.size());
    return ctx.chainRole;
}

// Captures every outbound PdnConnectionContext frame's exact bytes, and lets the
// caller vary the profile the RDC reads at send time.
inline void captureContextSends(RDCHelloTests* suite, std::vector<std::vector<uint8_t>>* sends) {
    ON_CALL(*suite->device.mockPeerComms, sendData(_, PktType::PDN_CONNECTION_CONTEXT, _, _))
    .WillByDefault(testing::DoAll(
    testing::Invoke([sends](const uint8_t*, PktType, const uint8_t* data, size_t len) {
        sends->push_back(std::vector<uint8_t>(data, data + len));
    }),
    Return(1)));
}

// #162: a hunter/bounty flip on an already-Connected link must put a fresh
// context on the air, and that context must carry the CURRENT profile — the
// exchange otherwise runs once per connect, so the peer would keep acting on the
// role it learned at plug-in until the cable is pulled.
inline void rdcResendContextPushesCurrentProfile(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};

    uint8_t liveRole = 0;
    suite->rdc.setSelfProfileProvider([&liveRole]() -> PlayerProfile {
        PlayerProfile profile{};
        profile.userId = 4242;
        profile.gameRole = liveRole;
        return profile;
    });

    std::vector<std::vector<uint8_t>> contextSends;
    ON_CALL(*suite->device.mockPeerComms, sendData(_, PktType::PDN_CONNECTION_CONTEXT, _, _))
    .WillByDefault(testing::DoAll(
    testing::Invoke([&contextSends](const uint8_t*, PktType, const uint8_t* data, size_t len) {
        contextSends.push_back(std::vector<uint8_t>(data, data + len));
    }),
    Return(1)));

    // Full connect on the OUT jack; the connect-time context carries the profile
    // the provider held at that moment.
    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(contextSends.size(), 1u);
    EXPECT_EQ(profileFromContextBytes(contextSends[0]).userId, 4242);
    EXPECT_EQ(profileFromContextBytes(contextSends[0]).gameRole, 0);
    suite->transport()->onSendResult(PktType::PDN_CONNECTION_CONTEXT, peer, contextSends[0].data(),
                                     contextSends[0].size(), true);

    std::vector<uint8_t> ctx = pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/3);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, ctx.data(),
                                        ctx.size());
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    ASSERT_EQ(contextSends.size(), 1u);

    // The role flips; the re-broadcast carries the new one.
    liveRole = 1;
    suite->rdc.resendContext();

    ASSERT_EQ(contextSends.size(), 2u);
    EXPECT_EQ(profileFromContextBytes(contextSends[1]).gameRole, 1);
    EXPECT_EQ(profileFromContextBytes(contextSends[1]).userId, 4242);
    EXPECT_TRUE(suite->rdc.isContextSendPending(peer));
}

// A jack that only reached CONNECTING has no proven return path, so a
// re-broadcast must skip it rather than racing the connect-time send it would
// otherwise duplicate. Nothing is Connected here, so nothing goes out.
inline void rdcResendContextSkipsUnconnectedJacks(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};

    int contextSends = 0;
    std::vector<uint8_t> sentPayload;
    ON_CALL(*suite->device.mockPeerComms, sendData(_, PktType::PDN_CONNECTION_CONTEXT, _, _))
    .WillByDefault(
    testing::DoAll(testing::Invoke([&](const uint8_t*, PktType, const uint8_t* data, size_t len) {
                       contextSends++;
                       sentPayload.assign(data, data + len);
                   }),
                   Return(1)));

    // Every jack Idle: a re-broadcast has nowhere to go.
    suite->rdc.resendContext();
    EXPECT_EQ(contextSends, 0);

    // OUT jack CONNECTING (one HELLO, no context back). Clear the connect-time
    // send first so the pending-collapse guard is not what suppresses the resend.
    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(contextSends, 1);
    suite->transport()->onSendResult(PktType::PDN_CONNECTION_CONTEXT, peer, sentPayload.data(),
                                     sentPayload.size(), true);
    ASSERT_FALSE(suite->rdc.isContextSendPending(peer));
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING);

    suite->rdc.resendContext();
    EXPECT_EQ(contextSends, 1);
}

// A Connected jack whose connect-time send is still unacked is the case that
// matters most: that armed entry holds the OLD role's bytes, so skipping the peer
// would freeze it on the stale role forever. SEND_FAIL is ignored and the peer's
// context completes the jack without clearing the entry, so this state persists.
inline void rdcResendContextSupersedesUnackedSend(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};

    uint8_t liveRole = 0;
    suite->rdc.setSelfProfileProvider([&liveRole]() -> PlayerProfile {
        PlayerProfile profile{};
        profile.userId = 4242;
        profile.gameRole = liveRole;
        return profile;
    });

    std::vector<std::vector<uint8_t>> contextSends;
    captureContextSends(suite, &contextSends);

    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(contextSends.size(), 1u);
    // Deliberately no onSendResult: the connect-time send stays armed.

    std::vector<uint8_t> ctx = pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/3);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, ctx.data(),
                                        ctx.size());
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    ASSERT_TRUE(suite->rdc.isContextSendPending(peer));
    ASSERT_EQ(contextSends.size(), 1u);

    liveRole = 1;
    suite->rdc.resendContext();

    ASSERT_EQ(contextSends.size(), 2u);
    EXPECT_EQ(profileFromContextBytes(contextSends[1]).gameRole, 1);
}

// The context tells a neighbour where this device sits in the chain, so the field
// has to come from the live topology: the connect-time frame goes out with no link
// up yet (STANDALONE), and once the OUT jack is Connected this device is the HEAD.
inline void rdcContextCarriesOwnChainRole(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};

    std::vector<std::vector<uint8_t>> contextSends;
    captureContextSends(suite, &contextSends);

    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(contextSends.size(), 1u);
    EXPECT_EQ(chainRoleFromContextBytes(contextSends[0]),
              static_cast<uint8_t>(ChainRole::STANDALONE));
    suite->transport()->onSendResult(PktType::PDN_CONNECTION_CONTEXT, peer, contextSends[0].data(),
                                     contextSends[0].size(), true);

    std::vector<uint8_t> ctx = pdnContextBytes(/*chainRole=*/0, /*userId=*/7, /*seqId=*/3);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, ctx.data(),
                                        ctx.size());
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);

    suite->rdc.resendContext();

    ASSERT_EQ(contextSends.size(), 2u);
    EXPECT_EQ(chainRoleFromContextBytes(contextSends[1]), static_cast<uint8_t>(ChainRole::HEAD));
}

// A 2-node ring points both jacks at one peer, and one frame reaches it however
// many jacks face it: the re-broadcast sends once per PEER, not once per jack.
inline void rdcResendContextSendsOncePerPeer(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xB1, 0x02, 0x03, 0x04, 0x05, 0x06};

    std::vector<std::vector<uint8_t>> contextSends;
    captureContextSends(suite, &contextSends);

    suite->deliverHello(suite->outJack, suite->helloFrame(0xB1));
    suite->deliverHello(suite->inJack, suite->helloFrame(0xB1));
    suite->rdc.sync(&suite->device);
    std::vector<uint8_t> ctx = pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/3);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, ctx.data(),
                                        ctx.size());
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    const size_t beforeResend = contextSends.size();

    suite->rdc.resendContext();

    EXPECT_EQ(contextSends.size(), beforeResend + 1);
}

inline void rdcConnectedJackUpdatesPeerContextOnResend(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xB1, 0x02, 0x03, 0x04, 0x05, 0x06};

    ON_CALL(*suite->device.mockPeerComms, sendData(_, _, _, _)).WillByDefault(Return(1));

    int outCallbacks = 0;
    int inCallbacks = 0;
    suite->rdc.setOnContextReceived([&](SerialIdentifier jack, DeviceType, const uint8_t*, size_t) {
        if (jack == SerialIdentifier::OUTPUT_JACK) outCallbacks++;
        if (jack == SerialIdentifier::INPUT_JACK) inCallbacks++;
    });

    suite->deliverHello(suite->outJack, suite->helloFrame(0xB1));
    suite->deliverHello(suite->inJack, suite->helloFrame(0xB1));
    suite->rdc.sync(&suite->device);
    std::vector<uint8_t> initial =
    pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/3, /*gameRole=*/0);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, initial.data(),
                                        initial.size());
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::INPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    ASSERT_EQ(outCallbacks, 1);
    ASSERT_EQ(inCallbacks, 1);

    std::vector<uint8_t> update1 =
    pdnContextBytes(/*chainRole=*/2, /*userId=*/4242, /*seqId=*/4, /*gameRole=*/1);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, update1.data(),
                                        update1.size());

    for (SerialIdentifier jack : {SerialIdentifier::OUTPUT_JACK, SerialIdentifier::INPUT_JACK}) {
        EXPECT_EQ(suite->rdc.getPeerChainRole(jack), 2);
        EXPECT_EQ(suite->rdc.getPeerUserId(jack), 4242);
        size_t len = 0;
        const uint8_t* raw = suite->rdc.getPeerProfile(jack, len);
        ASSERT_NE(raw, nullptr);
        ASSERT_EQ(len, sizeof(PlayerProfile));
        PlayerProfile profile{};
        memcpy(&profile, raw, sizeof(profile));
        EXPECT_EQ(profile.gameRole, 1);
    }
    EXPECT_EQ(outCallbacks, 2);
    EXPECT_EQ(inCallbacks, 2);

    std::vector<uint8_t> update2 =
    pdnContextBytes(/*chainRole=*/3, /*userId=*/5555, /*seqId=*/5, /*gameRole=*/0);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, peer, update2.data(),
                                        update2.size());

    for (SerialIdentifier jack : {SerialIdentifier::OUTPUT_JACK, SerialIdentifier::INPUT_JACK}) {
        EXPECT_EQ(suite->rdc.getPeerChainRole(jack), 3);
        EXPECT_EQ(suite->rdc.getPeerUserId(jack), 5555);
        size_t len = 0;
        const uint8_t* raw = suite->rdc.getPeerProfile(jack, len);
        ASSERT_NE(raw, nullptr);
        PlayerProfile profile{};
        memcpy(&profile, raw, sizeof(profile));
        EXPECT_EQ(profile.gameRole, 0);
    }
    EXPECT_EQ(outCallbacks, 3);
    EXPECT_EQ(inCallbacks, 3);
}

inline void rdcEmitHelloReadsPublishedSnapshotOnly(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t realHead[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};
    const uint8_t snapshotHead[6] = {0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x01};

    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(upstream, realHead));
    ASSERT_NE(suite->rdc.getHeadMac(), nullptr);
    EXPECT_EQ(0, memcmp(suite->rdc.getHeadMac(), realHead, 6));
    ASSERT_FALSE(suite->rdc.isInRing());

    suite->overridePublishedHelloState(snapshotHead, /*cut=*/true, /*ringClosed=*/true);

    suite->outJack.clearOutput();
    suite->rdc.emitHello();
    const std::string raw = suite->outJack.getOutput();
    EXPECT_EQ(raw.size(), HELLO_FRAME_LEN);
    HelloPayload emitted = parseEmittedHello(raw);
    EXPECT_EQ(0, memcmp(emitted.headMac, snapshotHead, 6));
    EXPECT_EQ(emitted.flags, static_cast<uint8_t>(HELLO_FLAG_CUT | HELLO_FLAG_RING_CLOSED));

    ASSERT_NE(suite->rdc.getHeadMac(), nullptr);
    EXPECT_EQ(0, memcmp(suite->rdc.getHeadMac(), realHead, 6));
}

inline void deliverFdnContext(RDCHelloTests* suite, const uint8_t* fromMac, int64_t utcUnixMs,
                              uint8_t seqId) {
    FdnConnectionContext ctx{};
    ctx.seqId = seqId;
    ctx.fdn.utcUnixMs = utcUnixMs;
    suite->transport()->deliverIncoming(PktType::kFdnConnectionContext, fromMac,
                                        reinterpret_cast<const uint8_t*>(&ctx), sizeof(ctx));
}

// A PDN connected to an FDN on a serial jack syncs its UTC wall clock from the
// FDN's context without disturbing its monotonic millisecond clock, while
// ignoring unsynchronized (0) timestamps and senders never cabled.
inline void rdcFdnContextSyncsPdnWallClockOnlyFromCabledFdn(RDCHelloTests* suite) {
    const uint8_t fdnMac[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t uncabledMac[6] = {0xEE, 0x02, 0x03, 0x04, 0x05, 0x06};
    constexpr int64_t SYNCED_UTC_MS = 1792359000000LL;

    suite->fakeClock->setTime(5000);
    suite->fakeClock->setUnixTimeMs(0);

    deliverFdnContext(suite, uncabledMac, SYNCED_UTC_MS, 1);
    suite->rdc.sync(&suite->device);
    EXPECT_EQ(suite->fakeClock->unixMilliseconds(), 0);

    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1, DeviceType::FDN));
    suite->rdc.sync(&suite->device);

    deliverFdnContext(suite, fdnMac, SYNCED_UTC_MS, 2);
    suite->rdc.sync(&suite->device);

    EXPECT_EQ(suite->fakeClock->unixMilliseconds(), SYNCED_UTC_MS);
    EXPECT_EQ(suite->fakeClock->milliseconds(), 5000UL);

    // A 0 timestamp must not overwrite a valid clock.
    deliverFdnContext(suite, fdnMac, 0, 3);
    suite->rdc.sync(&suite->device);

    EXPECT_EQ(suite->fakeClock->unixMilliseconds(), SYNCED_UTC_MS);
}

// `profileHead` fills the profile's first bytes, which read as a UTC stamp if
// the profile were taken for an FdnProfile.
inline void deliverPdnContext(RDCHelloTests* suite, const uint8_t* fromMac,
                              int64_t profileHead = 0) {
    PdnConnectionContext ctx{};
    ctx.seqId = 50;
    memcpy(&ctx.player, &profileHead, sizeof(profileHead));
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, fromMac,
                                        reinterpret_cast<const uint8_t*>(&ctx), sizeof(ctx));
}

// #473: a radio posing as an FDN under a cabled PDN's MAC, ahead of the real
// context, either buffered or while the jack is Connecting. The cable said PDN,
// so the jack waits for a PDN context and the clock stays unset.
inline void rdcForgedFdnContextNeitherTypesACabledPdnNorSetsTheClock(RDCHelloTests* suite) {
    const uint8_t pdn[6] = {0xB1, 0x02, 0x03, 0x04, 0x05, 0x06};
    constexpr int64_t FORGED_UTC_MS = 1792359000000LL;
    suite->fakeClock->setUnixTimeMs(0);

    deliverFdnContext(suite, pdn, FORGED_UTC_MS, 1);
    suite->deliverHello(suite->outJack, suite->helloFrame(0xB1));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING)
    << "a buffered context of the wrong kind completed the jack";

    deliverFdnContext(suite, pdn, FORGED_UTC_MS, 2);
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING)
    << "a live context of the wrong kind completed the jack";

    deliverPdnContext(suite, pdn, FORGED_UTC_MS);
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    EXPECT_EQ(suite->rdc.getPeerDeviceType(SerialIdentifier::OUTPUT_JACK), DeviceType::PDN);
    EXPECT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);

    // A HELLO cannot retype a live link either.
    suite->deliverHello(suite->outJack, suite->helloFrame(0xB1, DeviceType::FDN));
    deliverFdnContext(suite, pdn, FORGED_UTC_MS, 3);
    suite->rdc.sync(&suite->device);
    EXPECT_EQ(suite->rdc.getPeerDeviceType(SerialIdentifier::OUTPUT_JACK), DeviceType::PDN);
    EXPECT_EQ(suite->fakeClock->unixMilliseconds(), 0)
    << "a context not from a cabled FDN set the clock";
}

inline void rdcDifferentKindsUseSeparateBufferEntries(RDCHelloTests* suite) {
    const uint8_t pdn[6] = {0xB1, 0x02, 0x03, 0x04, 0x05, 0x06};
    deliverPdnContext(suite, pdn);
    deliverFdnContext(suite, pdn, 0, 1);
    suite->deliverHello(suite->outJack, suite->helloFrame(0xB1));
    suite->rdc.sync(&suite->device);
    suite->rdc.sync(&suite->device);

    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTED);
    EXPECT_EQ(suite->rdc.getPeerDeviceType(SerialIdentifier::OUTPUT_JACK), DeviceType::PDN);
}

inline void rdcEachJackMatchesItsOwnHello(RDCHelloTests* suite) {
    const uint8_t peer[6] = {0xB1, 0x02, 0x03, 0x04, 0x05, 0x06};
    suite->deliverHello(suite->outJack, suite->helloFrame(0xB1));
    suite->deliverHello(suite->inJack, suite->helloFrame(0xB1, DeviceType::FDN));
    suite->rdc.sync(&suite->device);

    deliverPdnContext(suite, peer);
    suite->rdc.sync(&suite->device);
    EXPECT_EQ(suite->rdc.getPeerDeviceType(SerialIdentifier::OUTPUT_JACK), DeviceType::PDN);
    EXPECT_EQ(suite->rdc.getPeerDeviceType(SerialIdentifier::INPUT_JACK), DeviceType::UNKNOWN);

    deliverFdnContext(suite, peer, 0, 1);
    suite->rdc.sync(&suite->device);
    EXPECT_EQ(suite->rdc.getPeerDeviceType(SerialIdentifier::OUTPUT_JACK), DeviceType::PDN);
    EXPECT_EQ(suite->rdc.getPeerDeviceType(SerialIdentifier::INPUT_JACK), DeviceType::FDN);
}

inline void rdcInvalidKindDoesNotBlockTheNextHello(RDCHelloTests* suite) {
    for (DeviceType type : {DeviceType::UNKNOWN, static_cast<DeviceType>(255)}) {
        suite->deliverHello(suite->outJack, suite->helloFrame(0xB1, type));
        suite->rdc.sync(&suite->device);
        EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
                  RemoteDeviceCoordinator::HelloLinkState::IDLE);
    }
    const uint8_t peer[6] = {0xB1, 0x02, 0x03, 0x04, 0x05, 0x06};
    suite->deliverHello(suite->outJack, suite->helloFrame(0xB1));
    suite->rdc.sync(&suite->device);
    deliverPdnContext(suite, peer);
    suite->rdc.sync(&suite->device);
    EXPECT_EQ(suite->rdc.getPeerDeviceType(SerialIdentifier::OUTPUT_JACK), DeviceType::PDN);
}

inline void rdcNoLossReportForHalfOpenFdn(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t head[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};
    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(upstream, head));
    suite->deliverHello(suite->outJack, suite->helloFrame(0xD1, DeviceType::FDN));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::CONNECTING);

    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, head));
    suite->rdc.sync(&suite->device);
    EXPECT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);
    suite->inJack.clearOutput();
    suite->rdc.emitHello();
    const HelloPayload roster = parseEmittedHello(suite->inJack.getOutput());
    EXPECT_EQ(roster.flags >> 2, 0);
    EXPECT_EQ(roster.headMac[5], 0);
}
