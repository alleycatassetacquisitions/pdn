#include "device/drivers/serial-wrapper.hpp"
#include "device/remote-device-coordinator.hpp"
#include "game/quickdraw-states.hpp"
#include "game/quickdraw-resources.hpp"
#include "game/match-manager.hpp"
#include "game/posse-manager.hpp"
#include "game/shootout-manager.hpp"
#include "device/device.hpp"
#include "device/drivers/logger.hpp"
#include "device/animation/idle-animation.hpp"
#include "device/animation/vertical-chase-animation.hpp"
#include "wireless/mac-functions.hpp"
#include "state/connect-state.hpp"
#include <cstring>

Idle::Idle(const GameContext& ctx)
    : TypedState<PDN>(IDLE)
    , remoteDeviceCoordinator(ctx.remoteDeviceCoordinator)
    , player(ctx.player)
    , matchManager(ctx.matchManager)
    , posseManager(ctx.posseManager) {}

Idle::~Idle() {
    player = nullptr;
    matchManager = nullptr;
}

void Idle::onStateMounted(PDN* pdn) {
    matchManager->setDuelInvitationHandler(
    [player = player, posseManager = posseManager](SerialIdentifier jack) {
        if (player->isHunter() || !posseManager->canDuelWithPeer(jack)) return false;
        posseManager->setSoloDuel(isSoloDuelJack(jack, player->isHunter()));
        return true;
    });
    pdn->getWirelessManager()->enablePeerCommsMode();

    AnimationConfig config;

    AnimationBase* animation;
    if(player->isHunter()) {
        animation = new IdleAnimation();
        config.speed = 16;
        config.curve = EaseCurve::LINEAR;
        config.initialState = HUNTER_IDLE_STATE_ALTERNATE;
        config.loopDelayMs = 0;
        config.loop = true;
    } else {
        animation = new VerticalChaseAnimation();
        config.speed = 5;
        config.curve = EaseCurve::ELASTIC;
        config.initialState = BOUNTY_IDLE_STATE;
        config.loopDelayMs = 1500;
        config.loop = true;
    }
    pdn->getLightManager()->startAnimation(animation, config);

    parameterizedCallbackFunction cycleStats = [](void *ctx) {
        Idle* idle = (Idle*)ctx;
        idle->statsIndex++;
        if (idle->statsIndex > idle->statsCount) {
            idle->statsIndex = 0;
        }
        idle->displayIsDirty = true;
    };

    pdn->getPrimaryButton()->setButtonPress(cycleStats, this, ButtonInteraction::CLICK);
    pdn->getSecondaryButton()->setButtonPress(cycleStats, this, ButtonInteraction::CLICK);

    displayIsDirty = true;
}

void Idle::onStateLoop(PDN* pdn) {
    if(displayIsDirty) {
        renderStats(pdn);
        displayIsDirty = false;
    }

    ShootoutManager* shMgr = matchManager->getShootoutManager();
    bool shootoutActive = shMgr && shMgr->active();
    if (matchInitializationTimer.expired() && !matchManager->isMatchReady()) {
        matchManager->clearCurrentMatch();
        matchInitializationTimer.invalidate();
        posseManager->setSoloDuel(false);
        return;
    }
    if (matchManager->getCurrentMatch()) return;
    posseManager->setSoloDuel(false);

    // A single cable cannot close a ring. With two, wait for ring evidence.
    if (shootoutActive || !player->isHunter()) {
        openChain.reset();
        return;
    }
    const std::optional<SerialIdentifier> jack = posseManager->getDuelOpponentJack();
    if (!jack) {
        openChain.reset();
        return;
    }
    const SerialIdentifier otherJack = *jack == SerialIdentifier::INPUT_JACK
                                       ? SerialIdentifier::OUTPUT_JACK
                                       : SerialIdentifier::INPUT_JACK;
    const bool twoCables =
    remoteDeviceCoordinator->getJackStatus(otherJack) != JackStatus::DISCONNECTED;
    if (twoCables && !openChain.heldFor(true, RemoteDeviceCoordinator::RING_EVIDENCE_TIMEOUT_MS))
        return;
    openChain.reset();
    posseManager->setSoloDuel(isSoloDuelJack(*jack, player->isHunter()));
    matchManager->initializeMatch(remoteDeviceCoordinator->getPeerMac(*jack), *jack);
    matchInitializationTimer.setTimer(MATCH_INITIALIZATION_TIMEOUT);
}

void Idle::onStateDismounted(PDN* pdn) {
    matchManager->setDuelInvitationHandler(nullptr);
    ShootoutManager* shMgr = matchManager->getShootoutManager();
    if (!matchManager->isMatchReady() || (shMgr && shMgr->shouldEnterProposal())) {
        matchManager->clearCurrentMatch();
        posseManager->setSoloDuel(false);
    }
    statsIndex = 0;
    openChain.reset();
    matchInitializationTimer.invalidate();
    pdn->getDisplay()->setGlyphMode(FontMode::TEXT);
    pdn->getPrimaryButton()->removeButtonCallbacks();
    pdn->getSecondaryButton()->removeButtonCallbacks();
}

bool Idle::transitionToMatchCountdown() {
    return matchManager->isMatchReady() && !remoteDeviceCoordinator->isInRing();
}

bool Idle::transitionToSupporterReady() {
    // Either side can still be waiting for its ACK while a teammate plugs in.
    return !matchManager->getCurrentMatch() && posseManager->isSupporter();
}

void Idle::renderStats(PDN* pdn) {
    pdn->getDisplay()->invalidateScreen();
    pdn->getDisplay()->drawImage(getImageForAllegiance(player->getAllegiance(), ImageType::IDLE))->render();

    if(statsIndex == 0) {
        pdn->getDisplay()->setGlyphMode(FontMode::TEXT_INVERTED_SMALL)->drawText("Wins",74, 20);
        pdn->getDisplay()->setGlyphMode(FontMode::TEXT_INVERTED_LARGE)->drawText(std::to_string(player->getWins()).c_str(), 88, 40);
    } else if(statsIndex == 1) {
        pdn->getDisplay()->setGlyphMode(FontMode::TEXT_INVERTED_SMALL)->drawText("Streak",70, 20);
        pdn->getDisplay()->setGlyphMode(FontMode::TEXT_INVERTED_LARGE)->drawText(std::to_string(player->getStreak()).c_str(), 88, 40);
    } else if(statsIndex == 2) {
        pdn->getDisplay()->setGlyphMode(FontMode::TEXT_INVERTED_SMALL)->drawText("Losses",70, 20);
        pdn->getDisplay()->setGlyphMode(FontMode::TEXT_INVERTED_LARGE)->drawText(std::to_string(player->getLosses()).c_str(), 88, 40);
    } else if(statsIndex == 3) {
        pdn->getDisplay()->setGlyphMode(FontMode::TEXT_INVERTED_SMALL)->drawText("Matches",70, 20);
        pdn->getDisplay()->setGlyphMode(FontMode::TEXT_INVERTED_LARGE)->drawText(std::to_string(player->getMatchesPlayed()).c_str(), 88, 40);
    } else if(statsIndex == 4) {
        pdn->getDisplay()->setGlyphMode(FontMode::TEXT_INVERTED_SMALL)->drawText("Last",70, 20)->drawText("Reaction", 70, 35);
        pdn->getDisplay()->setGlyphMode(FontMode::TEXT_INVERTED_LARGE)->drawText(std::to_string(player->getLastReactionTime()).c_str(), 80, 55);
    } else if(statsIndex == 5) {
        pdn->getDisplay()->setGlyphMode(FontMode::TEXT_INVERTED_SMALL)->drawText("Average",70, 20)->drawText("Reaction", 70, 35);
        pdn->getDisplay()->setGlyphMode(FontMode::TEXT_INVERTED_LARGE)->drawText(std::to_string(player->getAverageReactionTime()).c_str(), 80, 55);
    } else if (statsIndex == 6) {
        size_t sc = posseManager->getSupporterChainPeers().size();
        pdn->getDisplay()->setGlyphMode(FontMode::TEXT_INVERTED_SMALL)->drawText("Posse",70, 20);
        pdn->getDisplay()->setGlyphMode(FontMode::TEXT_INVERTED_LARGE)->drawText(std::to_string(sc).c_str(), 88, 40);
    } else if (statsIndex == 7) {
        int glyph_size = 32;
        pdn->getDisplay()->setGlyphMode(FontMode::SYMBOL_GLYPH)->renderGlyph(player->getSymbol()->getSymbolGlyph(), (int)(64 + (64 - glyph_size)/2), (int)(64 - (64 - glyph_size)/2));
    }

    pdn->getDisplay()->render();
}

bool Idle::transitionToSymbol() {
    return !matchManager->getCurrentMatch() && remoteDeviceCoordinator->getPeerDeviceType(
                                               SerialIdentifier::OUTPUT_JACK) == DeviceType::FDN;
}
