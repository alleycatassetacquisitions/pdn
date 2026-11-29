#include "apps/data-pet/states/data-pet-states.hpp"
#include "device/drivers/logger.hpp"

#define TAG "DATA_PET"

namespace {
constexpr unsigned long UNPLUG_DEBOUNCE_MS = 500;
constexpr unsigned long TOAST_MS = 2000;

SerialIdentifier otherJack(SerialIdentifier jack) {
    return jack == SerialIdentifier::INPUT_JACK ? SerialIdentifier::INPUT_JACK_SECONDARY
                                                : SerialIdentifier::INPUT_JACK;
}
}  // namespace

DataPetState::DataPetState(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator,
                           int stateId)
    : FDNConnectState(remoteDeviceCoordinator, stateId), session(session) {}

void DataPetState::onStateMounted(FDN* fdn) {
    requested = -1;
    pressed = 0;
    frame = 0;
    frameTimer.invalidate();
    unplugged.reset();

    fdn->getPrimaryButton()->setButtonPress(&DataPetState::onNext, this, ButtonInteraction::CLICK);
    fdn->getSecondaryButton()->setButtonPress(&DataPetState::onConfirm, this, ButtonInteraction::CLICK);
    fdn->getPrimaryButton()->setButtonPress(&DataPetState::onBack, this, ButtonInteraction::LONG_PRESS);
    fdn->getSecondaryButton()->setButtonPress(&DataPetState::onBack, this, ButtonInteraction::LONG_PRESS);
    if (Button* third = fdn->getTertiaryButton()) {
        third->setButtonPress(&DataPetState::onBack, this, ButtonInteraction::CLICK);
    }

    enter(fdn);
}

void DataPetState::onStateLoop(FDN* fdn) {
    session->fx.update(fdn);

    if (ownsPlayer() && session->hasPlayer &&
        unplugged.heldFor(!jackCabled(session->jack), UNPLUG_DEBOUNCE_MS)) {
        LOG_I(TAG, "Player unplugged");
        session->endPlayer(false);
        go(DATA_PET_GOODBYE);
        return;
    }
    if (ownsPlayer()) {
        checkSecondPlayer();
        takeRemoteButtons();
    }

    const uint8_t buttons = pressed;
    pressed = 0;
    if (buttons & PRESSED_BACK) onButton(fdn, DataPetButton::BACK);
    if (buttons & PRESSED_NEXT) onButton(fdn, DataPetButton::NEXT);
    if (buttons & PRESSED_CONFIRM) onButton(fdn, DataPetButton::CONFIRM);

    tick(fdn);
}

void DataPetState::onStateDismounted(FDN* fdn) {
    fdn->getPrimaryButton()->removeButtonCallbacks();
    fdn->getSecondaryButton()->removeButtonCallbacks();
    if (Button* third = fdn->getTertiaryButton()) {
        third->removeButtonCallbacks();
    }
    leave(fdn);
}

void DataPetState::go(int target) {
    if (requested < 0) {
        requested = target;
    }
}

bool DataPetState::nextFrame(unsigned long periodMs) {
    if (!frameTimer.isRunning()) {
        frameTimer.setTimer(periodMs);
        return true;
    }
    if (frameTimer.expired()) {
        ++frame;
        frameTimer.setTimer(periodMs);
        return true;
    }
    return false;
}

bool DataPetState::jackCabled(SerialIdentifier jack) const {
    const PortStatus status = remoteDeviceCoordinator->getPortStatus(jack);
    return status == PortStatus::CONNECTED || status == PortStatus::DAISY_CHAINED;
}

void DataPetState::takeRemoteButtons() {
    // The player's PDN is the controller; the FDN's own buttons keep working alongside it.
    if (!session->hasPlayer) {
        return;
    }
    NodeLinkButton button;
    while (session->link->takeButton(session->peerMac, button)) {
        switch (button) {
            case NodeLinkButton::PRIMARY_CLICK: pressed |= PRESSED_NEXT; break;
            case NodeLinkButton::SECONDARY_CLICK: pressed |= PRESSED_CONFIRM; break;
            case NodeLinkButton::PRIMARY_LONG_PRESS:
            case NodeLinkButton::SECONDARY_LONG_PRESS: pressed |= PRESSED_BACK; break;
            case NodeLinkButton::COUNT: break;
        }
    }
}

void DataPetState::checkSecondPlayer() {
    // One player at a time (D7): a second PDN that says hello gets one toast. Its hello is
    // kept, so Attract starts its session as soon as the first player leaves.
    if (!session->hasPlayer) {
        return;
    }
    const SerialIdentifier other = otherJack(session->jack);
    if (!jackCabled(other)) {
        session->secondPlayerWarned = false;
        return;
    }
    const uint8_t* otherMac = remoteDeviceCoordinator->getPeerMac(other);
    if (!session->secondPlayerWarned && session->link->helloFrom(otherMac) != nullptr) {
        session->secondPlayerWarned = true;
        session->toastTimer.setTimer(TOAST_MS);
    }
}

void DataPetState::present(FDN* fdn) {
    DataPetCanvas& canvas = session->canvas;
    if (session->toastTimer.isRunning()) {
        if (session->toastTimer.expired()) {
            session->toastTimer.invalidate();
        } else {
            canvas.fillRect(10, 22, 108, 19, false);
            canvas.drawRect(10, 22, 108, 19);
            canvas.drawTextCentered("ONE AT A TIME!", 29);
        }
    }
    canvas.present(fdn->getDisplay());
}

void DataPetState::onNext(void* context) {
    static_cast<DataPetState*>(context)->pressed |= PRESSED_NEXT;
}

void DataPetState::onConfirm(void* context) {
    static_cast<DataPetState*>(context)->pressed |= PRESSED_CONFIRM;
}

void DataPetState::onBack(void* context) {
    static_cast<DataPetState*>(context)->pressed |= PRESSED_BACK;
}
