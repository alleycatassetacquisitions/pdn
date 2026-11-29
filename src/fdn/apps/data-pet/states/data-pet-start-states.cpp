// Attract, Loading and Hatch: from nobody plugged in to a creature on screen.
#include "apps/data-pet/states/data-pet-states.hpp"
#include "apps/data-pet/ui/data-pet-art.hpp"
#include "device/drivers/logger.hpp"
#include "utils/display-utils.hpp"

#include <initializer_list>

#define TAG "DATA_PET"

// ── Attract ─────────────────────────────────────────────────────────────────

DataPetAttract::DataPetAttract(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator)
    : DataPetState(session, remoteDeviceCoordinator, DATA_PET_ATTRACT) {}

void DataPetAttract::enter(FDN* fdn) {
    LOG_I(TAG, "Attract");
    session->hasCreature = false;
    session->link->setHosting(true);
    waitingForHello = false;
    helloWait.invalidate();
    healthTimer.setTimer(0);
    session->fx.pulse(fdn, 0, 170, 150, 50, 24);
    render(fdn);
}

void DataPetAttract::tick(FDN* fdn) {
    if (session->hasDismissed && !jackCabled(session->dismissedJack)) {
        session->hasDismissed = false;
    }

    bool anyPdn = false;
    for (SerialIdentifier jack : {SerialIdentifier::INPUT_JACK, SerialIdentifier::INPUT_JACK_SECONDARY}) {
        if (session->hasDismissed && jack == session->dismissedJack) {
            continue;
        }
        // Not getPeerDeviceType(): the FDN's input jacks don't learn it reliably (the
        // ESP-NOW handshake packet never sets deviceType). A hello from the jack's MAC is
        // proof enough that a PDN is there.
        if (!jackCabled(jack) || getPeerDeviceType(jack) == DeviceType::FDN) {
            continue;
        }
        anyPdn = true;
        const uint8_t* mac = remoteDeviceCoordinator->getPeerMac(jack);
        if (mac == nullptr) {
            continue;
        }
        if (const NodeLinkHost::Hello* hello = session->link->helloFrom(mac)) {
            session->beginPlayer(jack, mac, hello->message.playerId);
            const bool registered = hello->message.registered && !hello->message.playerId.isZero();
            LOG_I(TAG, "PDN said hello on jack %d (%s)", static_cast<int>(jack),
                  registered ? "registered" : "not registered");
            go(registered ? DATA_PET_LOADING : DATA_PET_NOT_REGISTERED);
            return;
        }
        if (!waitingForHello) {
            waitingForHello = true;
            helloWait.setTimer(HELLO_WAIT_MS);
        } else if (helloWait.expired()) {
            LOG_W(TAG, "PDN on jack %d never said hello", static_cast<int>(jack));
            session->beginPlayer(jack, mac, UUIDBytes());
            go(DATA_PET_NEEDS_UPDATE);
            return;
        }
    }
    if (!anyPdn) {
        waitingForHello = false;
        helloWait.invalidate();
    }

    if (healthTimer.expired() && !session->client.busy()) {
        checkHealth();
        healthTimer.setTimer(HEALTH_INTERVAL_MS);
    }

    if (nextFrame(220)) {
        render(fdn);
    }
}

void DataPetAttract::leave(FDN* fdn) {
    session->fx.lightsOff(fdn);
}

void DataPetAttract::checkHealth() {
    session->client.health(
        [this](const DataPetWire::Health& health) {
            session->serverOnline = health.ok;
        },
        [this](const std::string& reason) {
            (void)reason;
            session->serverOnline = false;
        });
}

void DataPetAttract::render(FDN* fdn) {
    DataPetCanvas& canvas = session->canvas;
    canvas.clear();

    // A wobble every so often, and now and then a hop.
    const uint32_t beat = frame % 16;
    const int wobble = beat == 3 ? 1 : (beat == 4 ? -1 : (beat == 5 ? 1 : 0));
    const int hop = (beat == 11 || beat == 12) ? -3 : 0;
    DataPetArt::drawEgg(canvas, 64, 25 + hop, wobble, 0);
    canvas.hline(52, 40, 25);  // the ground

    if (waitingForHello) {
        canvas.drawTextCentered(frame % 4 < 2 ? "HELLO?" : "HELLO? .", 48, 2);
    } else if (frame % 6 != 5) {
        canvas.drawTextCentered("PLUG IN", 48, 2);
    }
    if (!session->serverOnline) {
        canvas.drawText("NO SIGNAL", 1, 1);
    }
    present(fdn);
}

// ── Loading ─────────────────────────────────────────────────────────────────

DataPetLoading::DataPetLoading(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator)
    : DataPetState(session, remoteDeviceCoordinator, DATA_PET_LOADING) {}

void DataPetLoading::enter(FDN* fdn) {
    routeTo = -1;
    minShow.setTimer(MIN_SHOW_MS);
    session->fx.pulse(fdn, 80, 120, 255, 70, 10);
    session->fx.buzz(DataPetFx::Buzz::TAP);

    session->client.startSession(
        session->playerId,
        [this](const DataPetWire::Session& reply) {
            switch (reply.status) {
                case DataPetWire::SessionStatus::NOT_REGISTERED:
                    routeTo = DATA_PET_NOT_REGISTERED;
                    return;
                case DataPetWire::SessionStatus::NO_ACTIVE_EVENT:
                    routeTo = DATA_PET_NO_EVENT;
                    return;
                case DataPetWire::SessionStatus::EVENT_CLOSED:
                    if (reply.hasCreature) {
                        session->takeCreature(reply.creature);
                    }
                    routeTo = DATA_PET_SLEEPING;
                    return;
                case DataPetWire::SessionStatus::OK:
                    break;
                default:
                    routeTo = DATA_PET_OFFLINE;
                    return;
            }
            if (reply.needsHatch) {
                routeTo = DATA_PET_HATCH;
            } else if (reply.hasCreature) {
                session->takeCreature(reply.creature);
                session->takeReaction(reply.reaction, "");
                routeTo = reply.reaction.text[0] != '\0' ? DATA_PET_REACTION : DATA_PET_HOME;
            } else {
                LOG_W(TAG, "Session OK with neither a creature nor needs_hatch");
                routeTo = DATA_PET_OFFLINE;
            }
        },
        [this](const std::string& reason) {
            LOG_W(TAG, "Session failed: %s", reason.c_str());
            routeTo = DATA_PET_OFFLINE;
        });
}

void DataPetLoading::tick(FDN* fdn) {
    if (nextFrame(140)) {
        showLoadingGlyphs(fdn->getDisplay());
    }
    if (routeTo >= 0 && minShow.expired()) {
        go(routeTo);
    }
}

// ── Hatch ───────────────────────────────────────────────────────────────────

DataPetHatch::DataPetHatch(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator)
    : DataPetState(session, remoteDeviceCoordinator, DATA_PET_HATCH) {}

void DataPetHatch::enter(FDN* fdn) {
    cracks = 0;
    sending = false;
    requestId = DataPetSession::newRequestId();
    session->fx.pulse(fdn, 255, 200, 60, 60, 18);
    render(fdn);
}

void DataPetHatch::onButton(FDN* fdn, DataPetButton button) {
    if (sending || button != DataPetButton::CONFIRM) {
        return;
    }
    ++cracks;
    session->fx.buzz(DataPetFx::Buzz::TAP);
    render(fdn);
    if (cracks < CRACKS_TO_HATCH) {
        return;
    }

    sending = true;
    session->fx.buzz(DataPetFx::Buzz::CELEBRATE);
    session->client.hatch(
        session->playerId, requestId,
        [this](const DataPetWire::ActionOutcome& outcome) {
            session->applyOutcome(outcome);
            go(DATA_PET_REACTION);
        },
        [this](const std::string& reason) {
            LOG_W(TAG, "Hatch failed: %s", reason.c_str());
            go(DATA_PET_OFFLINE);
        });
}

void DataPetHatch::tick(FDN* fdn) {
    if (nextFrame(sending ? 90 : 260)) {
        render(fdn);
    }
}

void DataPetHatch::render(FDN* fdn) {
    DataPetCanvas& canvas = session->canvas;
    canvas.clear();
    canvas.drawTextCentered("A NEW EGG!", 1);
    // It shakes harder the closer it is to hatching.
    const int strength = sending ? 2 : (cracks > 0 ? 1 : 0);
    const int wobble = (frame % 2 == 0) ? strength : -strength;
    DataPetArt::drawEgg(canvas, 64, 27, wobble, cracks);
    if (sending) {
        canvas.drawTextCentered("HATCHING...", 50);
    } else {
        canvas.drawTextCentered("TAP B TO HATCH", 50);
    }
    present(fdn);
}
