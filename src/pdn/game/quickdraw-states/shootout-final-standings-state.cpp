#include "game/quickdraw-states.hpp"
#include "device/device.hpp"
#include <cstdio>
#include <cstring>

ShootoutFinalStandings::ShootoutFinalStandings(const GameContext& ctx)
    : TypedState<PDN>(SHOOTOUT_FINAL_STANDINGS)
    , shootoutManager(ctx.shootoutManager)
    , remoteDeviceCoordinator(ctx.remoteDeviceCoordinator) {}

void ShootoutFinalStandings::onStateMounted(PDN* pdn) {
    pdn->getLightManager()->stopAnimation();
    const std::array<uint8_t, 6> winner = shootoutManager->getTournamentWinner();
    const uint8_t* selfMac = pdn->getWirelessManager()->getMacAddress();
    bool iWon = selfMac && memcmp(winner.data(), selfMac, 6) == 0;
    std::string winnerName = shootoutManager->getNameForMac(winner.data());
    const char* header = iWon ? "VICTORY" : "DEFEAT";
    auto* d = pdn->getDisplay();
    d->invalidateScreen()->setGlyphMode(FontMode::TEXT_INVERTED_LARGE);
    d->drawCenteredText(header, 20);
    d->setGlyphMode(FontMode::TEXT_INVERTED_SMALL);
    d->drawCenteredText("winner:", 40);
    d->drawCenteredText(winnerName.c_str(), 55);
    d->render();
}

void ShootoutFinalStandings::onStateLoop(PDN* pdn) {
    if (remoteDeviceCoordinator && !remoteDeviceCoordinator->isInRing()) {
        shouldGoToSleep_ = true;
    }
}

void ShootoutFinalStandings::onStateDismounted(PDN* pdn) {
    // Held until the screen is done with them: the winner's MAC and the name
    // table this screen reads outlive the final match, and shouldEnterProposal
    // refuses any phase but IDLE, so the next ring cannot propose until this runs.
    if (shootoutManager) shootoutManager->resetToIdle();
    shouldGoToSleep_ = false;
}

bool ShootoutFinalStandings::isTerminalState() { return false; }

bool ShootoutFinalStandings::transitionToSleep() { return shouldGoToSleep_; }
