#include "game/quickdraw-states.hpp"
#include "device/device.hpp"

ShootoutEliminated::ShootoutEliminated(const GameContext& ctx)
    : TypedState<PDN>(SHOOTOUT_ELIMINATED)
    , shootout(ctx.shootoutManager) {}

void ShootoutEliminated::onStateMounted(PDN* pdn) {
    pdn->getPrimaryButton()->removeButtonCallbacks();
    pdn->getSecondaryButton()->removeButtonCallbacks();
    pdn->getLightManager()->stopAnimation();
    auto* d = pdn->getDisplay();
    d->invalidateScreen()->setGlyphMode(FontMode::TEXT_INVERTED_LARGE);
    d->drawCenteredText("OUT", 20);
    d->setGlyphMode(FontMode::TEXT_INVERTED_SMALL);
    d->drawCenteredText("spectating", 50);
    d->render();
}

void ShootoutEliminated::onStateLoop(PDN* pdn) {
    ShootoutManager::Phase phase = shootout->getPhase();
    if (phase == ShootoutManager::Phase::ENDED) shouldGoToFinalStandings = true;
}

void ShootoutEliminated::onStateDismounted(PDN* pdn) {
    shouldGoToFinalStandings = false;
}

bool ShootoutEliminated::transitionToFinalStandings() const { return shouldGoToFinalStandings; }
