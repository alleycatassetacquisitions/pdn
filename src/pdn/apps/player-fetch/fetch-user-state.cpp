#include "apps/player-fetch/player-fetch-states.hpp"
#include "device/device.hpp"
#include "game/quickdraw-resources.hpp"
#include "alleycat-server/player-api.hpp"
#include "device/drivers/logger.hpp"

static const char TAG[] = "FetchUserState";

FetchUserState::FetchUserState(WirelessManager* wirelessManager, PlayerProvider* playerProvider)
    : TypedState<PDN>(PlayerFetchStateId::FETCH_USER)
    , wirelessManager(wirelessManager)
    , playerProvider(playerProvider) {}

FetchUserState::~FetchUserState() {
    wirelessManager = nullptr;
    playerProvider = nullptr;
}

void FetchUserState::onStateMounted(PDN* pdn) {
    showingFailurePage = false;
    failurePagePending = false;
    transitionToWelcomeState = false;
    transitionToPinEntryState = false;
    showLoadingGlyphs(pdn);
    pinTimeSource = wirelessManager->getPinTimeSource();
    onTimeStatus(pdn, pinTimeSource != nullptr ? pinTimeSource->start()
                                               : PinTimeSource::Status::UNAVAILABLE);
}

void FetchUserState::onStateLoop(PDN* pdn) {
    if (pinTimeSource != nullptr) {
        onTimeStatus(pdn, pinTimeSource->progress());
        return;
    }
    if (failurePagePending) {
        beginFailurePage(pdn);
        failurePagePending = false;
    }

    if (showingFailurePage) {
        failurePageTimer.updateTime();
        if (failurePageTimer.expired()) {
            transitionToPinEntryState = true;
        }
        return;
    }

    fetchTimer.updateTime();
    if (fetchTimer.expired()) {
        LOG_W(TAG, "Device player fetch timed out");
        beginFailurePage(pdn);
    } else if (fetchTimer.isRunning()) {
        if (SimpleTimer::getPlatformClock()->milliseconds() % 50 == 0) {
            showLoadingGlyphs(pdn);
        }
    }
}

void FetchUserState::onTimeStatus(PDN* pdn, PinTimeSource::Status status) {
    if (status == PinTimeSource::Status::WAITING) return;
    pinTimeSource = nullptr;
    if (status == PinTimeSource::Status::READY) {
        fetchDevicePlayer();
    } else {
        LOG_E(TAG, "PIN lookup unavailable without authenticated UTC");
        beginFailurePage(pdn);
    }
}

void FetchUserState::onStateDismounted(PDN* pdn) {
    if (pinTimeSource != nullptr) {
        pinTimeSource->cancel();
        pinTimeSource = nullptr;
    }
    pdn->getWirelessManager()->enablePeerCommsMode();
    pdn->getDisplay()->setGlyphMode(FontMode::TEXT);
    showingFailurePage = false;
    failurePagePending = false;
    transitionToWelcomeState = false;
    transitionToPinEntryState = false;
    fetchTimer.invalidate();
    failurePageTimer.invalidate();
}

void FetchUserState::fetchDevicePlayer() {
    fetchTimer.setTimer(USER_DATA_FETCH_TIMEOUT_MS);
    Player* player = playerProvider->getPlayer();
    PlayerApi::getDevicePlayerByPin(
    wirelessManager, playerProvider->getRegistrationPin(), player,
    [this, player](Player&) {
        LOG_I(TAG, "Fetched device player: %s", player->getServerPlayerName());
        fetchTimer.invalidate();
        transitionToWelcomeState = true;
    },
    [this](const WirelessErrorInfo& error) {
        LOG_E(TAG, "Device player fetch failed: %s (code: %d)", error.message.c_str(),
              static_cast<int>(error.code));
        fetchTimer.invalidate();
        failurePagePending = true;
    });
}

void FetchUserState::beginFailurePage(PDN* pdn) {
    fetchTimer.invalidate();
    showingFailurePage = true;
    failurePageTimer.setTimer(FETCH_FAILURE_PAGE_TIMEOUT_MS);
    showAssetNotFoundPage(pdn);
}

void FetchUserState::showAssetNotFoundPage(PDN* pdn) {
    pdn->getDisplay()->invalidateScreen();
    pdn->getDisplay()
    ->setGlyphMode(FontMode::TEXT)
    ->drawText("Unable to", 12, 26)
    ->drawText("Locate Asset", 0, 42)
    ->render();
}

void FetchUserState::showLoadingGlyphs(PDN* pdn) { renderLoadingScreen(pdn->getDisplay()); }

bool FetchUserState::transitionToWelcome() const { return transitionToWelcomeState; }

bool FetchUserState::transitionToPinEntry() const { return transitionToPinEntryState; }
