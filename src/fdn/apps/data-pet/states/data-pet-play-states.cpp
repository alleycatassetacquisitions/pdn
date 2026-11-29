// Home, Menu, Stats and PlayGame: everything drawn from the server's CreatureView (D4).
#include "apps/data-pet/states/data-pet-states.hpp"
#include "apps/data-pet/ui/data-pet-art.hpp"
#include "device/drivers/logger.hpp"

#include <cstdio>

#define TAG "DATA_PET"

namespace {

void drawStatBar(DataPetCanvas& canvas, const DataPetWire::Stat& stat, int x, int y, int width) {
    canvas.drawRect(x, y, width, 5);
    const int max = stat.max > 0 ? stat.max : 100;
    int value = stat.value < 0 ? 0 : (stat.value > max ? max : stat.value);
    const int fill = (width - 2) * value / max;
    canvas.fillRect(x + 1, y + 1, fill, 3);
}

bool knownKind(DataPetWire::Interaction kind) {
    return kind == DataPetWire::Interaction::INSTANT || kind == DataPetWire::Interaction::TIMING_GAME;
}

}  // namespace

// ── Home ────────────────────────────────────────────────────────────────────

DataPetHome::DataPetHome(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator)
    : DataPetState(session, remoteDeviceCoordinator, DATA_PET_HOME) {}

void DataPetHome::enter(FDN* fdn) {
    session->fx.pulse(fdn, 80, 120, 255, 35, 30);
    render(fdn);
}

void DataPetHome::onButton(FDN* fdn, DataPetButton button) {
    (void)fdn;
    if (button != DataPetButton::BACK) {
        go(DATA_PET_MENU);
    }
}

void DataPetHome::tick(FDN* fdn) {
    if (nextFrame(450)) {
        render(fdn);
    }
}

void DataPetHome::render(FDN* fdn) {
    DataPetCanvas& canvas = session->canvas;
    canvas.clear();
    const DataPetWire::Creature& creature = session->creature;

    DataPetArt::drawCreature(canvas, creature.spriteKey, creature.moodKey, 30, 30, frame);
    canvas.drawText(creature.stageLabel, 2, 1);

    // Up to four bars, in the order the server sent them.
    const int shown = creature.statCount < 4 ? creature.statCount : 4;
    for (int i = 0; i < shown; ++i) {
        const int y = 2 + i * 13;
        canvas.drawText(creature.stats[i].label, 64, y);
        drawStatBar(canvas, creature.stats[i], 64, y + 7, 62);
    }
    canvas.drawText("A:MENU", 102, 58);
    present(fdn);
}

// ── Menu ────────────────────────────────────────────────────────────────────

DataPetMenu::DataPetMenu(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator)
    : DataPetState(session, remoteDeviceCoordinator, DATA_PET_MENU) {}

void DataPetMenu::buildItems() {
    itemCount = 0;
    const DataPetWire::Creature& creature = session->creature;
    for (int i = 0; i < creature.actionCount; ++i) {
        // An interaction kind this firmware doesn't know is left out (plan: fluid screens).
        if (knownKind(creature.actions[i].kind)) {
            items[itemCount++] = i;
        }
    }
    items[itemCount++] = STATS_ITEM;
}

void DataPetMenu::enter(FDN* fdn) {
    buildItems();
    cursor = 0;
    sending = false;
    idleTimer.setTimer(IDLE_BACK_MS);
    render(fdn);
}

void DataPetMenu::onButton(FDN* fdn, DataPetButton button) {
    if (sending) {
        return;
    }
    idleTimer.setTimer(IDLE_BACK_MS);
    switch (button) {
        case DataPetButton::BACK:
            go(DATA_PET_HOME);
            return;
        case DataPetButton::NEXT:
            cursor = (cursor + 1) % itemCount;
            session->fx.buzz(DataPetFx::Buzz::TAP);
            render(fdn);
            return;
        case DataPetButton::CONFIRM:
            break;
    }

    const int item = items[cursor];
    if (item == STATS_ITEM) {
        go(DATA_PET_STATS);
        return;
    }
    if (session->creature.actions[item].kind == DataPetWire::Interaction::TIMING_GAME) {
        session->selectedAction = item;
        go(DATA_PET_PLAY_GAME);
        return;
    }
    sendInstant(item);
    render(fdn);
}

void DataPetMenu::sendInstant(int actionIndex) {
    sending = true;
    session->fx.buzz(DataPetFx::Buzz::CONFIRM);
    requestId = DataPetSession::newRequestId();
    session->client.act(
        session->playerId, session->creature.actions[actionIndex].id, DataPetWire::Result::NONE,
        requestId,
        [this](const DataPetWire::ActionOutcome& outcome) {
            session->applyOutcome(outcome);
            go(DATA_PET_REACTION);
        },
        [this](const std::string& reason) {
            LOG_W(TAG, "Action failed: %s", reason.c_str());
            go(DATA_PET_OFFLINE);
        });
}

void DataPetMenu::tick(FDN* fdn) {
    if (!sending && idleTimer.expired()) {
        go(DATA_PET_HOME);
        return;
    }
    if (sending && nextFrame(250)) {
        render(fdn);
    }
}

void DataPetMenu::render(FDN* fdn) {
    DataPetCanvas& canvas = session->canvas;
    canvas.clear();
    canvas.drawTextCentered("WHAT NOW?", 1);
    canvas.hline(0, 8, DataPetCanvas::WIDTH);

    for (int i = 0; i < itemCount; ++i) {
        const int y = 11 + i * 8;
        const char* label = items[i] == STATS_ITEM ? "STATS" : session->creature.actions[items[i]].label;
        canvas.drawText(label, 10, y);
        if (sending && i == cursor) {
            static const char* dots[] = {".", "..", "..."};
            canvas.drawText(dots[frame % 3], 10 + DataPetCanvas::textWidth(label) + 4, y);
        }
        if (i == cursor) {
            canvas.drawText(">", 3, y);
            canvas.invertRect(8, y - 1, 116, 7);
        }
    }
    present(fdn);
}

// ── Stats ───────────────────────────────────────────────────────────────────

DataPetStats::DataPetStats(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator)
    : DataPetState(session, remoteDeviceCoordinator, DATA_PET_STATS) {}

void DataPetStats::enter(FDN* fdn) {
    DataPetCanvas& canvas = session->canvas;
    canvas.clear();
    const DataPetWire::Creature& creature = session->creature;

    canvas.drawText(creature.stageLabel, 1, 1);
    // Age counts event open minutes only (D2), so it reads as play time.
    char age[16];
    const unsigned minutes = creature.ageOpenMinutes;
    std::snprintf(age, sizeof(age), "AGE %uH%02u", minutes / 60, minutes % 60);
    canvas.drawText(age, DataPetCanvas::WIDTH - DataPetCanvas::textWidth(age) - 1, 1);
    canvas.hline(0, 8, DataPetCanvas::WIDTH);

    for (int i = 0; i < creature.statCount; ++i) {
        const int y = 11 + i * 9;
        const DataPetWire::Stat& stat = creature.stats[i];
        canvas.drawText(stat.label, 1, y);
        drawStatBar(canvas, stat, 56, y, 50);
        char value[8];
        std::snprintf(value, sizeof(value), "%d", static_cast<int>(stat.value));
        canvas.drawText(value, 110, y);
    }
    present(fdn);
}

void DataPetStats::onButton(FDN* fdn, DataPetButton button) {
    (void)fdn;
    (void)button;
    go(DATA_PET_MENU);
}

// ── PlayGame ────────────────────────────────────────────────────────────────

DataPetPlayGame::DataPetPlayGame(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator)
    : DataPetState(session, remoteDeviceCoordinator, DATA_PET_PLAY_GAME) {}

void DataPetPlayGame::enter(FDN* fdn) {
    const int index = session->selectedAction;
    game = (index >= 0 && index < session->creature.actionCount) ? session->creature.actions[index].timing
                                                                  : DataPetWire::TimingGame();
    // The server validates the ruleset; these only keep a bad value playable.
    if (game.rounds < 1) game.rounds = 1;
    if (game.rounds > 5) game.rounds = 5;
    if (game.speed < 1) game.speed = 1;
    if (game.zoneWidth < 4) game.zoneWidth = 4;
    if (game.zoneWidth > 100) game.zoneWidth = 100;
    if (game.zoneStart < 0) game.zoneStart = 0;
    if (game.zoneStart > 100 - game.zoneWidth) game.zoneStart = 100 - game.zoneWidth;

    position = 0.0f;
    direction = 1.0f;
    lastTickMs = SimpleTimer::getPlatformClock()->milliseconds();
    round = 0;
    hits = 0;
    lastWasHit = false;
    sending = false;
    resultTimer.invalidate();
    requestId = DataPetSession::newRequestId();
    session->fx.pulse(fdn, 60, 255, 120, 60, 8);
    render(fdn);
}

void DataPetPlayGame::onButton(FDN* fdn, DataPetButton button) {
    if (sending) {
        return;
    }
    if (button == DataPetButton::BACK) {
        go(DATA_PET_MENU);
        return;
    }
    if (button != DataPetButton::CONFIRM || resultTimer.isRunning()) {
        return;
    }
    lastWasHit = position >= game.zoneStart && position <= game.zoneStart + game.zoneWidth;
    hits += lastWasHit ? 1 : 0;
    ++round;
    session->fx.buzz(lastWasHit ? DataPetFx::Buzz::CONFIRM : DataPetFx::Buzz::TAP);
    resultTimer.setTimer(RESULT_SHOW_MS);
    render(fdn);
}

void DataPetPlayGame::tick(FDN* fdn) {
    const unsigned long now = SimpleTimer::getPlatformClock()->milliseconds();
    const unsigned long elapsed = now - lastTickMs;
    lastTickMs = now;

    if (sending) {
        if (nextFrame(250)) {
            render(fdn);
        }
        return;
    }
    if (resultTimer.isRunning()) {
        if (resultTimer.expired()) {
            resultTimer.invalidate();
            if (round >= game.rounds) {
                finish();
            }
            render(fdn);
        }
        return;
    }

    // speed 1 crosses the bar in about 2.5 s; each step up adds the same again.
    position += direction * static_cast<float>(game.speed) * 40.0f * static_cast<float>(elapsed) / 1000.0f;
    if (position >= 100.0f) {
        position = 100.0f;
        direction = -1.0f;
    } else if (position <= 0.0f) {
        position = 0.0f;
        direction = 1.0f;
    }
    if (nextFrame(30)) {
        render(fdn);
    }
}

void DataPetPlayGame::finish() {
    sending = true;
    // A hit on at least half the rounds counts as a HIT; the server decides what it's worth.
    const DataPetWire::Result result = hits * 2 >= game.rounds ? DataPetWire::Result::HIT
                                                               : DataPetWire::Result::MISS;
    session->client.act(
        session->playerId, session->creature.actions[session->selectedAction].id, result, requestId,
        [this](const DataPetWire::ActionOutcome& outcome) {
            session->applyOutcome(outcome);
            go(DATA_PET_REACTION);
        },
        [this](const std::string& reason) {
            LOG_W(TAG, "Game result failed: %s", reason.c_str());
            go(DATA_PET_OFFLINE);
        });
}

void DataPetPlayGame::render(FDN* fdn) {
    DataPetCanvas& canvas = session->canvas;
    canvas.clear();
    const int index = session->selectedAction;
    if (index >= 0) {
        canvas.drawTextCentered(session->creature.actions[index].label, 1);
    }
    char roundText[16];
    const int shownRound = round < game.rounds ? round + 1 : game.rounds;
    std::snprintf(roundText, sizeof(roundText), "ROUND %d/%d", shownRound, static_cast<int>(game.rounds));
    canvas.drawTextCentered(roundText, 10);

    canvas.drawRect(BAR_X, 26, BAR_W, 12);
    const int zoneX = BAR_X + game.zoneStart * BAR_W / 100;
    const int zoneW = game.zoneWidth * BAR_W / 100;
    canvas.fillRect(zoneX, 28, zoneW, 8);
    const int markerX = BAR_X + static_cast<int>(position * (BAR_W - 1) / 100.0f);
    canvas.invertRect(markerX - 1, 22, 3, 20);

    if (sending) {
        static const char* dots[] = {".", "..", "..."};
        canvas.drawTextCentered(dots[frame % 3], 50, 2);
    } else if (resultTimer.isRunning()) {
        canvas.drawTextCentered(lastWasHit ? "HIT!" : "MISS", 48, 2);
    } else {
        canvas.drawTextCentered("PRESS B IN THE ZONE", 52);
    }
    present(fdn);
}
