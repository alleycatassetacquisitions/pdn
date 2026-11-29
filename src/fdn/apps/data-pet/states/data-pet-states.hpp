#pragma once

#include <cstdint>

#include "apps/data-pet/data-pet-session.hpp"
#include "device/fdn.hpp"
#include "state/fdn-connect-state.hpp"
#include "utils/debounced-condition.hpp"
#include "utils/simple-timer.hpp"

/** Indexes in DataPet's state map, in this order. ATTRACT is first, so it's the start state. */
enum DataPetStateId {
    DATA_PET_ATTRACT = 0,
    DATA_PET_LOADING,
    DATA_PET_HATCH,
    DATA_PET_HOME,
    DATA_PET_MENU,
    DATA_PET_STATS,
    DATA_PET_PLAY_GAME,
    DATA_PET_REACTION,
    DATA_PET_EVOLVE,
    DATA_PET_NOT_REGISTERED,
    DATA_PET_SLEEPING,
    DATA_PET_NO_EVENT,
    DATA_PET_OFFLINE,
    DATA_PET_NEEDS_UPDATE,
    DATA_PET_GOODBYE,
    DATA_PET_STATE_COUNT,
};

/** A short press of A, a short press of B, or a long press of either (or the FDN's third
 *  button). The player's PDN sends the same three over the node link. */
enum class DataPetButton { NEXT, CONFIRM, BACK };

/**
 * Shared behaviour for every DataPet state: buttons arrive as onButton(), a state asks
 * for its successor with go(), and a state that owns the player goes to Goodbye as soon
 * as that player's jack stays unplugged. Each state draws into session->canvas and calls
 * present(), which adds the "one at a time" toast when it's showing.
 */
class DataPetState : public FDNConnectState {
public:
    DataPetState(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator, int stateId);

    void onStateMounted(FDN* fdn) final;
    void onStateLoop(FDN* fdn) final;
    void onStateDismounted(FDN* fdn) final;

    /** The app's transitions: true when this state has asked for @p target. */
    bool wants(int target) const { return requested == target; }

protected:
    virtual void enter(FDN* fdn) { (void)fdn; }
    virtual void tick(FDN* fdn) { (void)fdn; }
    virtual void leave(FDN* fdn) { (void)fdn; }
    virtual void onButton(FDN* fdn, DataPetButton button) { (void)fdn; (void)button; }
    /** False for Attract and Goodbye, which run with nobody (or nobody yet) plugged in. */
    virtual bool ownsPlayer() const { return true; }

    /** The first request in a loop wins; later ones that tick are ignored. */
    void go(int target);
    /** True once every @p periodMs; drives animation frames. */
    bool nextFrame(unsigned long periodMs);
    void present(FDN* fdn);
    bool jackCabled(SerialIdentifier jack) const;

    DataPetSession* session;
    uint32_t frame = 0;

private:
    static void onNext(void* context);
    static void onConfirm(void* context);
    static void onBack(void* context);
    void checkSecondPlayer();
    void takeRemoteButtons();

    enum : uint8_t { PRESSED_NEXT = 1, PRESSED_CONFIRM = 2, PRESSED_BACK = 4 };
    uint8_t pressed = 0;
    int requested = -1;
    SimpleTimer frameTimer;
    DebouncedCondition unplugged;
};

// ── States ──────────────────────────────────────────────────────────────────

/** The egg wobbling and "PLUG IN": waits for a PDN to cable in and say hello. */
class DataPetAttract : public DataPetState {
public:
    DataPetAttract(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator);

protected:
    void enter(FDN* fdn) override;
    void tick(FDN* fdn) override;
    void leave(FDN* fdn) override;
    bool ownsPlayer() const override { return false; }

private:
    static constexpr unsigned long HEALTH_INTERVAL_MS = 30000;
    // A PDN on firmware without the node-link hello never says hello.
    static constexpr unsigned long HELLO_WAIT_MS = 6000;

    void checkHealth();
    void render(FDN* fdn);

    SimpleTimer healthTimer;
    SimpleTimer helloWait;
    bool waitingForHello = false;
};

/** POST /v1/session, then routes on the reply. */
class DataPetLoading : public DataPetState {
public:
    DataPetLoading(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator);

protected:
    void enter(FDN* fdn) override;
    void tick(FDN* fdn) override;

private:
    // Keeps the loading glyphs up long enough to read as a moment, not a flicker.
    static constexpr unsigned long MIN_SHOW_MS = 900;

    SimpleTimer minShow;
    int routeTo = -1;
};

/** The egg cracks with each B; the third crack hatches it on the server. */
class DataPetHatch : public DataPetState {
public:
    DataPetHatch(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator);

protected:
    void enter(FDN* fdn) override;
    void tick(FDN* fdn) override;
    void onButton(FDN* fdn, DataPetButton button) override;

private:
    static constexpr int CRACKS_TO_HATCH = 3;

    void render(FDN* fdn);

    int cracks = 0;
    bool sending = false;
    UUIDBytes requestId;
};

/** The creature, its mood, the stage label and up to four stat bars. */
class DataPetHome : public DataPetState {
public:
    DataPetHome(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator);

protected:
    void enter(FDN* fdn) override;
    void tick(FDN* fdn) override;
    void onButton(FDN* fdn, DataPetButton button) override;

private:
    void render(FDN* fdn);
};

/** The server's action list (known kinds only) plus STATS. */
class DataPetMenu : public DataPetState {
public:
    DataPetMenu(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator);

protected:
    void enter(FDN* fdn) override;
    void tick(FDN* fdn) override;
    void onButton(FDN* fdn, DataPetButton button) override;

private:
    static constexpr unsigned long IDLE_BACK_MS = 20000;
    static constexpr int STATS_ITEM = -1;

    void buildItems();
    void render(FDN* fdn);
    void sendInstant(int actionIndex);

    int items[DataPetWire::MAX_ACTIONS + 1] = {};
    int itemCount = 0;
    int cursor = 0;
    bool sending = false;
    UUIDBytes requestId;
    SimpleTimer idleTimer;
};

/** Every stat, full width, and the creature's age in open minutes. */
class DataPetStats : public DataPetState {
public:
    DataPetStats(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator);

protected:
    void enter(FDN* fdn) override;
    void onButton(FDN* fdn, DataPetButton button) override;
};

/** TIMING_GAME: a marker sweeps the bar; B inside the zone is a hit. */
class DataPetPlayGame : public DataPetState {
public:
    DataPetPlayGame(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator);

protected:
    void enter(FDN* fdn) override;
    void tick(FDN* fdn) override;
    void onButton(FDN* fdn, DataPetButton button) override;

private:
    static constexpr int BAR_X = 4;
    static constexpr int BAR_W = 120;
    static constexpr unsigned long RESULT_SHOW_MS = 700;

    void render(FDN* fdn);
    void finish();

    DataPetWire::TimingGame game;
    float position = 0.0f;   // 0..100 along the bar
    float direction = 1.0f;
    unsigned long lastTickMs = 0;
    int round = 0;
    int hits = 0;
    bool lastWasHit = false;
    bool sending = false;
    SimpleTimer resultTimer;
    UUIDBytes requestId;
};

/** The server's reaction text with a little animation and a buzz. */
class DataPetReaction : public DataPetState {
public:
    DataPetReaction(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator);

protected:
    void enter(FDN* fdn) override;
    void tick(FDN* fdn) override;
    void onButton(FDN* fdn, DataPetButton button) override;

private:
    static constexpr unsigned long SHOW_MS = 2800;

    void render(FDN* fdn);
    void done();

    SimpleTimer showTimer;
};

/** A flash, then the new stage. */
class DataPetEvolve : public DataPetState {
public:
    DataPetEvolve(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator);

protected:
    void enter(FDN* fdn) override;
    void tick(FDN* fdn) override;
    void onButton(FDN* fdn, DataPetButton button) override;

private:
    static constexpr int FLASHES = 6;
    static constexpr unsigned long SHOW_MS = 3500;

    void render(FDN* fdn);

    int flashes = 0;
    SimpleTimer showTimer;
};

/**
 * A screen with a message that ends the session: not registered, asleep (event closed),
 * no event, signal lost, PDN needs an update. Leaves on unplug, any button, or a timeout.
 */
class DataPetMessage : public DataPetState {
public:
    DataPetMessage(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator,
                   int stateId, const char* title, const char* body, bool sleepingCreature);

protected:
    void enter(FDN* fdn) override;
    void tick(FDN* fdn) override;
    void onButton(FDN* fdn, DataPetButton button) override;

private:
    static constexpr unsigned long SHOW_MS = 9000;

    void render(FDN* fdn);
    void dismiss();

    const char* title;
    const char* body;
    bool sleepingCreature;
    SimpleTimer showTimer;
};

/** A wave goodbye, then back to Attract. Runs after the player has gone. */
class DataPetGoodbye : public DataPetState {
public:
    DataPetGoodbye(DataPetSession* session, RemoteDeviceCoordinator* remoteDeviceCoordinator);

protected:
    void enter(FDN* fdn) override;
    void tick(FDN* fdn) override;
    bool ownsPlayer() const override { return false; }

private:
    static constexpr unsigned long SHOW_MS = 1800;

    void render(FDN* fdn);

    SimpleTimer showTimer;
};
