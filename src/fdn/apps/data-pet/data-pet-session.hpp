#pragma once

#include <cstdint>

#include "apps/data-pet/data-pet-client.hpp"
#include "apps/data-pet/ui/data-pet-canvas.hpp"
#include "data-pet/data-pet-codec.hpp"
#include "device/drivers/serial-wrapper.hpp"
#include "device/fdn.hpp"
#include "utils/simple-timer.hpp"
#include "utils/uuid-bytes.hpp"
#include "wireless/node-link.hpp"

/** LED colours and haptic patterns, kept subtle (plan §4). */
class DataPetFx {
public:
    enum class Buzz { TAP, CONFIRM, PURR, CELEBRATE };

    void pulse(FDN* fdn, uint8_t r, uint8_t g, uint8_t b, uint8_t peak, uint8_t speed);
    void lightsOff(FDN* fdn);
    void buzz(Buzz pattern);
    /** Advances the haptic pattern; call every loop. */
    void update(FDN* fdn);
    void stop(FDN* fdn);

private:
    // A pattern is up to 8 on/off steps of (intensity, milliseconds).
    struct Step { uint8_t intensity; uint16_t ms; };
    Step steps[8] = {};
    int stepCount = 0;
    int stepIndex = -1;
    SimpleTimer stepTimer;
};

/**
 * Everything the DataPet states share: the server client, who is plugged in, the last
 * creature the server sent, and the frame they all draw into. One player at a time.
 */
struct DataPetSession {
    DataPetSession(const DataPetServerConfig& config, NodeLinkHost* link)
        : client(config), link(link) {}

    DataPetClient client;
    NodeLinkHost* link;
    DataPetCanvas canvas;
    DataPetFx fx;

    // The player who owns the session, from the first jack to say hello.
    bool hasPlayer = false;
    SerialIdentifier jack = SerialIdentifier::INPUT_JACK;
    uint8_t peerMac[6] = {};
    UUIDBytes playerId;

    // After a session ends with the PDN still cabled, that PDN is ignored until it unplugs,
    // so Attract doesn't start it again at once.
    bool hasDismissed = false;
    SerialIdentifier dismissedJack = SerialIdentifier::INPUT_JACK;

    // The server's latest view; every reply that carries a creature replaces it.
    bool hasCreature = false;
    DataPetWire::Creature creature;
    DataPetWire::Reaction reaction;
    char evolvedTo[DataPetWire::ID_BUFFER_SIZE] = {};

    // Menu selection carried into PlayGame.
    int selectedAction = -1;

    // Attract's last /health check.
    bool serverOnline = true;

    // The second-PDN toast, shown once per cabling.
    SimpleTimer toastTimer;
    bool secondPlayerWarned = false;

    void beginPlayer(SerialIdentifier jack, const uint8_t* mac, const UUIDBytes& playerId);
    /** Forgets the player (keeping the creature for Goodbye); @p stillCabled marks the jack
     *  dismissed until it unplugs. */
    void endPlayer(bool stillCabled);
    void takeCreature(const DataPetWire::Creature& creature);
    void takeReaction(const DataPetWire::Reaction& reaction, const char* evolvedTo);
    void clearReaction();
    /** Takes the creature and reaction from a hatch or action reply. */
    void applyOutcome(const DataPetWire::ActionOutcome& outcome);

    /** A fresh 16-byte id for an idempotent hatch or action request. */
    static UUIDBytes newRequestId();
};
