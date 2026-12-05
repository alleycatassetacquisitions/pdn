#include "apps/player-fetch/player-fetch-states.hpp"

FetchUserState::FetchUserState(BandRegistration* bandRegistration)
    : TypedState<PDN>(PlayerFetchStateId::FETCH_USER)
    , bandRegistration(bandRegistration) {}

void FetchUserState::onStateMounted(PDN* pdn) { renderLoadingScreen(pdn->getDisplay()); }

void FetchUserState::onStateLoop(PDN* pdn) {
    if (failurePageTimer.isRunning()) {
        transitionToAwaitBandState = failurePageTimer.expired();
        return;
    }
    bandRegistration->sync();
    if (bandRegistration->apply()) {
        transitionToWelcomeState = true;
    } else if (bandRegistration->hasFailed()) {
        failurePageTimer.setTimer(FETCH_FAILURE_PAGE_TIMEOUT_MS);
        pdn->getDisplay()
        ->invalidateScreen()
        ->setGlyphMode(FontMode::TEXT)
        ->drawText("Unable to", 12, 26)
        ->drawText("Locate Asset", 0, 42)
        ->render();
    } else if (SimpleTimer::getPlatformClock()->milliseconds() % 50 == 0) {
        renderLoadingScreen(pdn->getDisplay());
    }
}

void FetchUserState::onStateDismounted(PDN* pdn) {
    bandRegistration->close();
    pdn->getDisplay()->setGlyphMode(FontMode::TEXT);
    transitionToWelcomeState = false;
    transitionToAwaitBandState = false;
    failurePageTimer.invalidate();
}

bool FetchUserState::transitionToWelcome() const { return transitionToWelcomeState; }

bool FetchUserState::transitionToAwaitBand() const { return transitionToAwaitBandState; }
