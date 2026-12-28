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
    /** True when the opponent jack leads to a same-role peer outside a ring. */
    bool isSupporter() const;
    /** True when this hunter has a connected bounty on its opponent jack outside a ring. */
    bool canInitiateMatch() const;
    /**
     * Connected same-role branch on the supporter jack, nearest supporter first.
     */
    std::vector<std::array<uint8_t, 6>> getSupporterChainPeers() const;

    /** Broadcasts a challenger event to the chain; only win and loss events are retried. */
    void sendGameEventToSupporters(ChainGameEventType eventType);
    /** Records the local supporter press and sends it if the challenger is known. */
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

    /** Acknowledges a numbered win or loss event to its challenger. */
    void sendGameEventAck(const uint8_t* toMac, uint8_t seqId);

    /** Stops retries for the supporter that acknowledged this game event. */
    void onChainGameEventAckReceived(const uint8_t* fromMac, uint8_t seqId);

    /** Accepts only broadcasts sent by, and naming, this supporter's current challenger. */
    bool isEventFromOwnChallenger(const uint8_t* senderMac,
                                  const uint8_t* eventChallengerMac) const;

    /**
     * Replaces the branch reported by the connected same-role supporter-jack peer.
     */
    void onChainJoinReceived(const uint8_t* fromMac, const ChainJoinPayload& report);
    /** Records a supporter press from originatorMac; chain membership is filtered when read. */
    void onConfirmReceived(const uint8_t* originatorMac);
    /** Updates challenger identity and supporter membership after a topology change. */
    void onChainStateChanged();

    /** Returns the draw-time bonus in milliseconds earned by confirmed supporters. */
    unsigned long getBoostMs() const;
    /** Counts distinct presses from supporters in this challenger's current chain. */
    size_t getConfirmedSupporterCount() const;
    /** Clears the challenger's roll call without changing chain membership. */
    void clearSupporterConfirms();

    /** Returns the MAC of the Challenger this device follows, or nullptr if none. */
    const uint8_t* getChallengerMac() const;
    /** Updates the cached challenger from an opponent-jack role announce. */
    void onRoleAnnounceReceived(const uint8_t* fromMac, const uint8_t* challengerMac);

    /** Sends the cached Challenger MAC to the connected supporter-jack peer. */
    void broadcastRoleAndChallenger();

    /** Processes ring changes, pending retries and periodic role announcements. */
    void sync();

    static constexpr unsigned long BOOST_PER_SUPPORTER_MS = 15;
    /** A match scores at most 18 presses, independently of the enrollment capacity. */
    static constexpr unsigned long getMaxBoostMs() { return 18 * BOOST_PER_SUPPORTER_MS; }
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

    SerialIdentifier opponentJack() const;
    SerialIdentifier supporterJack() const;

    void reportSupporterBranch();
    void refreshDirectSupporter();
    void removeConfirm(const uint8_t* mac);

    std::optional<bool> peerIsHunter(SerialIdentifier jack) const;

    // Ceiling shared by the roll call and the supporter roster: the longest
    // supporter chain a match is built for. Both buffers hold one MAC per
    // supporter, so one number bounds both.
    static constexpr size_t MAX_CHAIN_SUPPORTERS = ChainJoinPayload::MAX_SUPPORTERS;
    using MacSlots = std::array<std::array<uint8_t, 6>, MAX_CHAIN_SUPPORTERS>;

    static bool containsMac(const MacSlots& slots, size_t count, const uint8_t* mac);
    bool wasInRing = false;

    std::atomic<bool> confirmSent{false};

    // Every press we have heard this round, member or not. Membership is applied
    // when the count is read, not here, because a confirm can beat the kChainJoin
    // that puts its originator in the roster and the sender gets no signal it was
    // dropped. Deciding late means an early confirm starts counting the moment
    // its join lands, and an unplugged supporter stops counting, with nothing to
    // re-offer or evict on a topology event.
    //
    // Unknown early presses may use spare slots, but never displace a member.
    MacSlots receivedConfirms{};
    std::atomic<size_t> receivedConfirmCount{0};
    size_t nextPendingConfirm = 0;

    MacSlots supporterRoster{};
    size_t supporterRosterCount = 0;
    uint8_t lastReportSeqId = 0;
    SimpleTimer branchReportTimer;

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
