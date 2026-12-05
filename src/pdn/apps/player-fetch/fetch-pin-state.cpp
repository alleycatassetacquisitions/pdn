#include "apps/player-fetch/player-fetch-states.hpp"
#include "alleycat-server/player-api.hpp"
#include "device/drivers/logger.hpp"

namespace {
constexpr char TAG[] = "FetchPinState";
// Leave time for Wi-Fi association and HTTPS once UTC is authenticated.
constexpr unsigned long PIN_LOOKUP_TIMEOUT_MS = 25000;
}  // namespace

FetchPinState::FetchPinState(PlayerProvider* playerProvider)
    : TypedState<PDN>(PlayerFetchStateId::FETCH_PIN)
    , playerProvider(playerProvider) {}

void FetchPinState::setPin(const char* submittedPin) { pin = submittedPin; }

void FetchPinState::onStateMounted(PDN* pdn) {
    renderLoadingScreen(pdn->getDisplay());
    pinTimeSource = pdn->getWirelessManager()->getPinTimeSource();
    onTimeStatus(pdn, pinTimeSource != nullptr ? pinTimeSource->start()
                                               : PinTimeSource::Status::UNAVAILABLE);
}

void FetchPinState::onTimeStatus(PDN* pdn, PinTimeSource::Status status) {
    if (status == PinTimeSource::Status::WAITING) return;
    pinTimeSource = nullptr;
    if (status == PinTimeSource::Status::READY) {
        fetchDevicePlayer(pdn);
    } else {
        LOG_E(TAG, "PIN lookup unavailable without authenticated UTC");
        pin.clear();
    }
}

void FetchPinState::fetchDevicePlayer(PDN* pdn) {
    fetchTimer.setTimer(PIN_LOOKUP_TIMEOUT_MS);
    PlayerApi::getDevicePlayerByPin(
    pdn->getWirelessManager(), pin, foundPlayer,
    [this]() {
        profileDecoded = fetchTimer.isRunning() && !fetchTimer.expired();
        fetchTimer.invalidate();
    },
    [this](const WirelessErrorInfo& error) {
        // Disconnect also completes dropped requests, after the lookup has stopped waiting.
        if (fetchTimer.isRunning()) {
            LOG_E(TAG, "PIN lookup failed (code %d, HTTP %d)", static_cast<int>(error.code),
                  error.httpStatus);
            fetchTimer.invalidate();
        }
    });
    pin.clear();
}

void FetchPinState::onStateLoop(PDN* pdn) {
    if (pinTimeSource != nullptr) {
        onTimeStatus(pdn, pinTimeSource->progress());
        return;
    }
    if (failurePageTimer.isRunning()) {
        transitionToPinEntryState = failurePageTimer.expired();
        return;
    }
    if (fetchTimer.isRunning() && !fetchTimer.expired()) return;

    if (fetchTimer.isRunning()) {
        LOG_E(TAG, "PIN lookup timed out");
        fetchTimer.invalidate();
    }
    // Applying the profile advertises the new identity over ESP-NOW.
    pdn->getWirelessManager()->enablePeerCommsMode();
    if (profileDecoded) {
        Player* player = playerProvider->getPlayer();
        player->applyRegistrationProfile(
        foundPlayer.getServerPlayerId(), foundPlayer.getServerPlayerName(),
        foundPlayer.getRegistrationTeam(), foundPlayer.getRegistrationAffiliations());
        player->applyRngSeedFromServerPlayerId();
        transitionToWelcomeState = true;
        return;
    }

    failurePageTimer.setTimer(FETCH_FAILURE_PAGE_TIMEOUT_MS);
    pdn->getDisplay()
    ->invalidateScreen()
    ->setGlyphMode(FontMode::TEXT)
    ->drawText("PIN lookup", 12, 26)
    ->drawText("failed", 30, 42)
    ->render();
}

void FetchPinState::onStateDismounted(PDN* pdn) {
    if (pinTimeSource != nullptr) {
        pinTimeSource->cancel();
        pinTimeSource = nullptr;
    }
    pin.clear();
    fetchTimer.invalidate();
    pdn->getWirelessManager()->enablePeerCommsMode();
    pdn->getDisplay()->setGlyphMode(FontMode::TEXT);
    foundPlayer.clearRegistrationProfile();
    failurePageTimer.invalidate();
    profileDecoded = false;
    transitionToWelcomeState = false;
    transitionToPinEntryState = false;
}

bool FetchPinState::transitionToWelcome() const { return transitionToWelcomeState; }

bool FetchPinState::transitionToPinEntry() const { return transitionToPinEntryState; }
