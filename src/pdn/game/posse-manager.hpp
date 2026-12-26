#pragma once

#include <array>
#include <atomic>
#include <optional>
#include <vector>
#include <cstdint>
#include <cstring>
#include "game/player.hpp"
#include "device/remote-device-coordinator.hpp"
#include "device/wireless-manager.hpp"
#include "device/drivers/peer-comms-types.hpp"
#include "device/drivers/serial-wrapper.hpp"
#include "wireless/resender.hpp"
#include "wireless/reliable-channel.hpp"

enum class ChainGameEventType : uint8_t {
    COUNTDOWN = 0,
    DRAW = 1,
    WIN = 2,
    LOSS = 3,
};

// seqId = 0 is a sentinel meaning "no ACK expected, no retry". Used for
// COUNTDOWN and DRAW which are time-critical and must not arrive late.
// WIN and LOSS use a nonzero seqId and are retransmitted until ACKed or
// the frame's span runs out.
//
// challengerMac names the challenger the event came from. Game events go out as one
// broadcast frame, so the sender's MAC says nothing about which chain the event
// belongs to; this field is what each supporter filters on.
struct ChainGameEventPayload {
    uint8_t eventType;
    uint8_t seqId;
    uint8_t challengerMac[6];
} __attribute__((packed));

class PosseManager {
public:
    /** Requires a live rdc and owns its single-subscriber topology/context callback slots. */
    PosseManager(Player* player, WirelessManager* wirelessManager, RemoteDeviceCoordinator* rdc);
    /** Drops the coordinator subscriptions the constructor took, which hold `this`. */
    virtual ~PosseManager();

    /** True when this device is the Challenger at the head of its Posse chain. */
    bool isChallenger() const;
    /** Checks whether this player supports a challenger. */
    bool isSupporter() const;
    /** Checks whether the current chain role permits a match. */
    bool canInitiateMatch() const;
    /**
     * This challenger's supporter chain at any depth: the direct supporter-jack
     * peer, which a cable proves, plus every device that named this one as its
     * challenger in a kChainJoin. Empty inside a ring, which has no challenger.
     */
    std::vector<std::array<uint8_t, 6>> getSupporterChainPeers() const;

    /** Relays the event to this challenger's supporters. */
    void sendGameEventToSupporters(ChainGameEventType eventType);
    /** Sends this supporter's confirmation to the challenger. */
    void sendConfirm();

    /**
     * Re-sends the confirm this device is standing on to whichever challenger it
     * now holds. No-op until a press has produced one, so a topology event can
     * never register a supporter who never pressed.
     */
    void resendConfirm();

    /**
     * Supporter-side view of an inbound chain game event. A COUNTDOWN voids the
     * standing confirm: the challenger wipes its roll call at that same moment, so
     * re-sending the old press would register a supporter for a round it has not
     * yet answered.
     */
    void onChainGameEventReceived(uint8_t eventType);

    /** Acknowledges the specified event sequence to its sender. */
    void sendGameEventAck(const uint8_t* toMac, uint8_t seqId);

    /** Processes a supporter's acknowledgment of an event. */
    void onChainGameEventAckReceived(const uint8_t* fromMac, uint8_t seqId);

    /**
     * True when a broadcast game event names the challenger this device follows.
     * The frame reaches every device in radio range, so this is the only thing
     * separating our challenger's round from a neighbouring chain's.
     */
    bool isEventFromOwnChallenger(const uint8_t* eventChallengerMac) const;

    /**
     * Challenger-side: records `supporterMac` as part of this device's chain, so
     * a press from a device it shares no cable with can be counted. Ignores a
     * join naming any challenger but this device.
     */
    void onChainJoinReceived(const uint8_t* supporterMac, const uint8_t* joinChallengerMac);
    /** Records a supporter press from originatorMac; chain membership is filtered when read. */
    void onConfirmReceived(const uint8_t* originatorMac);
    /** Updates posse state after a change in chain membership. */
    void onChainStateChanged();

    /** Returns the supporter bonus in milliseconds. */
    unsigned long getBoostMs() const;
    /** Counts supporters whose confirmations are active. */
    size_t getConfirmedSupporterCount() const;
    /** Resets confirmations for the next match. */
    void clearSupporterConfirms();

    /** Returns the MAC of the Challenger this device follows, or nullptr if none. */
    const uint8_t* getChallengerMac() const;
    /** Updates the cached challenger from an opponent-jack role announce. */
    void onRoleAnnounceReceived(const uint8_t* fromMac, const uint8_t* challengerMac);

    /** Sends the cached Challenger MAC to the connected supporter-jack peer. */
    void broadcastRoleAndChallenger();

    /** Advances outstanding posse messages and their timers. */
    void sync();

    static constexpr unsigned long BOOST_PER_SUPPORTER_MS = 15;
    /** The boost with every supporter slot confirmed: the most a draw can earn. */
    static constexpr unsigned long getMaxBoostMs() {
        return MAX_CHAIN_SUPPORTERS * BOOST_PER_SUPPORTER_MS;
    }
    /**
     * Longer than the retry span, so an announce sent on a backstop tick runs out
     * its span before the next tick can supersede it.
     */
    static constexpr unsigned long ROLE_ANNOUNCE_BACKSTOP_MS = Resender::STALE_AFTER_MS;

    struct RetryStats {
        uint32_t sends = 0;
        uint32_t retries = 0;
        uint32_t abandons = 0;
        uint32_t ackLatencyMsSum = 0;
        uint32_t ackCount = 0;
    };
    /** Cumulative resender counts plus delivery latency sampled on kRoleAnnounce (to SEND_SUCCESS) and kChainGameEvent (to Ack). */
    RetryStats getRetryStats() const {
        const Resender::Stats& carried = resender.getStats();
        return {carried.sends, carried.retries, carried.abandons,
                ackLatencyMsSum, ackCount};
    }

private:
    // Delivery-time samples only; the retry counts live on the Resender.
    uint32_t ackLatencyMsSum = 0;
    uint32_t ackCount = 0;
    Player* player;
    WirelessManager* wirelessManager;
    RemoteDeviceCoordinator* rdc;

    SerialIdentifier opponentJack() const;
    SerialIdentifier supporterJack() const;

    // Tells the challenger this device follows that it exists. The challenger cannot
    // discover a supporter it shares no cable with any other way.
    void announceToChallenger();

    std::optional<bool> peerIsHunter(SerialIdentifier jack) const;

    // Slot count shared by the roll call and the supporter roster; one MAC per
    // supporter.
    static constexpr size_t MAX_CHAIN_SUPPORTERS = 18;
    using MacSlots = std::array<std::array<uint8_t, 6>, MAX_CHAIN_SUPPORTERS>;

    // Appends `mac` to a slot buffer, deduped. Full means overwrite oldest, not
    // refuse newest: refusing would let anything on the channel — the packet
    // handler cannot prove a sender is a member — wedge the slots shut and
    // silence every real supporter for the round.
    static void recordMac(MacSlots& slots, std::atomic<size_t>& count,
                          size_t& writeIndex, const uint8_t* mac);
    static bool containsMac(const MacSlots& slots, size_t count, const uint8_t* mac);

    size_t lastSupporterChainCount = 0;
    bool wasInRing = false;

    std::atomic<bool> confirmSent{false};

    // Every press heard this round, member or not; membership is applied when
    // counted because a confirm can beat its kChainJoin. Fixed slots give
    // recordMac's overwrite-oldest a hard ceiling.
    MacSlots receivedConfirms{};
    std::atomic<size_t> receivedConfirmCount{0};
    size_t receivedConfirmWrite = 0;

    // Supporters that named this device as their challenger. Everything past the
    // direct supporter-jack peer lives here and nowhere else: the role cascade
    // only travels downstream, so a challenger has no way to see the far end of
    // its own chain until that end says so.
    MacSlots supporterRoster{};
    std::atomic<size_t> supporterRosterCount{0};
    size_t supporterRosterWrite = 0;

    std::optional<std::array<uint8_t, 6>> challengerMac;

    // Tracks whether the current (peer, challenger) pair was MAC-acked (SEND_SUCCESS).
    struct RoleAnnounceState {
        std::array<uint8_t, 6> peer{};
        std::array<uint8_t, 6> challenger{};
        uint8_t seqId = 0;
        bool delivered = false;

        /** True when this records a delivered announce of exactly `content`. */
        bool told(const RoleAnnounceState& content) const {
            return delivered && peer == content.peer && challenger == content.challenger;
        }
    };
    std::optional<RoleAnnounceState> supporterAnnounce;

    uint8_t nextGameEventSeqId = 1;

    Resender resender;

    ReliableChannel<RoleAnnouncePayload> roleAnnounceChannel;
    ReliableChannel<ChainConfirmPayload> chainConfirmChannel;
    ReliableChannel<ChainJoinPayload> chainJoinChannel;

    void recordAnnounceDelivered(uint8_t seqId, const uint8_t* mac);

    SimpleTimer roleAnnounceSentTimer;
    SimpleTimer gameEventSentTimer;
    SimpleTimer roleAnnounceBackstopTimer;
};
