#include "game/quickdraw-states.hpp"
#include "game/match-manager.hpp"
#include "device/device.hpp"

#define MATCH_PUSHED_TAG "MATCH_PUSHED"

MatchPushed::MatchPushed(const GameContext& ctx)
    : ConnectState<PDN>(ctx.remoteDeviceCoordinator, MATCH_PUSHED)
    , player(ctx.player)
    , matchManager(ctx.matchManager) {}

MatchPushed::~MatchPushed() {
    LOG_I(MATCH_PUSHED_TAG, "MatchPushed state destroyed");
    this->player = nullptr;
    this->matchManager = nullptr;
}

void MatchPushed::onStateMounted(PDN* pdn) {
    LOG_I(MATCH_PUSHED_TAG, "MatchPushed state mounted");

    pdn->getPrimaryButton()->removeButtonCallbacks();
    pdn->getSecondaryButton()->removeButtonCallbacks();

    gracePeriodTimer.setTimer(MATCH_RESULT_GRACE_PERIOD);

    pdn->getHaptics()->setIntensity(0);
}

void MatchPushed::onStateLoop(PDN* pdn) { gracePeriodTimer.updateTime(); }

void MatchPushed::onStateDismounted(PDN* pdn) {
    LOG_I(MATCH_PUSHED_TAG, "MatchPushed state dismounted");

    gracePeriodTimer.invalidate();
}

bool MatchPushed::isPrimaryRequired() { return player->isHunter(); }

bool MatchPushed::isAuxRequired() { return !player->isHunter(); }

bool MatchPushed::transitionToMatchResult() {
    // The peer can settle the draw while we are still waiting for its draw packet.
    ShootoutManager* shootout = matchManager->getShootoutManager();
    if (shootout && shootout->active() && !shootout->currentDrawMounted()) return true;
    return matchManager->matchResultsAreIn() || gracePeriodTimer.expired();
}