#include "apps/data-pet/data-pet-session.hpp"
#include "device/fdn.hpp"
#include "device/animation/fdn-player-detected-animation.hpp"

#include <cstring>
#include <random>

// ── DataPetFx ───────────────────────────────────────────────────────────────

void DataPetFx::pulse(FDN* fdn, uint8_t r, uint8_t g, uint8_t b, uint8_t peak, uint8_t speed) {
    LEDState state;
    const LEDColor color(r, g, b);
    for (uint8_t i = 0; i < 9; ++i) {
        state.leftLights[i] = LEDState::SingleLEDState(color, peak);
        state.rightLights[i] = LEDState::SingleLEDState(color, peak);
    }
    AnimationConfig config{};
    config.loop = true;
    config.speed = speed;
    config.curve = EaseCurve::EASE_IN_OUT;
    config.initialState = state;
    fdn->getLightManager()->startAnimation(new FDNPlayerDetectedAnimation(), config);
}

void DataPetFx::lightsOff(FDN* fdn) {
    fdn->getLightManager()->stopAnimation();
    fdn->getLightManager()->clear();
}

void DataPetFx::buzz(Buzz pattern) {
    switch (pattern) {
        case Buzz::TAP:
            steps[0] = {120, 40};
            stepCount = 1;
            break;
        case Buzz::CONFIRM:
            steps[0] = {160, 60};
            stepCount = 1;
            break;
        case Buzz::PURR:
            for (int i = 0; i < 4; ++i) {
                steps[i * 2] = {90, 70};
                steps[i * 2 + 1] = {0, 50};
            }
            stepCount = 8;
            break;
        case Buzz::CELEBRATE:
            steps[0] = {200, 120};
            steps[1] = {0, 80};
            steps[2] = {200, 120};
            steps[3] = {0, 80};
            steps[4] = {255, 250};
            stepCount = 5;
            break;
    }
    stepIndex = -1;  // update() starts the first step
    stepTimer.setTimer(0);
}

void DataPetFx::update(FDN* fdn) {
    if (stepCount == 0 || !stepTimer.expired()) {
        return;
    }
    ++stepIndex;
    if (stepIndex >= stepCount) {
        stop(fdn);
        return;
    }
    if (steps[stepIndex].intensity == 0) {
        fdn->getHaptics()->off();
    } else {
        fdn->getHaptics()->setIntensity(steps[stepIndex].intensity);
    }
    stepTimer.setTimer(steps[stepIndex].ms);
}

void DataPetFx::stop(FDN* fdn) {
    stepCount = 0;
    stepIndex = -1;
    stepTimer.invalidate();
    fdn->getHaptics()->off();
}

// ── DataPetSession ──────────────────────────────────────────────────────────

void DataPetSession::beginPlayer(SerialIdentifier jack, const uint8_t* mac, const UUIDBytes& playerId) {
    hasPlayer = true;
    this->jack = jack;
    std::memcpy(peerMac, mac, sizeof(peerMac));
    this->playerId = playerId;
    if (link != nullptr) {
        link->clearButtons();  // presses from before the session started don't count
    }
    hasCreature = false;
    creature = DataPetWire::Creature();
    clearReaction();
    selectedAction = -1;
}

void DataPetSession::endPlayer(bool stillCabled) {
    if (hasPlayer && stillCabled) {
        hasDismissed = true;
        dismissedJack = jack;
    }
    if (hasPlayer && link != nullptr) {
        link->forget(peerMac);
    }
    // The creature stays for Goodbye's wave; Attract clears it.
    hasPlayer = false;
    clearReaction();
    selectedAction = -1;
    client.cancelPending();
}

void DataPetSession::applyOutcome(const DataPetWire::ActionOutcome& outcome) {
    if (outcome.hasCreature) {
        takeCreature(outcome.creature);
    }
    takeReaction(outcome.reaction, outcome.evolvedTo);
}

void DataPetSession::takeCreature(const DataPetWire::Creature& newCreature) {
    creature = newCreature;
    hasCreature = true;
}

void DataPetSession::takeReaction(const DataPetWire::Reaction& newReaction, const char* newEvolvedTo) {
    reaction = newReaction;
    std::strncpy(evolvedTo, newEvolvedTo == nullptr ? "" : newEvolvedTo, sizeof(evolvedTo) - 1);
    evolvedTo[sizeof(evolvedTo) - 1] = '\0';
}

void DataPetSession::clearReaction() {
    reaction = DataPetWire::Reaction();
    evolvedTo[0] = '\0';
}

UUIDBytes DataPetSession::newRequestId() {
    static std::mt19937 generator{std::random_device{}()};
    UUIDBytes id;
    for (size_t i = 0; i < UUIDBytes::SIZE; i += 4) {
        const uint32_t word = generator();
        std::memcpy(&id.bytes[i], &word, 4);
    }
    id.bytes[6] = static_cast<uint8_t>((id.bytes[6] & 0x0F) | 0x40);  // version 4
    id.bytes[8] = static_cast<uint8_t>((id.bytes[8] & 0x3F) | 0x80);  // RFC 4122 variant
    return id;
}
