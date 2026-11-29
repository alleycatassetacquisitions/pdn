// Reaction, Evolve, the session-ending message screens and Goodbye.
#include "apps/data-pet/states/data-pet-states.hpp"
#include "apps/data-pet/ui/data-pet-art.hpp"
#include "device/drivers/logger.hpp"

#include <cstring>

#define TAG "DATA_PET"

namespace {

bool contains(const char* text, const char* part) {
    return text != nullptr && std::strstr(text, part) != nullptr;
}

/** Which placeholder animation a reaction key plays; artist sets can name their own. */
const char* animForReaction(const DataPetSession& session) {
    const char* key = session.reaction.key;
    if (contains(key, "yum") || contains(key, "eat") || contains(key, "feed")) return "eat";
    if (contains(key, "play") || contains(key, "win")) return "play";
    if (contains(key, "pet") || contains(key, "purr")) return "pet";
    if (key[0] != '\0') return "happy";
    return session.creature.moodKey;
}

}  // namespace

// ── Reaction ────────────────────────────────────────────────────────────────

DataPetReaction::DataPetReaction(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator)
    : DataPetState(session, remoteDeviceCoordinator, DATA_PET_REACTION) {}

void DataPetReaction::enter(FDN* fdn) {
    showTimer.setTimer(SHOW_MS);
    const bool petting = std::strcmp(animForReaction(*session), "pet") == 0;
    session->fx.buzz(petting ? DataPetFx::Buzz::PURR : DataPetFx::Buzz::CONFIRM);
    session->fx.pulse(fdn, 255, 140, 40, 80, 12);
    render(fdn);
}

void DataPetReaction::onButton(FDN* fdn, DataPetButton button) {
    (void)fdn;
    (void)button;
    done();
}

void DataPetReaction::tick(FDN* fdn) {
    if (showTimer.expired()) {
        done();
        return;
    }
    if (nextFrame(300)) {
        render(fdn);
    }
}

void DataPetReaction::done() {
    go(session->evolvedTo[0] != '\0' ? DATA_PET_EVOLVE : DATA_PET_HOME);
}

void DataPetReaction::render(FDN* fdn) {
    DataPetCanvas& canvas = session->canvas;
    canvas.clear();
    if (session->hasCreature) {
        DataPetArt::drawCreature(canvas, session->creature.spriteKey, animForReaction(*session), 64, 20,
                                 frame);
    } else {
        DataPetArt::drawEgg(canvas, 64, 20, 0, 0);
    }
    const char* text = session->reaction.text[0] != '\0' ? session->reaction.text : "!";
    canvas.drawWrappedCentered(text, 44, 124, 1, 3);
    present(fdn);
}

// ── Evolve ──────────────────────────────────────────────────────────────────

DataPetEvolve::DataPetEvolve(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator)
    : DataPetState(session, remoteDeviceCoordinator, DATA_PET_EVOLVE) {}

void DataPetEvolve::enter(FDN* fdn) {
    LOG_I(TAG, "Evolved to %s", session->evolvedTo);
    flashes = 0;
    showTimer.invalidate();
    session->fx.pulse(fdn, 255, 255, 255, 200, 6);
    session->fx.buzz(DataPetFx::Buzz::CELEBRATE);
}

void DataPetEvolve::onButton(FDN* fdn, DataPetButton button) {
    (void)fdn;
    (void)button;
    if (flashes >= FLASHES) {
        go(DATA_PET_HOME);
    }
}

void DataPetEvolve::tick(FDN* fdn) {
    if (flashes < FLASHES) {
        if (nextFrame(120)) {
            DataPetCanvas& canvas = session->canvas;
            canvas.clear();
            if (flashes % 2 == 0) {
                canvas.fillRect(0, 0, DataPetCanvas::WIDTH, DataPetCanvas::HEIGHT);
            }
            present(fdn);
            ++flashes;
        }
        return;
    }
    if (!showTimer.isRunning()) {
        showTimer.setTimer(SHOW_MS);
        session->fx.pulse(fdn, 200, 80, 255, 90, 14);
        render(fdn);
        return;
    }
    if (showTimer.expired()) {
        go(DATA_PET_HOME);
        return;
    }
    if (nextFrame(400)) {
        render(fdn);
    }
}

void DataPetEvolve::render(FDN* fdn) {
    DataPetCanvas& canvas = session->canvas;
    canvas.clear();
    canvas.drawTextCentered("EVOLVED!", 1, 2);
    DataPetArt::drawCreature(canvas, session->creature.spriteKey, "happy", 64, 33, frame);
    canvas.drawTextCentered(session->creature.stageLabel, 57);
    present(fdn);
}

// ── Message screens ─────────────────────────────────────────────────────────

DataPetMessage::DataPetMessage(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator,
                               int stateId, const char* title, const char* body, bool sleepingCreature)
    : DataPetState(session, remoteDeviceCoordinator, stateId)
    , title(title)
    , body(body)
    , sleepingCreature(sleepingCreature) {}

void DataPetMessage::enter(FDN* fdn) {
    showTimer.setTimer(SHOW_MS);
    if (sleepingCreature) {
        session->fx.pulse(fdn, 60, 60, 160, 30, 40);
    } else {
        session->fx.pulse(fdn, 255, 60, 60, 45, 20);
    }
    render(fdn);
}

void DataPetMessage::onButton(FDN* fdn, DataPetButton button) {
    (void)fdn;
    (void)button;
    dismiss();
}

void DataPetMessage::tick(FDN* fdn) {
    if (showTimer.expired()) {
        dismiss();
        return;
    }
    if (nextFrame(500)) {
        render(fdn);
    }
}

void DataPetMessage::dismiss() {
    session->endPlayer(session->hasPlayer && jackCabled(session->jack));
    go(DATA_PET_GOODBYE);
}

void DataPetMessage::render(FDN* fdn) {
    DataPetCanvas& canvas = session->canvas;
    canvas.clear();
    if (sleepingCreature && session->hasCreature) {
        DataPetArt::drawCreature(canvas, session->creature.spriteKey, "sleeping", 64, 18, frame);
        canvas.drawTextCentered(title, 38);
        canvas.drawWrappedCentered(body, 47, 124, 1, 2);
    } else {
        canvas.drawTextCentered(title, 6, 2);
        canvas.drawWrappedCentered(body, 26, 124, 1, 4);
    }
    present(fdn);
}

// ── Goodbye ─────────────────────────────────────────────────────────────────

DataPetGoodbye::DataPetGoodbye(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator)
    : DataPetState(session, remoteDeviceCoordinator, DATA_PET_GOODBYE) {}

void DataPetGoodbye::enter(FDN* fdn) {
    showTimer.setTimer(SHOW_MS);
    session->fx.lightsOff(fdn);
    render(fdn);
}

void DataPetGoodbye::tick(FDN* fdn) {
    if (showTimer.expired()) {
        go(DATA_PET_ATTRACT);
        return;
    }
    if (nextFrame(300)) {
        render(fdn);
    }
}

void DataPetGoodbye::render(FDN* fdn) {
    DataPetCanvas& canvas = session->canvas;
    canvas.clear();
    if (session->hasCreature) {
        DataPetArt::drawCreature(canvas, session->creature.spriteKey, "happy", 64, 22, frame);
    } else {
        DataPetArt::drawEgg(canvas, 64, 22, frame % 2 == 0 ? 1 : -1, 0);
    }
    canvas.drawTextCentered("BYE!", 46, 2);
    present(fdn);
}
