#include "apps/player-fetch/player-fetch-states.hpp"
#include "device/firmware-update-manager.hpp"

#include <cstring>

PinEntryState::PinEntryState(PlayerProvider* playerProvider, FetchPinState* fetchPin)
    : TypedState<PDN>(PlayerFetchStateId::PIN_ENTRY)
    , playerProvider(playerProvider)
    , fetchPin(fetchPin) {}

void PinEntryState::onStateMounted(PDN* pdn) {
    playerProvider->clear();
    mountedTimer.setTimer(0);
    if (FirmwareUpdateManager* firmwareUpdateManager = pdn->getFirmwareUpdateManager()) {
        firmwareUpdateManager->setEligible(true);
    }
    render(pdn);

    pdn->getPrimaryButton()->setButtonPress(
    [](void* context) {
        PinEntryState* state = static_cast<PinEntryState*>(context);
        state->digit = (state->digit + 1) % 10;
        state->displayIsDirty = true;
    },
    this, ButtonInteraction::CLICK);
    pdn->getPrimaryButton()->setButtonPress(
    [](void* context) { static_cast<PinEntryState*>(context)->transitionToAwaitBandState = true; },
    this, ButtonInteraction::LONG_PRESS);
    pdn->getSecondaryButton()->setButtonPress(
    [](void* context) { static_cast<PinEntryState*>(context)->submitDigit(); }, this,
    ButtonInteraction::CLICK);
}

void PinEntryState::submitDigit() {
    // The button driver can drain several queued clicks before a transition is evaluated.
    if (digitIndex == DIGIT_COUNT) return;

    pin[digitIndex++] = static_cast<char>('0' + digit);
    digit = 0;
    if (digitIndex != DIGIT_COUNT) {
        displayIsDirty = true;
    } else if (std::strcmp(pin.data(), "0000") == 0) {
        transitionToChooseTeamState = true;
    } else {
        fetchPin->setPin(pin.data());
        transitionToFetchPinState = true;
    }
}

void PinEntryState::onStateLoop(PDN* pdn) {
    const unsigned long heldMs = pdn->getSecondaryButton()->longPressedMillis();
    if (heldMs >= PLAYER_FETCH_FIRMWARE_HOLD_MS && heldMs <= mountedTimer.getElapsedTime()) {
        transitionToFirmwareUpdateState = true;
    }
    if (displayIsDirty && digitIndex < DIGIT_COUNT) {
        render(pdn);
        displayIsDirty = false;
    }
}

void PinEntryState::onStateDismounted(PDN* pdn) {
    pdn->getPrimaryButton()->removeButtonCallbacks();
    pdn->getSecondaryButton()->removeButtonCallbacks();
    pdn->getDisplay()->setGlyphMode(FontMode::TEXT);
    if (FirmwareUpdateManager* firmwareUpdateManager = pdn->getFirmwareUpdateManager()) {
        firmwareUpdateManager->setEligible(false);
    }
    mountedTimer.invalidate();
    pin.fill('\0');
    digitIndex = 0;
    digit = 0;
    displayIsDirty = false;
    transitionToFetchPinState = false;
    transitionToAwaitBandState = false;
    transitionToChooseTeamState = false;
    transitionToFirmwareUpdateState = false;
}

void PinEntryState::render(PDN* pdn) const {
    Display* display = pdn->getDisplay();
    display->invalidateScreen()
    ->setGlyphMode(FontMode::TEXT)
    ->drawText("PIN (0000 Demo)", 0, 14)
    ->drawText("Hold 1: Band", 0, 60)
    ->setGlyphMode(FontMode::NUMBER_GLYPH);
    for (size_t index = 0; index < digitIndex; ++index) {
        display->renderGlyph(digitGlyphs[pin[index] - '0'], 20 + 24 * index, 40);
    }
    display->renderGlyph(digitGlyphs[digit], 20 + 24 * digitIndex, 40)->render();
}

bool PinEntryState::transitionToFetchPin() const { return transitionToFetchPinState; }

bool PinEntryState::transitionToAwaitBand() const { return transitionToAwaitBandState; }

bool PinEntryState::transitionToChooseTeam() const { return transitionToChooseTeamState; }

bool PinEntryState::transitionToFirmwareUpdate() const { return transitionToFirmwareUpdateState; }
