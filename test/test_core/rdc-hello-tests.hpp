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
    void overridePublishedHelloState(const uint8_t* headMac, bool confirmed, bool ringClosed) {
        uint64_t snapshot =
        headMac != nullptr ? (MacToUInt64(headMac) & RemoteDeviceCoordinator::HEAD_MAC_MASK) : 0;
        if (confirmed) snapshot |= RemoteDeviceCoordinator::CONFIRMED_BIT;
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

// A cable bounce can cut a HELLO anywhere, even between the preamble bytes.
// Exercise the native jack and coordinator with a fresh link for each cut.
class CableBounceTests : public RDCHelloTests, public testing::WithParamInterface<size_t> {};

TEST_P(CableBounceTests, dropsPartialHelloAndAcceptsNextPeer) {
    constexpr SerialIdentifier JACK = SerialIdentifier::OUTPUT_JACK;
    std::vector<uint8_t> partial = helloFrame(0xE4);
    partial.resize(GetParam());
    deliverHello(outJack, partial);
    rdc.sync(&device);
    ASSERT_EQ(rdc.getJackStatus(JACK), JackStatus::DISCONNECTED);
    ASSERT_EQ(rdc.getPeerMac(JACK), nullptr);
    EXPECT_EQ(connectCount, 0);

    // No timeout or parser reset between the cut and the next complete HELLO.
    deliverHello(outJack, helloFrame(0xA2));
    rdc.sync(&device);
    ASSERT_EQ(rdc.getJackStatus(JACK), JackStatus::CONNECTING);
    ASSERT_NE(rdc.getPeerMac(JACK), nullptr);
    EXPECT_EQ(rdc.getPeerMac(JACK)[0], 0xA2);
}

INSTANTIATE_TEST_SUITE_P(AllCuts, CableBounceTests, testing::Range(size_t{1}, HELLO_FRAME_LEN));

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
// context callback must fire exactly once.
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
// re-advertise it.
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

// Records every send of one PktType: count, every destination, last payload.
struct RosterSendCapture {
    int count = 0;
    std::array<uint8_t, 6> lastDst{};
    std::vector<std::array<uint8_t, 6>> destinations;
    std::vector<uint8_t> lastPayload;
};

inline void captureSends(RDCHelloTests* suite, PktType type, RosterSendCapture& capture) {
    ON_CALL(*suite->device.mockPeerComms, sendData(_, type, _, _))
    .WillByDefault(testing::DoAll(
    testing::Invoke([&capture](const uint8_t* dst, PktType, const uint8_t* data, size_t len) {
        capture.count++;
        memcpy(capture.lastDst.data(), dst, 6);
        capture.destinations.push_back(capture.lastDst);
        capture.lastPayload.assign(data, data + len);
    }),
    Return(1)));
}

inline std::vector<uint8_t> announceBytes(const uint8_t* upstream, uint8_t seqId) {
    ConnectionAnnouncePayload payload{};
    payload.seqId = seqId;
    memcpy(payload.upstreamMac, upstream, 6);
    std::vector<uint8_t> bytes(sizeof(payload));
    memcpy(bytes.data(), &payload, sizeof(payload));
    return bytes;
}

inline std::vector<uint8_t> disconnectReportBytes(const uint8_t* mac, uint8_t seqId) {
    DisconnectReportPayload payload{};
    payload.seqId = seqId;
    memcpy(payload.disconnectedMac, mac, 6);
    std::vector<uint8_t> bytes(sizeof(payload));
    memcpy(bytes.data(), &payload, sizeof(payload));
    return bytes;
}

// Each entry is a (member, upstream) pair mirroring the roster edge it carries.
inline std::vector<uint8_t> headTransferBytes(
const std::vector<std::pair<std::array<uint8_t, 6>, std::array<uint8_t, 6>>>& entries,
uint8_t seqId) {
    HeadTransferPayload payload{};
    payload.seqId = seqId;
    payload.memberCount = static_cast<uint8_t>(entries.size());
    for (size_t i = 0; i < entries.size() && i < MAX_CHAIN_MEMBERS; ++i) {
        memcpy(payload.memberMacs[i], entries[i].first.data(), 6);
        memcpy(payload.upstreamMacs[i], entries[i].second.data(), 6);
    }
    std::vector<uint8_t> bytes(sizeof(payload));
    memcpy(bytes.data(), &payload, sizeof(payload));
    return bytes;
}

// Join flow (#144 steps 3-6): the announce goes to the head only once the
// upstream exchange completes, names the upstream neighbour, and the HELLO
// confirmed bit stays 0 until the announce's SEND_SUCCESS lands.
inline void rdcJoinAnnouncesToHeadAndGatesConfirmed(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t head[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};

    RosterSendCapture announce;
    captureSends(suite, PktType::CONNECTION_ANNOUNCE, announce);

    // Upstream HELLO arrives: head adopted, but the exchange is incomplete, so
    // no announce yet.
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, head));
    suite->rdc.sync(&suite->device);
    EXPECT_EQ(announce.count, 0);

    // Upstream context lands: the join moment.
    std::vector<uint8_t> ctx = pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/3);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, upstream, ctx.data(),
                                        ctx.size());
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(announce.count, 1);
    EXPECT_EQ(0, memcmp(announce.lastDst.data(), head, 6));
    ConnectionAnnouncePayload sent{};
    ASSERT_EQ(announce.lastPayload.size(), sizeof(sent));
    memcpy(&sent, announce.lastPayload.data(), sizeof(sent));
    EXPECT_EQ(0, memcmp(sent.upstreamMac, upstream, 6));

    // confirmed stays down until the announce is delivered.
    suite->outJack.clearOutput();
    suite->rdc.emitHello();
    EXPECT_EQ(parseEmittedHello(suite->outJack.getOutput()).flags & HELLO_FLAG_CONFIRMED, 0);

    suite->transport()->onSendResult(PktType::CONNECTION_ANNOUNCE, head,
                                     announce.lastPayload.data(), announce.lastPayload.size(),
                                     true);
    suite->outJack.clearOutput();
    suite->rdc.emitHello();
    EXPECT_EQ(parseEmittedHello(suite->outJack.getOutput()).flags & HELLO_FLAG_CONFIRMED,
              HELLO_FLAG_CONFIRMED);
}

// A head change drops confirmed to 0 and re-announces to the new head; confirmed
// rises again only on the new announce's delivery.
inline void rdcHeadChangeDropsConfirmedAndReannounces(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t head[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};
    const uint8_t newHead[6] = {0xE0, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5};

    RosterSendCapture announce;
    captureSends(suite, PktType::CONNECTION_ANNOUNCE, announce);

    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, head));
    suite->rdc.sync(&suite->device);
    std::vector<uint8_t> ctx = pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/3);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, upstream, ctx.data(),
                                        ctx.size());
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(announce.count, 1);
    suite->transport()->onSendResult(PktType::CONNECTION_ANNOUNCE, head,
                                     announce.lastPayload.data(), announce.lastPayload.size(),
                                     true);
    suite->outJack.clearOutput();
    suite->rdc.emitHello();
    ASSERT_EQ(parseEmittedHello(suite->outJack.getOutput()).flags & HELLO_FLAG_CONFIRMED,
              HELLO_FLAG_CONFIRMED);

    // The upstream now advertises a different head.
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, newHead));
    ASSERT_EQ(announce.count, 2);
    EXPECT_EQ(0, memcmp(announce.lastDst.data(), newHead, 6));
    suite->outJack.clearOutput();
    suite->rdc.emitHello();
    EXPECT_EQ(parseEmittedHello(suite->outJack.getOutput()).flags & HELLO_FLAG_CONFIRMED, 0);

    suite->transport()->onSendResult(PktType::CONNECTION_ANNOUNCE, newHead,
                                     announce.lastPayload.data(), announce.lastPayload.size(),
                                     true);
    suite->outJack.clearOutput();
    suite->rdc.emitHello();
    EXPECT_EQ(parseEmittedHello(suite->outJack.getOutput()).flags & HELLO_FLAG_CONFIRMED,
              HELLO_FLAG_CONFIRMED);
}

// An announce the old head never acknowledged is addressed to a device that no
// longer heads this one: a retry landing there while it still heads a chain of
// its own would list this device in the wrong roster.
inline void rdcHeadChangeStopsTheAnnounceToTheOldHead(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t oldHead[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};
    const uint8_t newHead[6] = {0xE0, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5};
    RosterSendCapture announce;
    captureSends(suite, PktType::CONNECTION_ANNOUNCE, announce);
    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(upstream, oldHead));
    ASSERT_EQ(announce.count, 1);
    ASSERT_EQ(0, memcmp(announce.lastDst.data(), oldHead, 6));

    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, newHead));
    ASSERT_EQ(0, memcmp(announce.lastDst.data(), newHead, 6));
    announce.destinations.clear();
    for (int i = 0; i < 10; ++i) {
        suite->fakeClock->advance(50);
        suite->deliverHello(suite->inJack, chainHelloFrame(upstream, newHead));
        suite->rdc.sync(&suite->device);
    }

    ASSERT_FALSE(announce.destinations.empty()) << "the announce to the new head stopped retrying";
    for (const std::array<uint8_t, 6>& destination : announce.destinations) {
        EXPECT_NE(0, memcmp(destination.data(), oldHead, 6))
        << "the announce to the old head kept retrying";
    }
}

// Head side: announces build the roster (member -> upstream), duplicates are
// absorbed, and a disconnect report prunes the departed member AND everything
// whose upstream chain passes through it.
inline void rdcHeadBuildsAndPrunesRoster(RDCHelloTests* suite) {
    const uint8_t c1[6] = {0xC1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t c2[6] = {0xC2, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t c3[6] = {0xC3, 0x02, 0x03, 0x04, 0x05, 0x06};

    int membershipChanges = 0;
    suite->rdc.setOnMembershipChange([&]() { membershipChanges++; });

    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);

    // HEAD <- c1 <- c2 <- c3
    std::vector<uint8_t> a1 = announceBytes(suite->localMac, 1);
    std::vector<uint8_t> a2 = announceBytes(c1, 1);
    std::vector<uint8_t> a3 = announceBytes(c2, 1);
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, c1, a1.data(), a1.size());
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, c2, a2.data(), a2.size());
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, c3, a3.data(), a3.size());
    EXPECT_EQ(membershipChanges, 3);
    EXPECT_EQ(suite->rdc.getChainMembers().size(), 3u);

    // A re-announce with identical content is not a membership change.
    std::vector<uint8_t> dup = announceBytes(c1, 2);
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, c2, dup.data(), dup.size());
    EXPECT_EQ(membershipChanges, 3);

    // c2 departs: c3 hangs off c2, so both go.
    std::vector<uint8_t> report = disconnectReportBytes(c2, 1);
    suite->transport()->deliverIncoming(PktType::DISCONNECT_REPORT, c1, report.data(),
                                        report.size());
    EXPECT_EQ(membershipChanges, 4);
    std::vector<std::array<uint8_t, 6>> members = suite->rdc.getChainMembers();
    ASSERT_EQ(members.size(), 1u);
    EXPECT_EQ(0, memcmp(members[0].data(), c1, 6));
}

// A child reports a downstream (OUTPUT) departure to its head — and, not being
// a head, ignores stray roster traffic addressed to it.
inline void rdcChildReportsDownstreamLossToHead(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t head[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};
    const uint8_t downstream[6] = {0xD1, 0x02, 0x03, 0x04, 0x05, 0x06};

    RosterSendCapture report;
    captureSends(suite, PktType::DISCONNECT_REPORT, report);
    int membershipChanges = 0;
    suite->rdc.setOnMembershipChange([&]() { membershipChanges++; });

    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(upstream, head));
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xD1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::CHILD);

    // Not the head: an announce reaching this device must not grow a roster.
    std::vector<uint8_t> stray = announceBytes(head, 1);
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, downstream, stray.data(),
                                        stray.size());
    EXPECT_EQ(membershipChanges, 0);
    EXPECT_TRUE(suite->rdc.getChainMembers().empty());

    // Only the downstream cable dies; the upstream HELLO stays fresh.
    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, head));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);

    ASSERT_EQ(report.count, 1);
    EXPECT_EQ(0, memcmp(report.lastDst.data(), head, 6));
    DisconnectReportPayload sent{};
    ASSERT_EQ(report.lastPayload.size(), sizeof(sent));
    memcpy(&sent, report.lastPayload.data(), sizeof(sent));
    EXPECT_EQ(0, memcmp(sent.disconnectedMac, downstream, 6));
}

// A latched ring device is its own head: it never announces to itself, and a
// downstream loss edits its roster in place instead of sending a report.
inline void rdcRingLatchedNeverAnnouncesOrReportsToSelf(RDCHelloTests* suite) {
    const uint8_t lowNeighbour[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
    const uint8_t downstream[6] = {0xB1, 0x02, 0x03, 0x04, 0x05, 0x06};

    RosterSendCapture announce;
    RosterSendCapture report;
    captureSends(suite, PktType::CONNECTION_ANNOUNCE, announce);
    captureSends(suite, PktType::DISCONNECT_REPORT, report);
    int membershipChanges = 0;
    suite->rdc.setOnMembershipChange([&]() { membershipChanges++; });

    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    suite->deliverHello(suite->inJack, chainHelloFrame(lowNeighbour, suite->localMac));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::RING);

    // The upstream exchange completing (the usual announce moment) must send
    // nothing: this device holds no head above itself.
    std::vector<uint8_t> ctx = pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/9);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, lowNeighbour, ctx.data(),
                                        ctx.size());
    suite->rdc.sync(&suite->device);
    EXPECT_EQ(announce.count, 0);

    // The ring's members announce to it like to any head.
    std::vector<uint8_t> join = announceBytes(suite->localMac, 1);
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, downstream, join.data(),
                                        join.size());
    ASSERT_EQ(membershipChanges, 1);
    EXPECT_EQ(suite->rdc.getChainMembers().size(), 1u);

    // Downstream cable dies: roster edited in place, no packet to self.
    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->deliverHello(suite->inJack, chainHelloFrame(lowNeighbour, suite->localMac));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);
    EXPECT_EQ(report.count, 0);
    EXPECT_EQ(membershipChanges, 2);
}

// Demotion: a head that adopts a new head above it hands its roster over in a
// single unicast and clears it locally — once the link to that new head is up.
inline void rdcDemotedHeadTransfersRoster(RDCHelloTests* suite) {
    const uint8_t memberA[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t memberB[6] = {0xB2, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t newHead[6] = {0x11, 0x11, 0x11, 0x11, 0x11, 0x11};

    RosterSendCapture transfer;
    captureSends(suite, PktType::HEAD_TRANSFER, transfer);
    int membershipChanges = 0;
    suite->rdc.setOnMembershipChange([&]() { membershipChanges++; });

    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);
    std::vector<uint8_t> a1 = announceBytes(suite->localMac, 1);
    std::vector<uint8_t> a2 = announceBytes(memberA, 1);
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, memberA, a1.data(),
                                        a1.size());
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, memberB, a2.data(),
                                        a2.size());
    ASSERT_EQ(suite->rdc.getChainMembers().size(), 2u);
    ASSERT_EQ(membershipChanges, 2);

    // A standalone head plugs in above and its link establishes: it becomes this
    // device's effective head.
    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(newHead, nullptr));

    ASSERT_EQ(transfer.count, 1);
    EXPECT_EQ(0, memcmp(transfer.lastDst.data(), newHead, 6));
    HeadTransferPayload sent{};
    ASSERT_EQ(transfer.lastPayload.size(), sizeof(sent));
    memcpy(&sent, transfer.lastPayload.data(), sizeof(sent));
    ASSERT_EQ(sent.memberCount, 2);
    // Map order is byte-lexicographic: memberA (0xA1...) precedes memberB (0xB2...).
    EXPECT_EQ(0, memcmp(sent.memberMacs[0], memberA, 6));
    EXPECT_EQ(0, memcmp(sent.memberMacs[1], memberB, 6));
    // Each member travels with its recorded upstream, preserving chain order.
    EXPECT_EQ(0, memcmp(sent.upstreamMacs[0], suite->localMac, 6));
    EXPECT_EQ(0, memcmp(sent.upstreamMacs[1], memberA, 6));
    EXPECT_EQ(membershipChanges, 3);
    EXPECT_TRUE(suite->rdc.getChainMembers().empty());
}

// A ring's closing cable dying is the OUTPUT link to the device's own head;
// reporting that "loss" would name the head itself. The head rejects such a
// report at its trust boundary, so sending one would only be dead traffic.
inline void rdcOutputLossOfOwnHeadSendsNoReport(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t head[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};

    RosterSendCapture report;
    captureSends(suite, PktType::DISCONNECT_REPORT, report);

    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(upstream, head));
    // The OUTPUT peer IS the head: this device closes the ring back to it.
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK,
                chainHelloFrame(head, nullptr));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::CHILD);

    // Only the closing cable dies; the upstream HELLO stays fresh.
    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, head));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);

    EXPECT_EQ(report.count, 0);
}

// Belt at the trust boundary: an inbound report naming this device would wipe
// the whole roster via the subtree walk, so it is dropped outright.
inline void rdcHeadIgnoresSelfDisconnectReport(RDCHelloTests* suite) {
    const uint8_t c1[6] = {0xC1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t c2[6] = {0xC2, 0x02, 0x03, 0x04, 0x05, 0x06};

    int membershipChanges = 0;
    suite->rdc.setOnMembershipChange([&]() { membershipChanges++; });

    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);

    std::vector<uint8_t> a1 = announceBytes(suite->localMac, 1);
    std::vector<uint8_t> a2 = announceBytes(c1, 1);
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, c1, a1.data(), a1.size());
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, c2, a2.data(), a2.size());
    ASSERT_EQ(suite->rdc.getChainMembers().size(), 2u);
    ASSERT_EQ(membershipChanges, 2);

    std::vector<uint8_t> selfReport = disconnectReportBytes(suite->localMac, 1);
    suite->transport()->deliverIncoming(PktType::DISCONNECT_REPORT, c1, selfReport.data(),
                                        selfReport.size());
    EXPECT_EQ(suite->rdc.getChainMembers().size(), 2u);
    EXPECT_EQ(membershipChanges, 2);
}

// A member's own post-merge announce names its true upstream; a HeadTransfer
// arriving later (reliable send, subject to backoff) must not flatten that
// edge onto the demoted head, or the member gets pruned with the wrong subtree.
inline void rdcHeadTransferDoesNotOverwriteAnnouncedUpstream(RDCHelloTests* suite) {
    const uint8_t oldHead[6] = {0x77, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t member[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t b1[6] = {0xB1, 0x02, 0x03, 0x04, 0x05, 0x06};

    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);

    // The member's announce lands first, recording its true upstream (b1).
    std::vector<uint8_t> a1 = announceBytes(b1, 1);
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, member, a1.data(), a1.size());
    ASSERT_EQ(suite->rdc.getChainMembers().size(), 1u);

    // The demoted head's transfer arrives late, listing the same member under
    // its stale pre-merge upstream (the demoted head itself).
    std::array<uint8_t, 6> m{};
    std::array<uint8_t, 6> staleUpstream{};
    memcpy(m.data(), member, 6);
    memcpy(staleUpstream.data(), oldHead, 6);
    std::vector<uint8_t> handoff = headTransferBytes({{m, staleUpstream}}, 5);
    suite->transport()->deliverIncoming(PktType::HEAD_TRANSFER, oldHead, handoff.data(),
                                        handoff.size());

    // The demoted head departing must not take the member with it: the member's
    // recorded upstream is still b1.
    std::vector<uint8_t> report = disconnectReportBytes(oldHead, 1);
    suite->transport()->deliverIncoming(PktType::DISCONNECT_REPORT, b1, report.data(),
                                        report.size());
    std::vector<std::array<uint8_t, 6>> members = suite->rdc.getChainMembers();
    ASSERT_EQ(members.size(), 1u);
    EXPECT_EQ(0, memcmp(members[0].data(), member, 6));
}

// Head propagation is hop-by-hop, so a report can be addressed to a device
// that was just demoted; it forwards the edit to the head it now holds
// instead of dropping it.
inline void rdcDemotedDeviceForwardsDisconnectReport(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t head[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};
    const uint8_t lost[6] = {0xD1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t reporter[6] = {0xC1, 0x02, 0x03, 0x04, 0x05, 0x06};

    RosterSendCapture forwarded;
    captureSends(suite, PktType::DISCONNECT_REPORT, forwarded);

    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(upstream, head));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::CHILD);

    std::vector<uint8_t> report = disconnectReportBytes(lost, 1);
    suite->transport()->deliverIncoming(PktType::DISCONNECT_REPORT, reporter, report.data(),
                                        report.size());
    ASSERT_EQ(forwarded.count, 1);
    EXPECT_EQ(0, memcmp(forwarded.lastDst.data(), head, 6));
    DisconnectReportPayload sent{};
    ASSERT_EQ(forwarded.lastPayload.size(), sizeof(sent));
    memcpy(&sent, forwarded.lastPayload.data(), sizeof(sent));
    EXPECT_EQ(0, memcmp(sent.disconnectedMac, lost, 6));
}

// An ex-head is STANDALONE, not a roster authority: late Resender retries from
// its dead chain must not seed entries that resurface when it heads again.
inline void rdcStandaloneIgnoresLateRosterTraffic(RDCHelloTests* suite) {
    const uint8_t m1[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t m2[6] = {0xA2, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t oldHead[6] = {0x77, 0x02, 0x03, 0x04, 0x05, 0x06};

    int membershipChanges = 0;
    suite->rdc.setOnMembershipChange([&]() { membershipChanges++; });
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::STANDALONE);

    std::vector<uint8_t> late = announceBytes(oldHead, 3);
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, m1, late.data(), late.size());
    std::array<uint8_t, 6> m{};
    std::array<uint8_t, 6> mUpstream{};
    memcpy(m.data(), m2, 6);
    memcpy(mUpstream.data(), oldHead, 6);
    std::vector<uint8_t> handoff = headTransferBytes({{m, mUpstream}}, 4);
    suite->transport()->deliverIncoming(PktType::HEAD_TRANSFER, oldHead, handoff.data(),
                                        handoff.size());
    EXPECT_EQ(membershipChanges, 0);

    // Heading a fresh chain later must start from an empty roster.
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);
    EXPECT_TRUE(suite->rdc.getChainMembers().empty());
}

// A head losing its one OUTPUT link loses the entire chain, including members
// whose recorded upstream path went gappy — a subtree walk from the direct
// child alone would leave those behind as phantoms for the next chain.
inline void rdcHeadDirectChildLossClearsWholeRoster(RDCHelloTests* suite) {
    const uint8_t b1[6] = {0xB1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t gapped[6] = {0xD7, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t unknownUpstream[6] = {0xEE, 0x02, 0x03, 0x04, 0x05, 0x06};

    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);

    std::vector<uint8_t> a1 = announceBytes(suite->localMac, 1);
    std::vector<uint8_t> a2 = announceBytes(unknownUpstream, 1);
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, b1, a1.data(), a1.size());
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, gapped, a2.data(), a2.size());
    ASSERT_EQ(suite->rdc.getChainMembers().size(), 2u);

    // The direct child's cable dies.
    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);

    // Re-heading a chain must not resurface the gapped member.
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);
    EXPECT_TRUE(suite->rdc.getChainMembers().empty());
}

// A late SEND_SUCCESS for a superseded announce (head flapped away and back,
// so destination alone can't tell them apart) must not raise confirmed: only
// the most recently sent announce's delivery counts.
inline void rdcStaleAnnounceDeliveryDoesNotConfirm(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t h1[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};
    const uint8_t h2[6] = {0xE0, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5};

    RosterSendCapture announce;
    captureSends(suite, PktType::CONNECTION_ANNOUNCE, announce);

    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, h1));
    suite->rdc.sync(&suite->device);
    std::vector<uint8_t> ctx = pdnContextBytes(/*chainRole=*/1, /*userId=*/7, /*seqId=*/3);
    suite->transport()->deliverIncoming(PktType::PDN_CONNECTION_CONTEXT, upstream, ctx.data(),
                                        ctx.size());
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(announce.count, 1);
    std::vector<uint8_t> staleAnnounce = announce.lastPayload;

    // Head flaps to h2 and back to h1: two more announces supersede the first.
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, h2));
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, h1));
    ASSERT_EQ(announce.count, 3);

    // The first announce's SEND_SUCCESS straggles in: same destination, stale seqId.
    suite->transport()->onSendResult(PktType::CONNECTION_ANNOUNCE, h1, staleAnnounce.data(),
                                     staleAnnounce.size(), true);
    suite->outJack.clearOutput();
    suite->rdc.emitHello();
    EXPECT_EQ(parseEmittedHello(suite->outJack.getOutput()).flags & HELLO_FLAG_CONFIRMED, 0);

    suite->transport()->onSendResult(PktType::CONNECTION_ANNOUNCE, h1, announce.lastPayload.data(),
                                     announce.lastPayload.size(), true);
    suite->outJack.clearOutput();
    suite->rdc.emitHello();
    EXPECT_EQ(parseEmittedHello(suite->outJack.getOutput()).flags & HELLO_FLAG_CONFIRMED,
              HELLO_FLAG_CONFIRMED);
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

// Reports are distinct events, not current state: two reports forwarded to the
// same head back to back (routine when a demoted device relays two children's
// reports in one tick) must EACH keep a retry slot, so both retransmit while
// undelivered. A per-target supersede would erase the first report's slot.
inline void rdcBackToBackReportsBothRetryToHead(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t head[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};
    const uint8_t lost1[6] = {0xD1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t lost2[6] = {0xD2, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t reporter1[6] = {0xC1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t reporter2[6] = {0xC2, 0x02, 0x03, 0x04, 0x05, 0x06};

    RosterSendCapture forwarded;
    captureSends(suite, PktType::DISCONNECT_REPORT, forwarded);

    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(upstream, head));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::CHILD);

    std::vector<uint8_t> r1 = disconnectReportBytes(lost1, 1);
    std::vector<uint8_t> r2 = disconnectReportBytes(lost2, 1);
    suite->transport()->deliverIncoming(PktType::DISCONNECT_REPORT, reporter1, r1.data(),
                                        r1.size());
    suite->transport()->deliverIncoming(PktType::DISCONNECT_REPORT, reporter2, r2.data(),
                                        r2.size());
    ASSERT_EQ(forwarded.count, 2);

    // Neither delivery is confirmed; the next backoff tick must retransmit BOTH.
    // Keep the upstream link alive across the advance: an INPUT silent-link
    // would clear the head and cancel the very retries under test.
    suite->fakeClock->advance(Resender::INITIAL_TIMEOUT_MS + 1);
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, head));
    suite->rdc.sync(&suite->device);
    EXPECT_EQ(forwarded.count, 4);
}

// The same downstream back on the cable makes its departure report stale: a copy
// landing after the member's re-announce would erase it from the head's roster.
inline void rdcReturningDownstreamRetractsItsReport(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t head[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};
    const uint8_t nextHead[6] = {0xE0, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5};

    RosterSendCapture report;
    captureSends(suite, PktType::DISCONNECT_REPORT, report);
    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(upstream, head));
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xD1));
    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, head));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(report.count, 1);

    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xD1));
    for (int i = 0; i < 10; ++i) {
        suite->fakeClock->advance(50);
        suite->deliverHello(suite->inJack, chainHelloFrame(upstream, head));
        suite->deliverHello(suite->outJack, suite->helloFrame(0xD1));
        suite->rdc.sync(&suite->device);
        suite->transport()->sync();
    }
    EXPECT_EQ(report.count, 1) << "the stale report kept retrying";

    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, nextHead));
    EXPECT_EQ(report.count, 1) << "the stale report was re-sent to the successor head";
}

// A later loss takes the newest-report slot while the first report is still retrying;
// the returning peer's report is found by the MAC it names.
inline void rdcReturningDownstreamRetractsADisplacedReport(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t head[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};
    std::vector<uint8_t> namedFirstBytes;
    ON_CALL(*suite->device.mockPeerComms, sendData(_, PktType::DISCONNECT_REPORT, _, _))
    .WillByDefault([&namedFirstBytes](const uint8_t*, PktType, const uint8_t* data, size_t) {
        DisconnectReportPayload report{};
        memcpy(&report, data, sizeof(report));
        namedFirstBytes.push_back(report.disconnectedMac[0]);
        return 1;
    });
    const auto loseDownstream = [&]() {
        suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
        suite->deliverHello(suite->inJack, chainHelloFrame(upstream, head));
        suite->rdc.sync(&suite->device);
    };
    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(upstream, head));
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xD1));
    loseDownstream();
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xD2));
    loseDownstream();
    ASSERT_EQ(namedFirstBytes.front(), 0xD1);
    ASSERT_EQ(namedFirstBytes.back(), 0xD2);

    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xD1));
    namedFirstBytes.clear();
    for (int i = 0; i < 10; ++i) {
        suite->fakeClock->advance(50);
        suite->deliverHello(suite->inJack, chainHelloFrame(upstream, head));
        suite->deliverHello(suite->outJack, suite->helloFrame(0xD1));
        suite->rdc.sync(&suite->device);
        suite->transport()->sync();
    }
    ASSERT_FALSE(namedFirstBytes.empty()) << "the report for the device still gone stopped";
    for (uint8_t named : namedFirstBytes) {
        EXPECT_EQ(named, 0xD2) << "a report naming the returned downstream kept retrying";
    }
}

// A different device on the cable says nothing about the one that left.
inline void rdcNewDownstreamLeavesReportPending(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t head[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};

    RosterSendCapture report;
    captureSends(suite, PktType::DISCONNECT_REPORT, report);
    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(upstream, head));
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xD1));
    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, head));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(report.count, 1);

    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xD2));
    for (int i = 0; i < 10; ++i) {
        suite->fakeClock->advance(50);
        suite->deliverHello(suite->inJack, chainHelloFrame(upstream, head));
        suite->deliverHello(suite->outJack, suite->helloFrame(0xD2));
        suite->rdc.sync(&suite->device);
        suite->transport()->sync();
    }
    EXPECT_GT(report.count, 1) << "a report for the departed device stopped retrying";
}

// A head change cancels the in-flight report to the old head (cancelHeadRosterTraffic),
// and nothing else re-sends it — unlike the announce path, which re-announces.
// The pending report must follow the head: re-sent to the successor, and, once
// delivered, never re-sent again on a later head change.
inline void rdcPendingReportResentOnHeadChange(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t h1[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};
    const uint8_t h2[6] = {0xE0, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5};
    const uint8_t h3[6] = {0xD0, 0xD1, 0xD2, 0xD3, 0xD4, 0xD5};
    const uint8_t downstream[6] = {0xD1, 0x02, 0x03, 0x04, 0x05, 0x06};

    RosterSendCapture report;
    captureSends(suite, PktType::DISCONNECT_REPORT, report);

    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK, chainHelloFrame(upstream, h1));
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xD1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::CHILD);

    // Downstream dies: report goes to h1, but its delivery is never confirmed.
    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, h1));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(report.count, 1);
    ASSERT_EQ(0, memcmp(report.lastDst.data(), h1, 6));

    // Head changes to h2: the undelivered report must chase the successor.
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, h2));
    ASSERT_EQ(report.count, 2);
    EXPECT_EQ(0, memcmp(report.lastDst.data(), h2, 6));
    DisconnectReportPayload resent{};
    ASSERT_EQ(report.lastPayload.size(), sizeof(resent));
    memcpy(&resent, report.lastPayload.data(), sizeof(resent));
    EXPECT_EQ(0, memcmp(resent.disconnectedMac, downstream, 6));

    // Delivery lands; a later head change must NOT re-send the settled report.
    suite->transport()->onSendResult(PktType::DISCONNECT_REPORT, h2, report.lastPayload.data(),
                                     report.lastPayload.size(), true);
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, h3));
    EXPECT_EQ(report.count, 2);
}

// A downstream-loss report is owed only while a child under a head. If the child
// then loses its own INPUT link it becomes its own head, voiding the report;
// adopting a fresh head later must NOT re-send the stale report to it (which
// would prune a live member whose MAC got reused under the new head).
inline void rdcPendingReportVoidedByBecomingHead(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t h1[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};
    const uint8_t upstream2[6] = {0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F};
    const uint8_t h2[6] = {0xE0, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5};
    const uint8_t downstream[6] = {0xD1, 0x02, 0x03, 0x04, 0x05, 0x06};

    RosterSendCapture report;
    captureSends(suite, PktType::DISCONNECT_REPORT, report);

    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK, chainHelloFrame(upstream, h1));
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xD1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::CHILD);

    // Downstream dies: report to h1, delivery never confirmed, so the report
    // stays pending. Keep the INPUT link alive so only OUTPUT goes silent.
    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, h1));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(report.count, 1);
    ASSERT_EQ(0, memcmp(report.lastDst.data(), h1, 6));

    // INPUT link drops: this device becomes its own head, voiding the report.
    // cancelHeadRosterTraffic cancels the h1 retries here, so the count settles; baseline
    // it (a resender retransmit to h1 may have fired) to isolate the h2 re-send.
    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::STANDALONE);
    const int baseline = report.count;

    // Adopt a fresh head h2 via a new upstream that reaches Connected: the voided
    // report must not chase it.
    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK, chainHelloFrame(upstream2, h2));
    ASSERT_NE(suite->rdc.getHeadMac(), nullptr);
    ASSERT_EQ(0, memcmp(suite->rdc.getHeadMac(), h2, 6));
    EXPECT_EQ(report.count, baseline);
    EXPECT_NE(0, memcmp(report.lastDst.data(), h2, 6));
}

// Closing the ring makes this device its own head, which voids a report still
// owed to the head it held while the ring formed. When the ring then yields to
// a lower head, that head must not be sent the stale report, or it prunes a
// member that may since sit live in its roster.
inline void rdcRingClosureVoidsThePendingReport(RDCHelloTests* suite) {
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    const uint8_t formingHead[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};
    // Below this device's MAC, so the latched ring stands down for it at once.
    const uint8_t lowerHead[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06};

    RosterSendCapture report;
    captureSends(suite, PktType::DISCONNECT_REPORT, report);
    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(upstream, formingHead));
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xD1));

    // The downstream dies: a report to the forming head, never acknowledged.
    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, formingHead));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(report.count, 1);

    // A different downstream closes the ring: the dead one returning would retract
    // the report by itself, so here only the ring closing can void it. This
    // device's own MAC then returns on INPUT.
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xD2));
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, suite->localMac));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::RING);
    const int baseline = report.count;

    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, lowerHead));
    ASSERT_NE(suite->rdc.getHeadMac(), nullptr);
    ASSERT_EQ(0, memcmp(suite->rdc.getHeadMac(), lowerHead, 6));
    EXPECT_EQ(report.count, baseline) << "the report the ring voided chased the next head";
}

// During a head transient two mutually-stale non-authorities can each hold the
// other as head; forwarding a report back to the device it arrived from would
// bounce it between them, each hop accumulating a fresh pending retry entry.
inline void rdcReportFromHeldHeadNotForwardedBack(RDCHelloTests* suite) {
    const uint8_t head[6] = {0xF0, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5};
    const uint8_t lost[6] = {0xD1, 0x02, 0x03, 0x04, 0x05, 0x06};

    RosterSendCapture forwarded;
    captureSends(suite, PktType::DISCONNECT_REPORT, forwarded);

    // The INPUT peer advertises no head, so it IS the head this device holds.
    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK, chainHelloFrame(head, nullptr));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::CHILD);

    std::vector<uint8_t> report = disconnectReportBytes(lost, 1);
    suite->transport()->deliverIncoming(PktType::DISCONNECT_REPORT, head, report.data(),
                                        report.size());
    EXPECT_EQ(forwarded.count, 0);
}

// Receiving a transfer records each member under its TRUE upstream from the
// payload, so a mid-chain transferred member departing prunes exactly its
// downstream tail — not the whole transferred set, and not just itself.
inline void rdcHeadTransferReceiveMergesAndPrunes(RDCHelloTests* suite) {
    const uint8_t oldHead[6] = {0x77, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t memberA[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t memberB[6] = {0xB2, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t memberC[6] = {0xC3, 0x02, 0x03, 0x04, 0x05, 0x06};

    int membershipChanges = 0;
    suite->rdc.setOnMembershipChange([&]() { membershipChanges++; });

    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);

    // Transferred chain: oldHead <- A <- B <- C, each pair naming the true edge.
    std::array<uint8_t, 6> old{};
    std::array<uint8_t, 6> a{};
    std::array<uint8_t, 6> b{};
    std::array<uint8_t, 6> c{};
    memcpy(old.data(), oldHead, 6);
    memcpy(a.data(), memberA, 6);
    memcpy(b.data(), memberB, 6);
    memcpy(c.data(), memberC, 6);
    std::vector<uint8_t> handoff = headTransferBytes({{a, old}, {b, a}, {c, b}}, 5);
    suite->transport()->deliverIncoming(PktType::HEAD_TRANSFER, oldHead, handoff.data(),
                                        handoff.size());
    EXPECT_EQ(membershipChanges, 1);
    EXPECT_EQ(suite->rdc.getChainMembers().size(), 3u);

    // Mid-chain B departs: C hangs off B and goes too; A stays.
    std::vector<uint8_t> report = disconnectReportBytes(memberB, 1);
    suite->transport()->deliverIncoming(PktType::DISCONNECT_REPORT, memberA, report.data(),
                                        report.size());
    EXPECT_EQ(membershipChanges, 2);
    std::vector<std::array<uint8_t, 6>> members = suite->rdc.getChainMembers();
    ASSERT_EQ(members.size(), 1u);
    EXPECT_EQ(0, memcmp(members[0].data(), memberA, 6));

    // The demoted head departs: the rest of its transferred subtree follows.
    std::vector<uint8_t> headLoss = disconnectReportBytes(oldHead, 2);
    suite->transport()->deliverIncoming(PktType::DISCONNECT_REPORT, memberA, headLoss.data(),
                                        headLoss.size());
    EXPECT_EQ(membershipChanges, 3);
    EXPECT_TRUE(suite->rdc.getChainMembers().empty());
}

// One OUTPUT jack means one downstream: a fresh announce claiming an upstream
// another member already recorded evicts the stale claimant and its subtree.
inline void rdcAnnounceEvictsStaleUpstreamClaimant(RDCHelloTests* suite) {
    const uint8_t b1[6] = {0xB1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t memberC[6] = {0xC1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t memberD[6] = {0xD1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t memberE[6] = {0xE1, 0x02, 0x03, 0x04, 0x05, 0x06};

    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);

    // Roster: C hangs off b1, E hangs off C.
    std::vector<uint8_t> a1 = announceBytes(b1, 1);
    std::vector<uint8_t> a2 = announceBytes(memberC, 1);
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, memberC, a1.data(),
                                        a1.size());
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, memberE, a2.data(),
                                        a2.size());
    ASSERT_EQ(suite->rdc.getChainMembers().size(), 2u);

    // D now claims b1: C was unplugged (its report may still be in flight), so
    // C and its subtree leave and D is the sole downstream of b1.
    std::vector<uint8_t> a3 = announceBytes(b1, 1);
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, memberD, a3.data(),
                                        a3.size());
    std::vector<std::array<uint8_t, 6>> members = suite->rdc.getChainMembers();
    ASSERT_EQ(members.size(), 1u);
    EXPECT_EQ(0, memcmp(members[0].data(), memberD, 6));
}

// At a full roster, a new member announcing an upstream a stale claimant still
// holds must be admitted: eviction runs before the capacity check, so freeing
// the stale slot lets the fresh claim land instead of being dropped as full.
inline void rdcFullRosterEvictsStaleThenAdmits(RDCHelloTests* suite) {
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);

    // Fill to capacity with a flat roster: member i hangs off its own distinct
    // upstream, so no member is another's subtree.
    uint8_t staleUpstream[6] = {0x80, 0x02, 0x03, 0x04, 0x05, 0x06};
    uint8_t staleMember[6] = {0x30, 0x02, 0x03, 0x04, 0x05, 0x06};
    for (uint8_t i = 0; i < MAX_CHAIN_MEMBERS; ++i) {
        uint8_t member[6] = {static_cast<uint8_t>(0x30 + i), 0x02, 0x03, 0x04, 0x05, 0x06};
        uint8_t upstream[6] = {static_cast<uint8_t>(0x80 + i), 0x02, 0x03, 0x04, 0x05, 0x06};
        std::vector<uint8_t> a = announceBytes(upstream, 1);
        suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, member, a.data(),
                                            a.size());
    }
    ASSERT_EQ(suite->rdc.getChainMembers().size(), static_cast<size_t>(MAX_CHAIN_MEMBERS));

    // A new member claims the stale member's upstream at a full roster.
    uint8_t newMember[6] = {0xFE, 0x02, 0x03, 0x04, 0x05, 0x06};
    std::vector<uint8_t> a = announceBytes(staleUpstream, 1);
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, newMember, a.data(),
                                        a.size());

    std::vector<std::array<uint8_t, 6>> members = suite->rdc.getChainMembers();
    EXPECT_EQ(members.size(), static_cast<size_t>(MAX_CHAIN_MEMBERS));
    bool hasNew = false;
    bool hasStale = false;
    for (const auto& m : members) {
        if (memcmp(m.data(), newMember, 6) == 0) hasNew = true;
        if (memcmp(m.data(), staleMember, 6) == 0) hasStale = true;
    }
    EXPECT_TRUE(hasNew);
    EXPECT_FALSE(hasStale);
}

// A resend of the SAME member's announce (fresh seqId, same content) is not a
// competing claim and must evict nobody.
inline void rdcDuplicateReannounceDoesNotEvict(RDCHelloTests* suite) {
    const uint8_t b1[6] = {0xB1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t memberC[6] = {0xC1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t memberE[6] = {0xE1, 0x02, 0x03, 0x04, 0x05, 0x06};

    int membershipChanges = 0;
    suite->rdc.setOnMembershipChange([&]() { membershipChanges++; });

    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);

    std::vector<uint8_t> a1 = announceBytes(b1, 1);
    std::vector<uint8_t> a2 = announceBytes(memberC, 1);
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, memberC, a1.data(),
                                        a1.size());
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, memberE, a2.data(),
                                        a2.size());
    ASSERT_EQ(membershipChanges, 2);

    std::vector<uint8_t> dup = announceBytes(b1, 2);
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, memberC, dup.data(),
                                        dup.size());
    EXPECT_EQ(membershipChanges, 2);
    EXPECT_EQ(suite->rdc.getChainMembers().size(), 2u);
}

// A stale head-transfer snapshot must not re-fork an upstream a fresher announce
// already claimed: Y announces Y->b1, then a demoted head's older transfer lists
// X->b1 (X absent). The transfer is skipped, so b1 keeps its one downstream and
// the roster stays a list. Without the isUpstreamHeldByOther skip, X inserts and
// b1 forks.
inline void rdcStaleTransferDoesNotReforkClaimedUpstream(RDCHelloTests* suite) {
    const uint8_t b1[6] = {0xB1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t memberY[6] = {0xE1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t memberX[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t oldHead[6] = {0x77, 0x02, 0x03, 0x04, 0x05, 0x06};

    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);

    // Y is the current, fresher claimant of b1.
    std::vector<uint8_t> ay = announceBytes(b1, 1);
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, memberY, ay.data(),
                                        ay.size());
    ASSERT_EQ(suite->rdc.getChainMembers().size(), 1u);

    // A stale transfer arrives listing X on the same upstream b1.
    std::array<uint8_t, 6> x{};
    std::array<uint8_t, 6> up{};
    memcpy(x.data(), memberX, 6);
    memcpy(up.data(), b1, 6);
    std::vector<uint8_t> handoff = headTransferBytes({{x, up}}, 5);
    suite->transport()->deliverIncoming(PktType::HEAD_TRANSFER, oldHead, handoff.data(),
                                        handoff.size());

    // b1 still has exactly one downstream, and it is Y not X.
    std::vector<std::array<uint8_t, 6>> members = suite->rdc.getChainMembers();
    ASSERT_EQ(members.size(), 1u);
    EXPECT_EQ(0, memcmp(members[0].data(), memberY, 6));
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
    const uint8_t member[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};

    RosterSendCapture transfer;
    captureSends(suite, PktType::HEAD_TRANSFER, transfer);

    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    std::vector<uint8_t> join = announceBytes(suite->localMac, 1);
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, member, join.data(),
                                        join.size());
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
    EXPECT_EQ(transfer.count, 0);

    // Nothing downstream may be told to route to that peer either.
    suite->outJack.clearOutput();
    suite->rdc.emitHello();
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
    RosterSendCapture report;
    captureSends(suite, PktType::DISCONNECT_REPORT, report);
    connectJack(suite, suite->inJack, SerialIdentifier::INPUT_JACK,
                chainHelloFrame(upstream, head));
    connectFdnOnOutput(suite, fdn);

    suite->fakeClock->advance(RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS + 1);
    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, head));
    suite->rdc.sync(&suite->device);
    ASSERT_EQ(suite->rdc.getHelloLinkState(SerialIdentifier::OUTPUT_JACK),
              RemoteDeviceCoordinator::HelloLinkState::IDLE);

    EXPECT_EQ(report.count, 0) << "the head was told a member left that was never one";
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

// A PDN can have an FDN on one jack and a PDN on the other. The kind check on an
// arriving context concerns only the jack whose peer sent it, so the FDN must not
// turn the PDN neighbour's context away and leave that jack unconnected.
inline void rdcFdnOnOneJackLetsAPdnConnectOnTheOther(RDCHelloTests* suite) {
    const uint8_t fdn[6] = {0xA1, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t upstream[6] = {0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};
    connectFdnOnOutput(suite, fdn);

    suite->deliverHello(suite->inJack, chainHelloFrame(upstream, nullptr));
    suite->rdc.sync(&suite->device);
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

// The cap sits at the event envelope, not at a v1 frame: a chain filled to the cap
// must roster in full, and its whole roster must still hand off in one HeadTransfer
// frame (the frame budget is asserted at compile time in the driver).
inline void rdcRosterHoldsFullEventChain(RDCHelloTests* suite) {
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);

    ASSERT_GT(MAX_CHAIN_MEMBERS, 18) << "cap must exceed the retired v1-frame value";
    for (uint8_t i = 0; i < MAX_CHAIN_MEMBERS; ++i) {
        uint8_t member[6] = {0x30, static_cast<uint8_t>(i), 0x03, 0x04, 0x05, 0x06};
        uint8_t upstream[6] = {0x80, static_cast<uint8_t>(i), 0x03, 0x04, 0x05, 0x06};
        std::vector<uint8_t> a = announceBytes(upstream, 1);
        suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, member, a.data(),
                                            a.size());
    }
    EXPECT_EQ(suite->rdc.getChainMembers().size(), static_cast<size_t>(MAX_CHAIN_MEMBERS));
}

// Overflow contract, head side: past the cap the announce is dropped and the
// member never joins the roster. The member's own HELLO confirmed bit still rises
// (SEND_SUCCESS already fired on a frame the head then discarded) — the head
// cannot observe or correct that, which is why the cap sits past any real chain.
inline void rdcAnnounceOverCapIsDroppedNotAdmitted(RDCHelloTests* suite) {
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);

    for (uint8_t i = 0; i < MAX_CHAIN_MEMBERS; ++i) {
        uint8_t member[6] = {0x30, static_cast<uint8_t>(i), 0x03, 0x04, 0x05, 0x06};
        uint8_t upstream[6] = {0x80, static_cast<uint8_t>(i), 0x03, 0x04, 0x05, 0x06};
        std::vector<uint8_t> a = announceBytes(upstream, 1);
        suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, member, a.data(),
                                            a.size());
    }
    ASSERT_EQ(suite->rdc.getChainMembers().size(), static_cast<size_t>(MAX_CHAIN_MEMBERS));

    // One past the cap, on an upstream no existing member claims (so eviction
    // cannot free a slot for it).
    const uint8_t overflowMember[6] = {0xFE, 0x02, 0x03, 0x04, 0x05, 0x06};
    const uint8_t freeUpstream[6] = {0xFD, 0x02, 0x03, 0x04, 0x05, 0x06};
    std::vector<uint8_t> a = announceBytes(freeUpstream, 1);
    suite->transport()->deliverIncoming(PktType::CONNECTION_ANNOUNCE, overflowMember, a.data(),
                                        a.size());

    std::vector<std::array<uint8_t, 6>> members = suite->rdc.getChainMembers();
    EXPECT_EQ(members.size(), static_cast<size_t>(MAX_CHAIN_MEMBERS));
    bool admitted = false;
    for (const auto& m : members) {
        if (memcmp(m.data(), overflowMember, 6) == 0) admitted = true;
    }
    EXPECT_FALSE(admitted);
}

// A full-cap roster travels in one HeadTransfer payload, so a successor inherits
// every member.
inline void rdcHeadTransferCarriesFullCapRoster(RDCHelloTests* suite) {
    connectJack(suite, suite->outJack, SerialIdentifier::OUTPUT_JACK, suite->helloFrame(0xB1));
    ASSERT_EQ(suite->rdc.getChainRole(), ChainRole::HEAD);

    const uint8_t oldHead[6] = {0x77, 0x02, 0x03, 0x04, 0x05, 0x06};
    std::vector<std::pair<std::array<uint8_t, 6>, std::array<uint8_t, 6>>> entries;
    for (uint8_t i = 0; i < MAX_CHAIN_MEMBERS; ++i) {
        std::array<uint8_t, 6> member = {0x40, i, 0x03, 0x04, 0x05, 0x06};
        std::array<uint8_t, 6> upstream = {0x90, i, 0x03, 0x04, 0x05, 0x06};
        entries.push_back({member, upstream});
    }
    std::vector<uint8_t> handoff = headTransferBytes(entries, 5);
    suite->transport()->deliverIncoming(PktType::HEAD_TRANSFER, oldHead, handoff.data(),
                                        handoff.size());

    EXPECT_EQ(suite->rdc.getChainMembers().size(), static_cast<size_t>(MAX_CHAIN_MEMBERS));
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

    suite->overridePublishedHelloState(snapshotHead, /*confirmed=*/true, /*ringClosed=*/true);

    suite->outJack.clearOutput();
    suite->rdc.emitHello();
    const std::string raw = suite->outJack.getOutput();
    EXPECT_EQ(raw.size(), HELLO_FRAME_LEN);
    HelloPayload emitted = parseEmittedHello(raw);
    EXPECT_EQ(0, memcmp(emitted.headMac, snapshotHead, 6));
    EXPECT_EQ(emitted.flags, static_cast<uint8_t>(HELLO_FLAG_CONFIRMED | HELLO_FLAG_RING_CLOSED));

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

    FdnConnectionContext uncabledCtx{};
    uncabledCtx.seqId = 1;
    uncabledCtx.chainRole = 0;
    uncabledCtx.fdn.utcUnixMs = SYNCED_UTC_MS;
    suite->transport()->deliverIncoming(PktType::kFdnConnectionContext, uncabledMac,
                                        reinterpret_cast<const uint8_t*>(&uncabledCtx),
                                        sizeof(uncabledCtx));
    suite->rdc.sync(&suite->device);
    EXPECT_EQ(suite->fakeClock->unixMilliseconds(), 0);

    suite->deliverHello(suite->outJack, suite->helloFrame(0xA1, DeviceType::FDN));
    suite->rdc.sync(&suite->device);

    FdnConnectionContext cabledCtx{};
    cabledCtx.seqId = 2;
    cabledCtx.chainRole = 0;
    cabledCtx.fdn.utcUnixMs = SYNCED_UTC_MS;
    suite->transport()->deliverIncoming(PktType::kFdnConnectionContext, fdnMac,
                                        reinterpret_cast<const uint8_t*>(&cabledCtx),
                                        sizeof(cabledCtx));
    suite->rdc.sync(&suite->device);

    EXPECT_EQ(suite->fakeClock->unixMilliseconds(), SYNCED_UTC_MS);
    EXPECT_EQ(suite->fakeClock->milliseconds(), 5000UL);

    // A 0 timestamp must not overwrite a valid clock.
    FdnConnectionContext unsyncedCtx{};
    unsyncedCtx.seqId = 3;
    unsyncedCtx.chainRole = 0;
    unsyncedCtx.fdn.utcUnixMs = 0;
    suite->transport()->deliverIncoming(PktType::kFdnConnectionContext, fdnMac,
                                        reinterpret_cast<const uint8_t*>(&unsyncedCtx),
                                        sizeof(unsyncedCtx));
    suite->rdc.sync(&suite->device);

    EXPECT_EQ(suite->fakeClock->unixMilliseconds(), SYNCED_UTC_MS);
}

// A four-hop RDN heartbeat can be exactly as long as an FDN context.
// Inject raw wire IDs so changing the enum cannot silently change the test.
TEST_F(RDCHelloTests, onlyFdnWireIdCompletesFdnHandshake) {
    constexpr SerialIdentifier JACK = SerialIdentifier::OUTPUT_JACK;
    const uint8_t peer[] = {0xA1, 2, 3, 4, 5, 6};
    deliverHello(outJack, helloFrame(peer[0], DeviceType::FDN));
    rdc.sync(&device);
    FdnConnectionContext ctx{};
    ctx.seqId = 2;
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&ctx);
    for (int id : {16, 22, 26}) {
        transport()->deliverIncoming(static_cast<PktType>(id), peer, bytes, sizeof(ctx));
        rdc.sync(&device);
        ASSERT_EQ(rdc.getJackStatus(JACK), JackStatus::CONNECTING) << id;
    }
    transport()->deliverIncoming(static_cast<PktType>(27), peer, bytes, sizeof(ctx));
    rdc.sync(&device);
    EXPECT_EQ(rdc.getJackStatus(JACK), JackStatus::CONNECTED);
    EXPECT_EQ(rdc.getPeerDeviceType(JACK), DeviceType::FDN);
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

// The context buffer holds one entry per MAC and kind, so a forged frame of the
// other kind cannot overwrite the real context that beat the HELLO.
inline void rdcForgedContextCannotEvictTheBufferedRealOne(RDCHelloTests* suite) {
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
