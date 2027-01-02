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

/** Standing opponent side for a posse; the other side takes supporters. */
inline SerialIdentifier getOpponentJack(bool hunter) {
    return hunter ? SerialIdentifier::OUTPUT_JACK : SerialIdentifier::INPUT_JACK;
}

/** Both the invitation and local posse isolation follow the selected cable. */
inline bool isSoloDuelJack(SerialIdentifier jack, bool hunter) {
    return jack != getOpponentJack(hunter);
}

/** A half-open standing jack blocks reversal. Only a Connected PDN can exchange invitations. */
inline std::optional<SerialIdentifier> getConnectedDuelJack(RemoteDeviceCoordinator& coordinator,
                                                            bool hunter) {
    SerialIdentifier jack = getOpponentJack(hunter);
    JackStatus status = coordinator.getJackStatus(jack);
    if (status == JackStatus::DISCONNECTED) {
        jack = getOpponentJack(!hunter);
        status = coordinator.getJackStatus(jack);
    }
    if (status != JackStatus::CONNECTED || coordinator.getPeerDeviceType(jack) != DeviceType::PDN)
        return std::nullopt;
    return jack;
}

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
// championMac names the champion the event came from. Game events go out as one
// broadcast frame, so the sender's MAC says nothing about which chain the event
// belongs to; this field is what each supporter filters on.
struct ChainGameEventPayload {
    uint8_t eventType;
    uint8_t seqId;
    uint8_t championMac[6];
} __attribute__((packed));

class PosseManager {
public:
    /** Requires a live rdc and owns its single-subscriber topology/context callback slots. */
    PosseManager(Player* player, WirelessManager* wirelessManager, RemoteDeviceCoordinator* rdc);
    /** Drops the coordinator subscriptions the constructor took, which hold `this`. */
    virtual ~PosseManager();

    /** True when this device is the Champion at the head of its Posse chain. */
    bool isChampion() const;
    /** True for a same-role opponent-jack peer outside rings and solo Duels. */
    bool isSupporter() const;
    /** The connected opposite-role PDN's eligible jack, if any. */
    std::optional<SerialIdentifier> getDuelOpponentJack() const;
    /** Checks role and ring eligibility for an already connected Duel peer. */
    bool canDuelWithPeer(SerialIdentifier jack) const;
    /** Keep a reversed Duel independent of same-side cables until the match app exits. */
    void setSoloDuel(bool active);
    /** Direct teammate and joined peers; empty in rings, solo Duels or without that teammate. */
    std::vector<std::array<uint8_t, 6>> getSupporterChainPeers() const;

    /** Broadcasts a champion event to the chain; only win and loss events are retried. */
    void sendGameEventToSupporters(ChainGameEventType eventType);
    /** Records the local supporter press and sends it if the champion is known. */
    void sendConfirm();

    /**
     * Re-sends the confirm this device is standing on to whichever champion it
     * now holds. No-op until a press has produced one, so a topology event can
     * never register a supporter who never pressed.
     */
    void resendConfirm();

    /**
     * Supporter-side view of an inbound chain game event. A COUNTDOWN voids the
     * standing confirm: the champion wipes its roll call at that same moment, so
     * re-sending the old press would register a supporter for a round it has not
     * yet answered.
     */
    void onChainGameEventReceived(uint8_t eventType);

    /** Acknowledges a numbered win or loss event to its champion. */
    void sendGameEventAck(const uint8_t* toMac, uint8_t seqId);

    /** Stops retries for the supporter that acknowledged this game event. */
    void onChainGameEventAckReceived(const uint8_t* fromMac, uint8_t seqId);

    /**
     * True when a broadcast game event names the champion this device follows.
     * The frame reaches every device in radio range, so this is the only thing
     * separating our champion's round from a neighbouring chain's.
     */
    bool isEventFromOwnChampion(const uint8_t* eventChampionMac) const;

    /**
     * Champion-side: records `supporterMac` as part of this device's chain, so
     * a press from a device it shares no cable with can be counted. Ignores a
     * join naming any champion but this device.
     */
    void onChainJoinReceived(const uint8_t* supporterMac, const uint8_t* joinChampionMac);
    /** Records a supporter press from originatorMac; chain membership is filtered when read. */
    void onConfirmReceived(const uint8_t* originatorMac);
    /** Updates champion identity and supporter membership after a topology change. */
    void onChainStateChanged();

    /** Returns the draw-time bonus in milliseconds earned by confirmed supporters. */
    unsigned long getBoostMs() const;
    /** Counts distinct presses from supporters in this champion's current chain. */
    size_t getConfirmedSupporterCount() const;
    /** Clears the champion's roll call without changing chain membership. */
    void clearSupporterConfirms();

    /** Returns the MAC of the Champion this device follows, or nullptr if none. */
    const uint8_t* getChampionMac() const;
    /** Updates the cached champion from an opponent-jack role announce. */
    void onRoleAnnounceReceived(const uint8_t* fromMac, const uint8_t* championMac);

    /** Announces the effective champion to the connected supporter-jack peer. */
    void broadcastRoleAndChampion();

    /** Processes ring changes, pending retries and periodic role announcements. */
    void sync();

    static constexpr unsigned long BOOST_PER_SUPPORTER_MS = 15;
    /** The boost with every supporter slot confirmed: the most a draw can earn. */
    static constexpr unsigned long getMaxBoostMs() {
        return MAX_CHAIN_SUPPORTERS * BOOST_PER_SUPPORTER_MS;
    }
    /** Must exceed the retry span so the backstop does not supersede a live entry and reset its
     * retry window. */
    static constexpr unsigned long ROLE_ANNOUNCE_BACKSTOP_MS = Resender::STALE_AFTER_MS;

    struct RetryStats {
        uint32_t sends = 0;
        uint32_t retries = 0;
        uint32_t abandons = 0;
        uint32_t ackLatencyMsSum = 0;
        uint32_t ackCount = 0;
    };
    /** Cumulative resender counts plus delivery latency sampled on kRoleAnnounce (to SEND_SUCCESS)
     * and kChainGameEvent (to Ack). */
    RetryStats getRetryStats() const {
        const Resender::Stats& carried = resender.getStats();
        return {carried.sends, carried.retries, carried.abandons, ackLatencyMsSum, ackCount};
    }

private:
    // Delivery-time samples only; the retry counts live on the Resender.
    uint32_t ackLatencyMsSum = 0;
    uint32_t ackCount = 0;
    Player* player;
    WirelessManager* wirelessManager;
    RemoteDeviceCoordinator* rdc;
    bool soloDuelActive = false;

    SerialIdentifier opponentJack() const;
    SerialIdentifier supporterJack() const;

    // Tells the champion this device follows that it exists. The champion cannot
    // discover a supporter it shares no cable with any other way.
    void announceToChampion();

    std::optional<bool> peerIsHunter(SerialIdentifier jack) const;

    // Ceiling shared by the roll call and the supporter roster: the longest
    // supporter chain a match is built for. Both buffers hold one MAC per
    // supporter, so one number bounds both.
    static constexpr size_t MAX_CHAIN_SUPPORTERS = 18;
    using MacSlots = std::array<std::array<uint8_t, 6>, MAX_CHAIN_SUPPORTERS>;

    // Appends `mac` to a slot buffer, deduped. Full means overwrite oldest, not
    // refuse newest: refusing would let anything on the channel — the packet
    // handler cannot prove a sender is a member — wedge the slots shut and
    // silence every real supporter for the round.
    static void recordMac(MacSlots& slots, std::atomic<size_t>& count, size_t& writeIndex,
                          const uint8_t* mac);
    static bool containsMac(const MacSlots& slots, size_t count, const uint8_t* mac);

    size_t lastSupporterChainCount = 0;
    bool wasInRing = false;

    std::atomic<bool> confirmSent{false};

    // Every press we have heard this round, member or not. Membership is applied
    // when the count is read, not here, because a confirm can beat the kChainJoin
    // that puts its originator in the roster and the sender gets no signal it was
    // dropped. Deciding late means an early confirm starts counting the moment
    // its join lands, and an unplugged supporter stops counting, with nothing to
    // re-offer or evict on a topology event.
    //
    // Fixed slots rather than a vector: packets append to this while a match is
    // running and the press path scans it to price the shot, so it must not
    // allocate, and the overwrite contract above needs a hard ceiling to be
    // expressible at all.
    MacSlots receivedConfirms{};
    std::atomic<size_t> receivedConfirmCount{0};
    size_t receivedConfirmWrite = 0;

    // Supporters that named this device as their champion. Everything past the
    // direct supporter-jack peer lives here and nowhere else: the role cascade
    // only travels downstream, so a champion has no way to see the far end of
    // its own chain until that end says so.
    MacSlots supporterRoster{};
    std::atomic<size_t> supporterRosterCount{0};
    size_t supporterRosterWrite = 0;

    std::optional<std::array<uint8_t, 6>> championMac;

    // Tracks whether the current (peer, champion) pair was MAC-acked (SEND_SUCCESS).
    struct RoleAnnounceState {
        std::array<uint8_t, 6> peer{};
        std::array<uint8_t, 6> champion{};
        uint8_t seqId = 0;
        bool delivered = false;

        /** True when this records a delivered announce of exactly `content`. */
        bool told(const RoleAnnounceState& content) const {
            return delivered && peer == content.peer && champion == content.champion;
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
