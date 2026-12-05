#pragma once

#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include "apps/player-fetch/player-fetch.hpp"
#include "device/firmware-update-manager.hpp"
#include "device/drivers/native/native-pin-time.hpp"
#include "device-player-codec-tests.hpp"
#include "fake-firmware-store.hpp"
#include "connect-state-callback-tests.hpp"
#include "utility-tests.hpp"
#include "game/player-provider.hpp"

using ::testing::_;
using ::testing::Invoke;
using ::testing::Return;

class PlayerFetchTestSuite : public testing::Test {
public:
    /** Wires mocks and a fake platform clock for PlayerFetch state tests. */
    void SetUp() override {
        fakeClock = new FakePlatformClock();
        SimpleTimer::setPlatformClock(fakeClock);
        fakeClock->setTime(0);

        ON_CALL(*device.mockDisplay, invalidateScreen()).WillByDefault(Return(device.mockDisplay));
        ON_CALL(*device.mockDisplay, drawText(_, _, _)).WillByDefault(Return(device.mockDisplay));
        // Lets a test expect one specific line of text among the others a screen draws.
        EXPECT_CALL(*device.mockDisplay, drawText(_, _, _)).Times(testing::AnyNumber());
        ON_CALL(*device.mockDisplay, setGlyphMode(_)).WillByDefault(Return(device.mockDisplay));
        ON_CALL(*device.mockDisplay, renderGlyph(_, _, _))
        .WillByDefault(Return(device.mockDisplay));
        ON_CALL(*device.mockDisplay, drawButton(_, _, _)).WillByDefault(Return(device.mockDisplay));
        ON_CALL(*device.mockDisplay, render()).WillByDefault(Return());
    }

    /** Restores the platform clock. */
    void TearDown() override {
        SimpleTimer::setPlatformClock(nullptr);
        delete fakeClock;
    }

    FakePlatformClock* fakeClock = nullptr;
    PlayerProvider playerProvider;
    MockDevice device;
    /** Declared after the device and provider it borrows. */
    BandRegistration bandRegistration{device.getRemoteDeviceCoordinator(), &playerProvider};
};

// Returns with ChooseTeam still mounted so callers can check its flags before dismounting.
inline void confirmChooseTeam(PlayerFetchTestSuite* suite, ChooseTeamState* chooseTeam,
                              uint8_t* mac, bool pickBounty) {
    parameterizedCallbackFunction primaryPress = nullptr;
    void* primaryCtx = nullptr;
    parameterizedCallbackFunction secondaryPress = nullptr;
    void* secondaryCtx = nullptr;
    ON_CALL(*suite->device.mockPeerComms, getMacAddress()).WillByDefault(Return(mac));
    ON_CALL(*suite->device.mockPrimaryButton, setButtonPress(_, _, _))
    .WillByDefault(Invoke([&](parameterizedCallbackFunction fn, void* ctx, ButtonInteraction) {
        primaryPress = fn;
        primaryCtx = ctx;
    }));
    ON_CALL(*suite->device.mockSecondaryButton, setButtonPress(_, _, _))
    .WillByDefault(Invoke([&](parameterizedCallbackFunction fn, void* ctx, ButtonInteraction) {
        secondaryPress = fn;
        secondaryCtx = ctx;
    }));
    mountState(chooseTeam, &suite->device);
    ASSERT_NE(primaryPress, nullptr);
    ASSERT_NE(secondaryPress, nullptr);
    if (pickBounty) {
        primaryPress(primaryCtx);
    }
    EXPECT_FALSE(chooseTeam->transitionToWelcome());
    secondaryPress(secondaryCtx);
}

inline void chooseTeamTestIdentityRegistersMacPlayerAndEntersWelcome(PlayerFetchTestSuite* suite) {
    uint8_t mac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x07};
    ChooseTeamState chooseTeam(&suite->playerProvider, true);
    confirmChooseTeam(suite, &chooseTeam, mac, true);

    Player* player = suite->playerProvider.getPlayer();
    EXPECT_TRUE(chooseTeam.transitionToWelcome());
    EXPECT_TRUE(player->hasRegistrationProfile());
    EXPECT_EQ(player->getServerPlayerId(), Player::testPlayerIdFromMac(mac));
    EXPECT_FALSE(player->isHunter());
    EXPECT_STREQ(player->getServerPlayerName(), "Test");
    EXPECT_FALSE(player->hasTeam());

    dismountState(&chooseTeam, &suite->device);
    EXPECT_FALSE(chooseTeam.transitionToWelcome());
}

inline void chooseTeamDemoKeepsNilPlayerId(PlayerFetchTestSuite* suite) {
    uint8_t mac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x07};
    ChooseTeamState chooseTeam(&suite->playerProvider, false);
    confirmChooseTeam(suite, &chooseTeam, mac, false);

    Player* player = suite->playerProvider.getPlayer();
    EXPECT_TRUE(chooseTeam.transitionToWelcome());
    EXPECT_TRUE(player->getServerPlayerId().isZero());
    EXPECT_TRUE(player->isHunter());
    EXPECT_STREQ(player->getServerPlayerName(), "Demo");

    dismountState(&chooseTeam, &suite->device);
    EXPECT_FALSE(chooseTeam.transitionToWelcome());
}

inline void pinEntryHoldStartsFirmwareUpdateAndReturnsToPinEntry(PlayerFetchTestSuite* suite) {
    FakeFirmwareStore store;
    FirmwareUpdateManager manager(suite->device.mockPeerComms, &store);
    suite->device.firmwareUpdateManager = &manager;
    PlayerFetchApp app(&manager, &suite->playerProvider, &suite->bandRegistration,
                       suite->device.getRemoteDeviceCoordinator(), false);
    suite->device.loadAppConfig({{StateId(PLAYER_FETCH_APP_ID), &app}},
                                StateId(PLAYER_FETCH_APP_ID));
    suite->fakeClock->advance(PLAYER_FETCH_FIRMWARE_HOLD_MS);
    ON_CALL(*suite->device.mockSecondaryButton, longPressedMillis())
    .WillByDefault(Return(PLAYER_FETCH_FIRMWARE_HOLD_MS));
    suite->device.loop();
    EXPECT_EQ(app.getCurrentState()->getStateId(), PlayerFetchStateId::FIRMWARE_UPDATE);

    // With no readable running image, there is nothing to seed.
    suite->device.loop();
    EXPECT_EQ(app.getCurrentState()->getStateId(), PlayerFetchStateId::PIN_ENTRY);
    suite->device.loadAppConfig({}, StateId(-1));
    suite->device.firmwareUpdateManager = nullptr;
}

inline void welcomeShowsPlayerNameThenHandsOff(PlayerFetchTestSuite* suite) {
    suite->playerProvider.getPlayer()->applyRegistrationProfile(UUIDBytes(), "Demo", Team(), {});
    EXPECT_CALL(*suite->device.mockDisplay, drawText(testing::StrEq("Welcome"), _, _));
    EXPECT_CALL(*suite->device.mockDisplay, drawText(testing::StrEq("Demo"), _, _));
    PlayerFetchWelcome welcome(&suite->playerProvider);
    mountState(&welcome, &suite->device);
    suite->fakeClock->advance(WELCOME_MESSAGE_TIMEOUT_MS);
    welcome.onStateLoop(&suite->device);
    EXPECT_FALSE(welcome.transitionToAwaken());
    suite->fakeClock->advance(1);
    welcome.onStateLoop(&suite->device);
    EXPECT_TRUE(welcome.transitionToAwaken());
    dismountState(&welcome, &suite->device);
    EXPECT_FALSE(welcome.transitionToAwaken());
}

TEST_F(PlayerFetchTestSuite, PinReplyAfterDeadlineDoesNotInstallDecodedIdentity) {
    NativePinTime pinTime;
    device.wirelessManager->setPinTimeSource(&pinTime);
    HttpSuccessCallback answer;
    ON_CALL(*device.mockHttpClient, queueRequest(_))
    .WillByDefault(Invoke([&answer](HttpRequest&& request) {
        answer = std::move(request.onSuccess);
        return true;
    }));
    FetchPinState lookup(&playerProvider);
    lookup.setPin("0010");
    mountState(&lookup, &device);
    ASSERT_TRUE(answer);
    fakeClock->advance(25001);
    answer(encodeTestPlayer(uuidWireBytes(TEST_PLAYER_ID), "Late name"));
    lookup.onStateLoop(&device);
    EXPECT_FALSE(lookup.transitionToWelcome());
    EXPECT_FALSE(playerProvider.hasPlayer());
    dismountState(&lookup, &device);
}
