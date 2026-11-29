#include "game/quickdraw-states.hpp"
#include "device/device.hpp"
#include "device/drivers/logger.hpp"

static const char* TAG = "NodeLinked";

NodeLinked::NodeLinked(RemoteDeviceCoordinator* remoteDeviceCoordinator, WirelessManager* wirelessManager)
    : ConnectState<PDN>(remoteDeviceCoordinator, NODE_LINKED), wirelessManager(wirelessManager) {}

NodeLinked::~NodeLinked() {
    wirelessManager = nullptr;
}

void NodeLinked::onStateMounted(PDN* pdn) {
    LOG_I(TAG, "mounted: the FDN hosts this session");
    unplugged = false;
    pressed = 0;
    fdnMac = remoteDeviceCoordinator->getPeerMac(SerialIdentifier::OUTPUT_JACK);

    pdn->getLightManager()->stopAnimation();
    pdn->getLightManager()->clear();

    pdn->getPrimaryButton()->setButtonPress(&NodeLinked::onPrimaryClick, this, ButtonInteraction::CLICK);
    pdn->getSecondaryButton()->setButtonPress(&NodeLinked::onSecondaryClick, this, ButtonInteraction::CLICK);
    pdn->getPrimaryButton()->setButtonPress(&NodeLinked::onPrimaryLongPress, this,
                                            ButtonInteraction::LONG_PRESS);
    pdn->getSecondaryButton()->setButtonPress(&NodeLinked::onSecondaryLongPress, this,
                                              ButtonInteraction::LONG_PRESS);

    pdn->getDisplay()
        ->invalidateScreen()
        ->setGlyphMode(FontMode::TEXT)
        ->drawCenteredText("LINKED", 24)
        ->drawCenteredText("PLAY ON", 44)
        ->drawCenteredText("THE NODE", 60)
        ->render();
}

void NodeLinked::onStateLoop(PDN* pdn) {
    if (isPersistentlyDisconnected() ||
        getPeerDeviceType(SerialIdentifier::OUTPUT_JACK) != DeviceType::FDN) {
        unplugged = true;
        return;
    }

    const uint8_t buttons = pressed;
    pressed = 0;
    for (uint8_t i = 0; i < static_cast<uint8_t>(NodeLinkButton::COUNT); ++i) {
        if (buttons & (1u << i)) {
            forward(pdn, static_cast<NodeLinkButton>(i));
        }
    }

    if (buzzTimer.expired()) {
        buzzTimer.invalidate();
        pdn->getHaptics()->off();
    }
}

void NodeLinked::forward(PDN* pdn, NodeLinkButton button) {
    NodeLink::send(wirelessManager, fdnMac, NodeLink::makeButton(button));
    pdn->getHaptics()->setIntensity(VIBRATION_MAX / 2);
    buzzTimer.setTimer(BUZZ_MS);
}

void NodeLinked::onStateDismounted(PDN* pdn) {
    LOG_I(TAG, "dismounted");
    unplugged = false;
    pressed = 0;
    fdnMac = nullptr;
    buzzTimer.invalidate();
    pdn->getHaptics()->off();
    pdn->getPrimaryButton()->removeButtonCallbacks();
    pdn->getSecondaryButton()->removeButtonCallbacks();
    pdn->getDisplay()->invalidateScreen()->render();
}

bool NodeLinked::transitionToIdle() {
    return unplugged;
}

void NodeLinked::onPrimaryClick(void* context) {
    static_cast<NodeLinked*>(context)->pressed |= 1u << static_cast<uint8_t>(NodeLinkButton::PRIMARY_CLICK);
}

void NodeLinked::onSecondaryClick(void* context) {
    static_cast<NodeLinked*>(context)->pressed |= 1u << static_cast<uint8_t>(NodeLinkButton::SECONDARY_CLICK);
}

void NodeLinked::onPrimaryLongPress(void* context) {
    static_cast<NodeLinked*>(context)->pressed |=
        1u << static_cast<uint8_t>(NodeLinkButton::PRIMARY_LONG_PRESS);
}

void NodeLinked::onSecondaryLongPress(void* context) {
    static_cast<NodeLinked*>(context)->pressed |=
        1u << static_cast<uint8_t>(NodeLinkButton::SECONDARY_LONG_PRESS);
}
