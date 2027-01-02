/*
    This class is responsible for managing the matches.
    It will be responsible for creating, updating and deleting matches.
    In addition to creating and updating matches, this class is responsible for
    saving and loading matches from EEPROM. In addition to saving/loading from
    EEPROM, this class will be responsible for serializing and deserializing
    matches to and from a JSON array.
*/
#pragma once

#include <array>
#include <functional>
#include <optional>
#include <vector>
#include <string>
#include "device/drivers/button.hpp"
#include "device/remote-device-coordinator.hpp"
#include "game/draw.hpp"
#include "game/match.hpp"
#include "game/player.hpp"
#include "utils/simple-timer.hpp"
#include "wireless/mac-functions.hpp"
#include "wireless/match-packet.hpp"
#include "wireless/reliable-channel.hpp"
#include "wireless/resender.hpp"
#include "device/drivers/storage-interface.hpp"

class ShootoutManager;

// Preferences namespace and keys
inline constexpr const char MATCHES_PREFS_NAMESPACE[] = "matches";

struct LastMatchDisplay {
    // Effective draw times (raw minus boost); may be negative.
    long myTimeMs = 0;
    long opponentTimeMs = 0;
    unsigned long boostMs = 0;        // boost applied at own button press
    unsigned long penaltyMs = 0;      // early-press penalty applied at own button press
    bool hasData = false;
};

struct ActiveMatchState {
    bool matchIsReady = false;
    // The draw slot for THIS match, which a shootout assigns from MAC
    // ordering rather than from the player's standing role.
    bool localIsHunter = false;
    DrawStatus opponentDrawStatus = DrawStatus::MISSING;
    bool hasPressedButton = false;
    bool gracePeriodExpiredNoResult = false;
    // Bounty: seqId of the MATCH_ID_ACK whose delivery report is awaited (0 = none).
    uint8_t pendingAckSeqId = 0;
    // Earned at the local button press; taken off the raw time and shown.
    unsigned long boostMs = 0;
    unsigned long penaltyMs = 0;
    // The opponent frame's boost, held to PosseManager::getMaxBoostMs().
    unsigned long opponentBoostMs = 0;
    unsigned long matchLocalStartTime = 0;
    int buttonMasherCount = 0;
    std::optional<Match> match;
    std::array<uint8_t, 6> opponentMac = {};
    // Shootout opponents are assigned by the bracket, not by a cable.
    std::optional<SerialIdentifier> opponentJack;
};

class MatchManager {
public:
    /** Claims the kMatchCommand channel on wirelessManager (may be nullptr in tests). */
    explicit MatchManager(WirelessManager* wirelessManager);
    ~MatchManager();

    /** Only a mounted handler can accept an invitation. Clear it on dismount. */
    void setDuelInvitationHandler(std::function<bool(SerialIdentifier)> handler);

    /** Sends the Hunter's invitation on the selected Duel side. */
    void initializeMatch(const uint8_t* opponentMac,
                         SerialIdentifier jack = SerialIdentifier::OUTPUT_JACK);

    /** Primes the Bounty's match and acknowledges the invitation. */
    void receiveMatch(const char* matchId, const char* opponentId, bool opponentIsHunter,
                      const uint8_t* opponentMac,
                      SerialIdentifier jack = SerialIdentifier::INPUT_JACK);

    /**
     * Shootout mode: primes a match without the SEND_MATCH_ID handshake. Both
     * players call this independently on MATCH_START with the same derived
     * match ID and opposite `localIsHunter`, so each writes exactly one of the
     * match's two draw-time slots.
     */
    void initializeShootoutMatch(const char* matchId, uint8_t* opponentMac, bool localIsHunter);

    /** Expire stale invitations and report whether Idle must skip initiation this tick. */
    bool pollDuelHandshake();

    /** True once the match handshake has completed and countdown may begin. */
    bool isMatchReady() const;

    /** Only the negotiated peer on the original Duel cable can sustain the match. */
    bool isOpponentOn(SerialIdentifier jack) const;
    /** A reversed Duel cannot earn boosts or send supporter events. */
    bool isSoloDuel() const;

    /** Finalizes the active match (persisting non-shootout matches to storage) and clears active
     * match state. */
    bool finalizeMatch();

    bool setHunterDrawTime(unsigned long hunter_time_ms);
    bool setBountyDrawTime(unsigned long bounty_time_ms);

    /** Records the local timestamp when the match draw window starts. */
    void setMatchLocalStartTime(unsigned long localStartTimeMs);

    bool didWin();
    /** Effective local and opponent times, preserving no press and missing report separately. */
    std::array<int32_t, 2> shootoutTimes() const;

    /**
     * The draw slot this device fills for the active match. primeMatch is the
     * only writer and sets it alongside the match; the whole-struct reset clears
     * both, so there is no slot without a match behind it.
     */
    bool isLocalHunter() const { return activeMatchState.localIsHunter; }

    /** Timestamp when the match draw window started. */
    unsigned long getMatchLocalStartTime() const;

    bool matchResultsAreIn();

    /** True once the opponent's draw result has arrived for the active match. */
    bool getHasReceivedDrawResult() const;

    /** True once the local player has pressed the draw button for the active match. */
    bool getHasPressedButton() const;

    /** Returns the active match, or std::nullopt if none. */
    std::optional<Match>& getCurrentMatch() { return activeMatchState.match; }

    /** Serializes all stored matches to a JSON array string. */
    std::string toJson();

    /** Clears all matches from storage. */
    void clearStorage();

    /** Returns the number of stored matches. */
    size_t getStoredMatchCount();

    /** Clears the active match and resets all per-match state flags. */
    void clearCurrentMatch();

    /**
     * Clears the active match only when a shootout primed it, leaving a match the
     * cable handshake owns untouched.
     */
    void clearShootoutMatch();

    void setBoostProvider(std::function<unsigned long()> provider);

    /**
     * Result-screen snapshot that outlives the match, taken whole by finalizeMatch.
     */
    const LastMatchDisplay& getLastMatchDisplay() const { return lastMatchDisplay; }

    /** Supplies the connected PDN identity used to validate incoming Duel invitations. */
    void setRemoteDeviceCoordinator(RemoteDeviceCoordinator* rdc);

    // Shootout tournament suppresses the hunter/bounty role-mismatch rejection
    // so same-role matches in the bracket proceed. Injected by GameSession after
    // both managers are built.
    void setShootoutManager(ShootoutManager* shootoutManager);
    ShootoutManager* getShootoutManager() const;

    /** Dispatches an inbound match command (handshake or active-match event). */
    void listenForMatchEvents(const MatchCommand& command);

    /** Binds the player and storage this manager records matches against. */
    void initialize(Player* player, StorageInterface* storage);

    /** Drives the match channel's retries. */
    void sync();

    /** Button callback that records a valid match draw press and sends DRAW_RESULT. */
    parameterizedCallbackFunction getMatchButtonPush();

    parameterizedCallbackFunction getButtonMasher();

    /** Resets the early-press penalty counter at the start of a new countdown. */
    void clearButtonMasherCount();

    void sendNeverPressed(unsigned long pityTime);

    /** Mark the local press before evaluating result readiness. */
    void setReceivedButtonPush();
    /** Mark local expiry without a draw. */
    void setNeverPressed();

    /** A later draw report cannot undo a confirmed timeout. */
    void setReceivedDrawResult() {
        if (!getHasReceivedDrawResult()) activeMatchState.opponentDrawStatus = DrawStatus::VALID;
    }
    /** Mark the opponent's explicit timeout as a received result. */
    void setOpponentNeverPressed() { activeMatchState.opponentDrawStatus = DrawStatus::TIMEOUT; }

private:
    /** True when the bracket rather than a cable primed the active match. */
    bool currentMatchIsShootout() const;

    Player* player;

    std::function<unsigned long()> boostProvider;
    std::function<bool(SerialIdentifier)> acceptDuel;
    RemoteDeviceCoordinator* remoteDeviceCoordinator = nullptr;
    ShootoutManager* shootoutManager_ = nullptr;

    // A rejection clears the match but must not restart the invitation on every tick.
    SimpleTimer invitationTimer;
    ActiveMatchState activeMatchState;
    LastMatchDisplay lastMatchDisplay;

    parameterizedCallbackFunction matchButtonPush;
    parameterizedCallbackFunction buttonMasher;

    StorageInterface* storage;
    Resender resender;
    ReliableChannel<MatchPacket> matchChannel;
    /** @return the seqId the frame went out under. */
    uint8_t sendCommand(const uint8_t* mac, int command, const char* matchId, long drawTime,
                        unsigned long boostMs, bool isHunter);
    DrawInput getLocalDraw() const;
    DrawInput getOpponentDraw() const;
    /**
     * Appends a match to storage
     * @param match Match to save
     * @return true if save was successful
     */
    bool appendMatchToStorage(const Match* match);

    /**
     * Updates the stored match count
     */
    void updateStoredMatchCount(uint8_t count);

    /**
     * Reads a match from storage at the specified index
     * @param index Index of the match to read
     * @return New Match object if successful, nullptr if invalid
     */
    Match* readMatchFromStorage(uint8_t index);

    // Returns true when `command` belongs to the currently-active match and
    // was sent by that match's opponent. All post-handshake match commands
    // (MATCH_ID_ACK, MATCH_ROLE_MISMATCH, DRAW_RESULT, NEVER_PRESSED) must
    // pass this gate before mutating match state — otherwise any neighbor
    // in ESP-NOW range could forge a result for a match they're not in.
    // Invitations establish the peering and are checked against the cable instead.
    bool isFromActiveMatchOpponent(const MatchCommand& command) const;
    bool isOpponent(const uint8_t* peer) const;

    void primeMatch(const char* matchId, const uint8_t* opponentMac, bool localIsHunter);
};
