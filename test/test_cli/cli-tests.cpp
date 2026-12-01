//
// CLI Test Entry Point
// Run with: pio test -e native_cli
//

#include <gtest/gtest.h>
#include <gmock/gmock.h>
#include <ArduinoJson.h>

#include "wireless/remote-player-manager.hpp"

// CLI-specific test headers
#include "cli-broker-tests.hpp"
#include "cli-http-server-tests.hpp"
#include "native-driver-tests.hpp"

// ============================================
// SERIAL CABLE BROKER TESTS
// ============================================

TEST_F(SerialCableBrokerTestSuite, ConnectHunterToBounty) {
    serialBrokerConnectHunterToBounty(this);
}

TEST_F(SerialCableBrokerTestSuite, DisconnectClearsConnection) {
    serialBrokerDisconnectClearsConnection(this);
}

TEST_F(SerialCableBrokerTestSuite, DoubleConnectionIdempotent) {
    serialBrokerDoubleConnectionIdempotent(this);
}

TEST_F(SerialCableBrokerTestSuite, InvalidDeviceReturnsFalse) {
    serialBrokerInvalidDeviceReturnsFalse(this);
}

// ============================================
// NATIVE PEER BROKER TESTS
// ============================================

TEST_F(NativePeerBrokerTestSuite, UnicastDelivery) {
    peerBrokerUnicastDelivery(this);
}

TEST_F(NativePeerBrokerTestSuite, BroadcastExcludesSender) {
    peerBrokerBroadcastExcludesSender(this);
}

TEST_F(NativePeerBrokerTestSuite, PeerRegistration) {
    peerBrokerPeerRegistration(this);
}

TEST_F(NativePeerBrokerTestSuite, UniqueMacGeneration) {
    peerBrokerUniqueMacGeneration(this);
}

TEST_F(NativePeerBrokerTestSuite, DisabledPeerNoReceive) { peerBrokerDisabledPeerNoReceive(this); }

// ============================================
// MOCK HTTP SERVER TESTS
// ============================================

TEST_F(MockHttpServerTestSuite, GetPlayerReturnsCorrectData) {
    httpServerGetDevicePlayerByPinReturnsData(this);
}

TEST_F(MockHttpServerTestSuite, GetPlayerReturnsDefaults) {
    httpServerGetDevicePlayerByPinReturns404(this);
}

TEST_F(MockHttpServerTestSuite, PutMatchesAccepts) {
    httpServerPutMatchesAccepts(this);
}

TEST_F(MockHttpServerTestSuite, UnknownEndpointReturns404) {
    httpServerUnknownEndpointReturns404(this);
}

TEST_F(MockHttpServerTestSuite, TracksHistory) {
    httpServerTracksHistory(this);
}

TEST_F(MockHttpServerTestSuite, OfflineModeSimulation) {
    httpServerOfflineModeSimulation(this);
}

TEST_F(MockHttpServerTestSuite, ClearHistory) {
    httpServerClearHistory(this);
}

TEST_F(MockHttpServerTestSuite, DeviceLogsReturns204) {
    httpServerDeviceLogsReturns204(this);
}

TEST_F(MockHttpServerTestSuite, DeviceLogsEmptyBodyReturns400) {
    httpServerDeviceLogsEmptyBodyReturns400(this);
}

// ============================================
// NATIVE HTTP CLIENT DRIVER TESTS
// ============================================

TEST_F(NativeHttpClientDriverTestSuite, ProcessesRequests) {
    httpClientProcessesRequests(this);
}

TEST_F(NativeHttpClientDriverTestSuite, DisconnectFailsQueuedRequests) {
    httpClientDisconnectFailsQueuedRequests(this);
}

TEST_F(NativeHttpClientDriverTestSuite, HandlesOfflineServer) {
    httpClientHandlesOfflineServer(this);
}

TEST_F(NativeHttpClientDriverTestSuite, TracksHistory) {
    httpClientTracksHistory(this);
}

TEST_F(NativeHttpClientDriverTestSuite, DisabledMockServerFails) {
    httpClientDisabledMockServerFails(this);
}

TEST_F(NativeHttpClientDriverTestSuite, UploadsEncodedCrashLog) {
    httpClientUploadsEncodedCrashLog(this);
}

// ============================================
// NATIVE SERIAL DRIVER TESTS
// ============================================

TEST_F(NativeSerialDriverTestSuite, OutputBufferMaxSize) {
    serialDriverOutputBufferMaxSize(this);
}

TEST_F(NativeSerialDriverTestSuite, InputQueueFIFO) {
    serialDriverInputQueueFIFO(this);
}

TEST_F(NativeSerialDriverTestSuite, AvailableForWrite) {
    serialDriverAvailableForWrite(this);
}

TEST_F(NativeSerialDriverTestSuite, TracksHistory) {
    serialDriverTracksHistory(this);
}

TEST_F(NativeSerialDriverTestSuite, ClearOutput) {
    serialDriverClearOutput(this);
}

TEST_F(NativeSerialDriverTestSuite, CallbackInvoked) {
    serialDriverCallbackInvoked(this);
}

TEST_F(NativeSerialDriverTestSuite, StripsFraming) {
    serialDriverStripsFraming(this);
}

// ============================================
// NATIVE PEER COMMS DRIVER TESTS
// ============================================

TEST_F(NativePeerCommsDriverTestSuite, TracksHistory) {
    peerCommsTracksHistory(this);
}

TEST_F(NativePeerCommsDriverTestSuite, StateString) {
    peerCommsStateString(this);
}

TEST_F(NativePeerCommsDriverTestSuite, MacString) {
    peerCommsMacString(this);
}

TEST_F(NativePeerCommsDriverTestSuite, CannotSendWhenDisabled) {
    peerCommsCannotSendWhenDisabled(this);
}

TEST_F(NativePeerCommsDriverTestSuite, HandlerRegistration) {
    peerCommsHandlerRegistration(this);
}

// ============================================
// NATIVE BUTTON DRIVER TESTS
// ============================================

TEST_F(NativeButtonDriverTestSuite, CallbackExecution) {
    buttonDriverCallbackExecution(this);
}

TEST_F(NativeButtonDriverTestSuite, ParameterizedCallback) {
    buttonDriverParameterizedCallback(this);
}

TEST_F(NativeButtonDriverTestSuite, RemoveCallbacks) {
    buttonDriverRemoveCallbacks(this);
}

// ============================================
// NATIVE LIGHT STRIP DRIVER TESTS
// ============================================

TEST_F(NativeLightStripDriverTestSuite, SetAndGet) {
    lightStripSetAndGet(this);
}

TEST_F(NativeLightStripDriverTestSuite, Clear) {
    lightStripClear(this);
}

TEST_F(NativeLightStripDriverTestSuite, BrightnessFloor) {
    lightStripBrightnessFloor(this);
}

TEST_F(NativeLightStripDriverTestSuite, GlobalBrightness) {
    lightStripGlobalBrightness(this);
}

// ============================================
// NATIVE DISPLAY DRIVER TESTS - Old Behavior
// ============================================

TEST_F(NativeDisplayDriverTestSuite, DrawTextAddsToHistory) {
    displayDriverDrawTextAddsToHistory(this);
}

TEST_F(NativeDisplayDriverTestSuite, DrawTextPositionedAddsToHistory) {
    displayDriverDrawTextPositionedAddsToHistory(this);
}

TEST_F(NativeDisplayDriverTestSuite, DrawButtonAddsToHistory) {
    displayDriverDrawButtonAddsToHistory(this);
}

TEST_F(NativeDisplayDriverTestSuite, InvalidateScreenClearsBuffer) {
    displayDriverInvalidateScreenClearsBuffer(this);
}

TEST_F(NativeDisplayDriverTestSuite, TextHistoryMaxSize) {
    displayDriverTextHistoryMaxSize(this);
}

TEST_F(NativeDisplayDriverTestSuite, TextHistoryNoDuplicates) {
    displayDriverTextHistoryNoDuplicates(this);
}

TEST_F(NativeDisplayDriverTestSuite, DrawTextRendersToBuffer) {
    displayDriverDrawTextRendersToBuffer(this);
}

TEST_F(NativeDisplayDriverTestSuite, MethodChainingWorks) {
    displayDriverMethodChainingWorks(this);
}

TEST_F(NativeDisplayDriverTestSuite, FontModeTracking) {
    displayDriverFontModeTracking(this);
}

// ============================================
// NATIVE DISPLAY DRIVER TESTS - XBM & Mirror
// ============================================

TEST_F(NativeDisplayDriverTestSuite, XBMDecoding) {
    displayDriverXBMDecoding(this);
}

TEST_F(NativeDisplayDriverTestSuite, FullWhiteImage) {
    displayDriverFullWhiteImage(this);
}

TEST_F(NativeDisplayDriverTestSuite, ImageOffset) {
    displayDriverImageOffset(this);
}

TEST_F(NativeDisplayDriverTestSuite, ImageSentinelPosition) {
    displayDriverImageSentinelPosition(this);
}

TEST_F(NativeDisplayDriverTestSuite, ImageExplicitPosition) {
    displayDriverImageExplicitPosition(this);
}

TEST_F(NativeDisplayDriverTestSuite, NullImageSafety) {
    displayDriverNullImageSafety(this);
}

TEST_F(NativeDisplayDriverTestSuite, DoubleDrawImage) {
    displayDriverDoubleDrawImage(this);
}

TEST_F(NativeDisplayDriverTestSuite, DrawImageThenText) {
    displayDriverDrawImageThenText(this);
}

TEST_F(NativeDisplayDriverTestSuite, RenderToAsciiDimensions) {
    displayDriverRenderToAsciiDimensions(this);
}

TEST_F(NativeDisplayDriverTestSuite, RenderToAsciiContent) {
    displayDriverRenderToAsciiContent(this);
}

TEST_F(NativeDisplayDriverTestSuite, RenderToAsciiFullBlock) {
    displayDriverRenderToAsciiFullBlock(this);
}

// ============================================
// NATIVE DISPLAY DRIVER TESTS - Braille
// ============================================

TEST_F(NativeDisplayDriverTestSuite, RenderToBrailleDimensions) {
    displayDriverRenderToBrailleDimensions(this);
}

TEST_F(NativeDisplayDriverTestSuite, RenderToBrailleBlank) {
    displayDriverRenderToBrailleBlank(this);
}

TEST_F(NativeDisplayDriverTestSuite, RenderToBrailleContent) {
    displayDriverRenderToBrailleContent(this);
}

TEST_F(NativeDisplayDriverTestSuite, RenderToBrailleFullBlock) {
    displayDriverRenderToBrailleFullBlock(this);
}

TEST_F(NativeDisplayDriverTestSuite, RenderToBrailleDotMapping) {
    displayDriverRenderToBrailleDotMapping(this);
}

// ============================================
// CLI DISPLAY COMMAND TESTS
// ============================================

TEST_F(CliDisplayCommandTestSuite, MirrorToggle) {
    cliCommandMirrorToggle(this);
}

TEST_F(CliDisplayCommandTestSuite, MirrorOnOff) {
    cliCommandMirrorOnOff(this);
}

TEST_F(CliDisplayCommandTestSuite, CaptionsToggle) {
    cliCommandCaptionsToggle(this);
}

TEST_F(CliDisplayCommandTestSuite, CaptionsOnOff) {
    cliCommandCaptionsOnOff(this);
}

TEST_F(CliDisplayCommandTestSuite, CaptionsAlias) {
    cliCommandCaptionsAlias(this);
}

TEST_F(CliDisplayCommandTestSuite, DisplayOn) {
    cliCommandDisplayOn(this);
}

TEST_F(CliDisplayCommandTestSuite, DisplayOff) {
    cliCommandDisplayOff(this);
}

TEST_F(CliDisplayCommandTestSuite, DisplayToggleBothOff) {
    cliCommandDisplayToggleBothOff(this);
}

TEST_F(CliDisplayCommandTestSuite, DisplayToggleBothOn) {
    cliCommandDisplayToggleBothOn(this);
}

TEST_F(CliDisplayCommandTestSuite, DisplayToggleDisagree) {
    cliCommandDisplayToggleDisagree(this);
}

TEST_F(CliDisplayCommandTestSuite, DisplayToggleDisagreeReverse) {
    cliCommandDisplayToggleDisagreeReverse(this);
}

TEST_F(CliDisplayCommandTestSuite, DisplayAlias) {
    cliCommandDisplayAlias(this);
}

// ============================================
// CLI ROLE COMMAND TESTS
// ============================================

TEST_F(CliRoleCommandTestSuite, ShowsSelectedDevice) {
    cliRoleCommandShowsSelectedDevice(this);
}

TEST_F(CliRoleCommandTestSuite, ShowsSpecificDevice) {
    cliRoleCommandShowsSpecificDevice(this);
}

TEST_F(CliRoleCommandTestSuite, ShowsAllDevices) {
    cliRoleCommandShowsAllDevices(this);
}

TEST_F(CliRoleCommandTestSuite, AliasWorks) {
    cliRoleCommandAliasWorks(this);
}

TEST_F(CliRoleCommandTestSuite, InvalidDevice) {
    cliRoleCommandInvalidDevice(this);
}

TEST_F(CliRoleCommandTestSuite, NoDevices) {
    cliRoleCommandNoDevices(this);
}

// ============================================
// CLI COMMAND / REBOOT TESTS
// ============================================

TEST_F(CliCommandTestSuite, MockHttpFetchTransitions) {
    cliDeviceMockHttpFetchTransitions(this);
}

TEST_F(CliCommandTestSuite, RebootResetsState) {
    cliCommandRebootResetsState(this);
}

TEST_F(CliCommandTestSuite, RebootFromLaterState) {
    cliCommandRebootFromLaterState(this);
}

TEST_F(CliCommandTestSuite, RebootClearsHistory) {
    cliCommandRebootClearsHistory(this);
}

TEST(OfflinePlay, DemoCanDuelAndKeepBothRecordsWithoutHttpOrFdn) {
    class SimulationClock : public PlatformClock {
    public:
        /** Drives both devices and the radio from the same monotonic time. */
        unsigned long milliseconds() override { return now; }
        unsigned long now = 1000;
    } clock;
    struct Devices {
        Devices() {
            entries[0] = cli::DeviceFactory::createDevice(0, true);
            entries[1] = cli::DeviceFactory::createDevice(1, false);
        }
        ~Devices() {
            for (cli::DeviceInstance& device : entries) {
                cli::DeviceFactory::destroyDevice(device);
            }
            SimpleTimer::setPlatformClock(nullptr);
        }
        cli::DeviceInstance entries[2];
    };
    SimpleTimer::setPlatformClock(&clock);
    IdGenerator::initialize(clock.now);
    Devices devices;
    for (cli::DeviceInstance& device : devices.entries) {
        device.httpClientDriver->setMockServerEnabled(false);
        device.httpClientDriver->disconnect();
        device.pdn->setActiveApp(StateId(PLAYER_FETCH_APP_ID));
        for (int digit = 0; digit < 4; ++digit) {
            device.secondaryButtonDriver->execCallback(ButtonInteraction::CLICK);
            device.pdn->loop();
        }
        ASSERT_EQ(device.getCurrentState()->getStateId(), PlayerFetchStateId::CHOOSE_TEAM);
    }
    devices.entries[1].primaryButtonDriver->execCallback(ButtonInteraction::CLICK);
    for (cli::DeviceInstance& device : devices.entries) {
        device.secondaryButtonDriver->execCallback(ButtonInteraction::CLICK);
        device.pdn->loop();
        ASSERT_EQ(device.getCurrentState()->getStateId(), PlayerFetchStateId::WELCOME);
        ASSERT_TRUE(device.player->getServerPlayerId().isZero());
    }
    ASSERT_TRUE(cli::SerialCableBroker::getInstance().connect(0, 1));
    for (int tick = 0; tick < 20000; ++tick) {
        clock.now += 5;
        NativePeerBroker::getInstance().deliverPackets();
        cli::SerialCableBroker::getInstance().transferData();
        bool bothSleeping = true;
        for (cli::DeviceInstance& device : devices.entries) {
            // Native devices do not spawn the firmware's HELLO task.
            device.pdn->getRemoteDeviceCoordinator()->emitHello();
            device.pdn->loop();
            ASSERT_EQ(device.peerCommsDriver->getPeerCommsState(), PeerCommsState::ENABLED);
            const int state = device.getCurrentState()->getStateId();
            MatchManager* matchManager = device.gameSession->getContext().matchManager;
            if (state == MATCH && !matchManager->getHasPressedButton()) {
                device.primaryButtonDriver->execCallback(ButtonInteraction::PRESS);
            }
            bothSleeping &= state == SLEEP;
        }
        if (bothSleeping) break;
    }
    JsonDocument matches[2];
    for (int index = 0; index < 2; ++index) {
        cli::DeviceInstance& device = devices.entries[index];
        ASSERT_EQ(device.getCurrentState()->getStateId(), SLEEP);
        EXPECT_EQ(device.peerCommsDriver->getPeerCommsState(), PeerCommsState::ENABLED);
        const std::string local = device.gameSession->getContext().matchManager->toJson();
        ASSERT_FALSE(deserializeJson(matches[index], local));
        ASSERT_EQ(matches[index]["matches"].size(), 1u);
    }
    const std::string matchId = matches[0]["matches"][0]["match_id"] | "";
    EXPECT_EQ(matchId.size(), IdGenerator::UUID_STRING_LENGTH);
    EXPECT_EQ(matchId, matches[1]["matches"][0]["match_id"] | "");

    NativePeerCommsDriver fdnRadio("optional-fdn");
    fdnRadio.initialize();
    fdnRadio.enable();
    RemotePlayerManager beacon(&fdnRadio);
    Player deskPlayer;
    char deskId[] = "desk";
    deskPlayer.setUserID(deskId);
    beacon.StartBroadcastingPlayerInfo(&deskPlayer, 12000);
    NativePeerBroker::getInstance().deliverPackets();
    for (cli::DeviceInstance& device : devices.entries) {
        device.pdn->loop();
        bool heardDesk = false;
        for (const PacketHistoryEntry& packet : device.peerCommsDriver->getPacketHistory()) {
            heardDesk |= !packet.isSent && packet.packetType == PktType::kPlayerInfoBroadcast &&
                         packet.srcMac == fdnRadio.getMacString();
        }
        EXPECT_TRUE(heardDesk);
        EXPECT_EQ(device.gameSession->getContext().matchManager->getStoredMatchCount(), 1u);
    }
    NativePeerBroker::getInstance().deliverPackets();
}

// ============================================
// MAIN
// ============================================

int main(int argc, char **argv) {
    ::testing::InitGoogleMock(&argc, argv);
    return RUN_ALL_TESTS();
}
