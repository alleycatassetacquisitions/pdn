#pragma once

#include "game/player.hpp"
#include "game/record-key.hpp"

/** Owns the session `Player` and registration PIN for fetch / gameplay handoff. */
class PlayerProvider {
public:
    static constexpr size_t REGISTRATION_PIN_BUFFER_SIZE = 5;

    /** @return the session player (never null). */
    Player* getPlayer();

    /** @return the session player (never null). */
    const Player* getPlayer() const;

    /** @return true when the owned player has a registration profile. */
    bool hasPlayer() const;

    /** Clears registration profile, the PIN, and the independent per-player record key. */
    void clear();

    /** Returns the record key holder, never null. Ordinary PIN does not set it. */
    RecordKey* getRecordKey();

    /** Stores the four-digit pairing PIN entered before fetch. */
    void setRegistrationPin(const char* pin);

    /** @return true when a registration PIN is stored. */
    bool hasRegistrationPin() const;

    /** @return the stored registration PIN, or an empty string when none is stored. */
    const char* getRegistrationPin() const;

    /** Seeds RNG on the owned player from the stored registration PIN. */
    void applyRngSeedFromRegistrationPin();

private:
    Player player;
    RecordKey recordKey;
    char registrationPin[REGISTRATION_PIN_BUFFER_SIZE] = {};
    bool pinStored = false;
};
