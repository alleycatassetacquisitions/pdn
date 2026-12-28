#include "game/posse-manager.hpp"
#include "device/drivers/logger.hpp"
#include "wireless/mac-functions.hpp"
#include <algorithm>

#ifdef NATIVE_BUILD
#include <random>
#else
#include <esp_random.h>
#endif

namespace {
// A nonce separates issuer sessions without flash writes. The low 32 bits
// order countdowns even for a supporter which missed some of the broadcasts.
uint64_t nextRoundId(uint64_t previous) {
    if (previous != 0 && static_cast<uint32_t>(previous) != UINT32_MAX) return previous + 1;
    uint32_t session;
#ifdef NATIVE_BUILD
    std::random_device random;
#endif
    do {
#ifdef NATIVE_BUILD
        session = random();
#else
        esp_fill_random(&session, sizeof(session));
#endif
    } while (session == 0 || session == previous >> 32);
    return (static_cast<uint64_t>(session) << 32) | 1;
}
}  // namespace

#define TAG "POSSE"

PosseManager::PosseManager(Player* player, WirelessManager* wirelessManager, RemoteDeviceCoordinator* rdc)
    : player(player)
    , wirelessManager(wirelessManager)
    , rdc(rdc)
    , wasInRing(rdc->isInRing())
    , resender(wirelessManager)
    // No abandon handler: a role announce that ran out its span is repaired by the
    // backstop in sync(), not by a callback.
    , roleAnnounceChannel(wirelessManager, &resender, PktType::kRoleAnnounce, nullptr)
    , chainConfirmChannel(wirelessManager, &resender, PktType::kChainConfirm, nullptr)
    , chainJoinChannel(wirelessManager, &resender, PktType::kChainJoin, nullptr) {
    refreshDirectSupporter();
    chainConfirmChannel.onReceive([this](const uint8_t* fromMac, const ChainConfirmPayload& p) {
        if (memcmp(fromMac, p.originatorMac, 6) == 0) onConfirmReceived(fromMac, p.roundId);
    });
    chainJoinChannel.onReceive(
    [this](const uint8_t* fromMac, const ChainJoinPayload& p) { onChainJoinReceived(fromMac, p); });
    // The radio's delivery report is this channel's ack; there is no reply
    // packet. Latency is read here because the channel reports delivery but does
    // not time it, and the peer is recorded as told here for the same reason:
    // this is the first moment it is true.
    // Receive rides the channel too, so the length check, the decode and the
    // duplicate suppression are the channel's rather than a second copy of them
    // in whoever routes the packet.
    roleAnnounceChannel.onReceive([this](const uint8_t* fromMac, const RoleAnnouncePayload& p) {
        onRoleAnnounceReceived(fromMac, p.challengerMac);
    });
    roleAnnounceChannel.setOnDelivered([this](uint8_t seqId, const uint8_t* mac) {
        ackLatencyMsSum += roleAnnounceSentTimer.getElapsedTime();
        ackCount++;
        recordAnnounceDelivered(seqId, mac);
    });
    // Subscribed here rather than by whoever builds this manager: an owner that
    // wires it is an owner every other caller has to imitate, and one that forgets
    // gets a manager that compiles, runs, and silently never reacts.
    rdc->setChainChangeCallback([this]() { onChainStateChanged(); });
    rdc->setOnContextReceived([this](SerialIdentifier jack, DeviceType, const uint8_t*, size_t) {
        if (jack == supporterJack() && supporterAnnounce.has_value()) {
            roleAnnounceChannel.cancel(supporterAnnounce->peer.data());
            supporterAnnounce.reset();
        }
        onChainStateChanged();
        if (jack == opponentJack()) resendConfirm();
    });
    // The ring latch moves with both cables still seated — applyUpstreamHead sets
    // and clears it off the HELLO parse, no jack edge — so a standing confirm has
    // to be re-sent from the role edge; no jack edge would carry it.
    rdc->setOnChainRoleChange([this](ChainRole) {
        if (this->rdc->isInRing() != wasInRing) onChainStateChanged();
        resendConfirm();
    });
    // Armed here because SimpleTimer::expired() is false while unarmed, so an
    // unarmed backstop never fires at all.
    roleAnnounceBackstopTimer.setTimer(ROLE_ANNOUNCE_BACKSTOP_MS);
}

PosseManager::~PosseManager() {
    rdc->setChainChangeCallback(nullptr);
    rdc->setOnContextReceived(nullptr);
    rdc->setOnChainRoleChange(nullptr);
}

SerialIdentifier PosseManager::opponentJack() const {
    return player->isHunter() ? SerialIdentifier::OUTPUT_JACK : SerialIdentifier::INPUT_JACK;
}

SerialIdentifier PosseManager::supporterJack() const {
    return player->isHunter() ? SerialIdentifier::INPUT_JACK : SerialIdentifier::OUTPUT_JACK;
}

std::optional<bool> PosseManager::peerIsHunter(SerialIdentifier jack) const {
    if (rdc->getPeerDeviceType(jack) != DeviceType::PDN) return std::nullopt;
    size_t len = 0;
    const uint8_t* raw = rdc->getPeerProfile(jack, len);
    if (raw == nullptr || len < sizeof(PlayerProfile)) return std::nullopt;
    return reinterpret_cast<const PlayerProfile*>(raw)->gameRole != 0;
}

bool PosseManager::containsMac(const MacSlots& slots, size_t count, const uint8_t* mac) {
    for (size_t i = 0; i < count; i++) {
        if (memcmp(slots[i].data(), mac, 6) == 0) return true;
    }
    return false;
}

bool PosseManager::isSupporter() const {
    return !rdc->isInRing() && rdc->getJackStatus(opponentJack()) == JackStatus::CONNECTED &&
           peerIsHunter(opponentJack()) == player->isHunter();
}

bool PosseManager::isChallenger() const {
    // Default-challenger: head of own-role chain. Demoted to supporter only
    // when a same-role peer sits on our opponent jack. Rings resolved by the
    // ring check: no challenger inside a ring.
    return !isSupporter() && !rdc->isInRing();
}

bool PosseManager::canInitiateMatch() const {
    if (!player->isHunter()) return false;
    // A closed ring is the shootout's topology; no 1v1 pairing forms inside one.
    if (rdc->isInRing()) return false;
    // Half-open gate. Connected means the peer's context landed over the radio,
    // so a path back exists. A jack that only reached Connecting has a peer MAC
    // off one inbound serial frame and nothing proving the peer can answer, and
    // a match pushed across it strands the initiator waiting for an ack.
    if (rdc->getJackStatus(opponentJack()) != JackStatus::CONNECTED) return false;
    return peerIsHunter(opponentJack()) == false;
}

std::vector<std::array<uint8_t, 6>> PosseManager::getSupporterChainPeers() const {
    if (rdc->isInRing()) return {};
    return {supporterRoster.begin(), supporterRoster.begin() + supporterRosterCount};
}

bool PosseManager::isEventFromOwnChallenger(const uint8_t* senderMac,
                                            const uint8_t* eventChallengerMac) const {
    const uint8_t* own = getChallengerMac();
    return own != nullptr && memcmp(own, senderMac, 6) == 0 &&
           memcmp(own, eventChallengerMac, 6) == 0;
}

void PosseManager::sendGameEventToSupporters(ChainGameEventType eventType) {
    if (!isChallenger()) return;

    // Start the round even without peers: a later join must not revive the last roll call.
    if (eventType == ChainGameEventType::COUNTDOWN) {
        issuedRoundId = nextRoundId(issuedRoundId);
        clearSupporterConfirms();
    }
    const uint8_t* selfMac = wirelessManager->getMacAddress();
    if (selfMac == nullptr) {
        LOG_E(TAG, "chain game event dropped: no local MAC");
        return;
    }

    // Supporters only gate the send and seed the ack tally; the frame itself is
    // addressed to nobody in particular.
    std::vector<std::array<uint8_t, 6>> peers = getSupporterChainPeers();
    if (peers.empty()) return;

    ChainGameEventPayload payload{};
    payload.event_type = static_cast<uint8_t>(eventType);
    payload.roundId = issuedRoundId;
    memcpy(payload.challengerMac, selfMac, 6);

    // WIN/LOSS are state-terminal for the supporter UI and must arrive or
    // the supporter display sticks on a stale screen until the next chain
    // event. They get seqIds and retry tracking.
    //
    // COUNTDOWN/DRAW are time-sensitive transient events. A late-arriving
    // retry of COUNTDOWN would falsely re-arm a supporter whose match has
    // already resolved; a late DRAW would disarm a supporter who just
    // entered a new COUNTDOWN. Keep them fire-and-forget: seqId=0.
    if (eventType == ChainGameEventType::WIN || eventType == ChainGameEventType::LOSS) {
        payload.seqId = nextGameEventSeqId++;
        if (nextGameEventSeqId == 0) nextGameEventSeqId = 1;
        gameEventSentTimer.setTimer(0);
        // A newer terminal event obsoletes the previous one for every supporter
        // at once: the supporter's screen shows the latest result, so an older
        // retransmit landing afterwards would flip it back. Dropping the prior
        // fan-out is what SendMode::SUPERSEDE_PER_TARGET does for unicast.
        resender.cancelAll(PktType::kChainGameEvent);
        resender.sendBroadcast(peers, PktType::kChainGameEvent, payload.seqId,
                               reinterpret_cast<const uint8_t*>(&payload), sizeof(payload));
    } else {
        // Fire-and-forget: no seqId, no ack owed, so it goes straight out. One
        // broadcast frame either way — addressing a supporter three cables away
        // by unicast costs a peer-table slot per device in the chain and the
        // table holds 20. Supporters keep only the events whose challengerMac
        // matches the challenger they follow.
        wirelessManager->sendEspNowData(
            wirelessManager->getBroadcastAddress(),
            PktType::kChainGameEvent,
            reinterpret_cast<const uint8_t*>(&payload),
            sizeof(payload));
    }
}

void PosseManager::sendGameEventAck(const uint8_t* toMac, uint8_t seqId) {
    if (toMac == nullptr || seqId == 0) return;
    ChainGameEventAckPayload ack{};
    ack.seqId = seqId;
    wirelessManager->sendEspNowData(
        toMac, PktType::kChainGameEventAck,
        reinterpret_cast<const uint8_t*>(&ack), sizeof(ack));
}

void PosseManager::onChainGameEventAckReceived(const uint8_t* fromMac, uint8_t seqId) {
    if (fromMac == nullptr || seqId == 0) return;
    // A broadcast carries no per-member delivery evidence from the radio, so
    // this reply is the only thing that clears a supporter's slot.
    if (resender.onAck(PktType::kChainGameEvent, seqId, fromMac)) {
        ackLatencyMsSum += gameEventSentTimer.getElapsedTime();
        ackCount++;
    }
}

bool PosseManager::sendConfirm() {
    const uint8_t* challenger = getChallengerMac();
    if (learnedRoundId == 0 || challenger == nullptr || !isSupporter()) return false;

    const uint8_t* selfMac = wirelessManager->getMacAddress();
    if (selfMac == nullptr) return false;

    ChainConfirmPayload payload{};
    memcpy(payload.originatorMac, selfMac, 6);
    payload.roundId = learnedRoundId;
    confirmSent = true;
    chainConfirmChannel.sendReliable(challenger, payload);
    return true;
}

void PosseManager::resendConfirm() {
    if (!confirmSent) return;
    sendConfirm();
}

void PosseManager::forgetSupporterRound() {
    learnedRoundId = 0;
    retiredRoundSession.reset();
    confirmSent = false;
    resender.cancelAll(PktType::kChainConfirm);
}

bool PosseManager::onChainGameEventReceived(uint8_t eventType, uint64_t roundId) {
    if (static_cast<ChainGameEventType>(eventType) != ChainGameEventType::COUNTDOWN) return true;
    if (roundId == 0 || !isSupporter()) return false;
    const uint32_t session = roundId >> 32;
    if (learnedRoundId != 0) {
        const uint32_t currentSession = learnedRoundId >> 32;
        if (currentSession == session) {
            if (roundId <= learnedRoundId) return false;
        } else {
            // A reboot need not break the cable or change the MAC. Accept its
            // new session, but don't let a frame in flight undo that handover.
            if (retiredRoundSession == session) return false;
            retiredRoundSession = currentSession;
        }
    }
    confirmSent = false;
    resender.cancelAll(PktType::kChainConfirm);
    learnedRoundId = roundId;
    return true;
}

void PosseManager::onConfirmReceived(const uint8_t* originatorMac, uint64_t roundId) {
    if (roundId == 0 || roundId != issuedRoundId || !isChallenger() || supporterRosterCount == 0)
        return;
    size_t count = receivedConfirmCount.load();
    if (containsMac(receivedConfirms, count, originatorMac)) return;
    if (count < MAX_CHAIN_SUPPORTERS) {
        memcpy(receivedConfirms[count].data(), originatorMac, 6);
        receivedConfirmCount.store(count + 1);
        return;
    }
    for (size_t i = 0; i < count; ++i) {
        size_t slot = nextPendingConfirm;
        nextPendingConfirm = (slot + 1) % count;
        if (!containsMac(supporterRoster, supporterRosterCount, receivedConfirms[slot].data())) {
            memcpy(receivedConfirms[slot].data(), originatorMac, 6);
            return;
        }
    }
}

void PosseManager::removeConfirm(const uint8_t* mac) {
    size_t count = receivedConfirmCount.load();
    for (size_t i = 0; i < count; ++i) {
        if (memcmp(receivedConfirms[i].data(), mac, 6) != 0) continue;
        receivedConfirms[i] = receivedConfirms[count - 1];
        receivedConfirmCount.store(count - 1);
        return;
    }
}

void PosseManager::refreshDirectSupporter() {
    const uint8_t* peer = rdc->getPeerMac(supporterJack());
    if (rdc->isInRing() || rdc->getJackStatus(supporterJack()) != JackStatus::CONNECTED ||
        peerIsHunter(supporterJack()) != player->isHunter()) {
        peer = nullptr;
    }
    if (peer == nullptr && supporterRosterCount == 0) return;
    if (peer != nullptr && supporterRosterCount != 0 &&
        memcmp(supporterRoster[0].data(), peer, 6) == 0)
        return;

    supporterRosterCount = 0;
    clearSupporterConfirms();
    lastReportSeqId = 0;
    branchReportTimer.invalidate();
    if (peer != nullptr) {
        memcpy(supporterRoster[0].data(), peer, 6);
        supporterRosterCount = 1;
    }
}

void PosseManager::onChainJoinReceived(const uint8_t* fromMac, const ChainJoinPayload& report) {
    const uint8_t* self = wirelessManager->getMacAddress();
    const uint8_t* root = isChallenger() ? self : getChallengerMac();
    if (self == nullptr || root == nullptr || supporterRosterCount == 0 ||
        memcmp(fromMac, supporterRoster[0].data(), 6) != 0 ||
        memcmp(report.challengerMac, root, 6) != 0 || report.seqId == 0 ||
        report.count >= MAX_CHAIN_SUPPORTERS)
        return;
    // An older in-flight snapshot must not put a departed branch back. Expiry
    // also resets this cursor so a rebooted peer with a fresh sequence can recover.
    uint8_t distance = static_cast<uint8_t>(report.seqId - lastReportSeqId);
    if (lastReportSeqId != 0 && (distance == 0 || distance >= 128)) return;

    MacSlots branch;
    branch[0] = supporterRoster[0];
    size_t count = 1;
    for (size_t i = 0; i < report.count; ++i) {
        const uint8_t* member = report.descendants[i];
        if (MacToUInt64(member) == 0 || memcmp(self, member, 6) == 0 ||
            memcmp(root, member, 6) == 0 || containsMac(branch, count, member))
            return;
        memcpy(branch[count++].data(), member, 6);
    }
    lastReportSeqId = report.seqId;
    branchReportTimer.setTimer(3 * ROLE_ANNOUNCE_BACKSTOP_MS);
    if (count == supporterRosterCount &&
        memcmp(branch.data(), supporterRoster.data(), count * sizeof(branch[0])) == 0)
        return;
    for (size_t i = 1; i < supporterRosterCount; ++i) {
        if (!containsMac(branch, count, supporterRoster[i].data())) {
            removeConfirm(supporterRoster[i].data());
        }
    }
    memcpy(supporterRoster.data(), branch.data(), count * sizeof(branch[0]));
    supporterRosterCount = count;
    reportSupporterBranch();
}

void PosseManager::reportSupporterBranch() {
    const uint8_t* challenger = getChallengerMac();
    if (!isSupporter() || challenger == nullptr) return;
    const uint8_t* self = wirelessManager->getMacAddress();
    if (self == nullptr || memcmp(challenger, self, 6) == 0) return;
    const uint8_t* parent = rdc->getPeerMac(opponentJack());
    if (parent == nullptr || rdc->getJackStatus(opponentJack()) != JackStatus::CONNECTED) return;

    ChainJoinPayload payload{};
    memcpy(payload.challengerMac, challenger, 6);
    // This hop occupies the first slot at its parent; a full branch drops
    // only its farthest descendant, never a nearer enrolled supporter.
    payload.count = static_cast<uint8_t>(
    supporterRosterCount < MAX_CHAIN_SUPPORTERS ? supporterRosterCount : MAX_CHAIN_SUPPORTERS - 1);
    memcpy(payload.descendants, supporterRoster.data(), payload.count * sizeof(supporterRoster[0]));
    chainJoinChannel.sendReliable(parent, payload);
}

void PosseManager::onChainStateChanged() {
    wasInRing = rdc->isInRing();
    refreshDirectSupporter();

    const bool challenger = isChallenger();
    if (challenger) {
        const uint8_t* selfMac = wirelessManager->getMacAddress();
        if (selfMac != nullptr) {
            std::array<uint8_t, 6> selfArr;
            memcpy(selfArr.data(), selfMac, 6);
            challengerMac = selfArr;
        }
    } else if (isSupporter()) {
        const uint8_t* selfMac = wirelessManager->getMacAddress();
        if (challengerMac.has_value() && selfMac != nullptr &&
            memcmp(challengerMac->data(), selfMac, 6) == 0) {
            challengerMac.reset();
            forgetSupporterRound();
        }
    } else {
        challengerMac.reset();
    }

    broadcastRoleAndChallenger();

    if (!challenger) issuedRoundId = 0;
    if (isSupporter()) {
        clearSupporterConfirms();
        reportSupporterBranch();
    } else {
        forgetSupporterRound();
        resender.cancelAll(PktType::kChainJoin);
    }
}

unsigned long PosseManager::getBoostMs() const {
    return std::min(getConfirmedSupporterCount() * BOOST_PER_SUPPORTER_MS, getMaxBoostMs());
}

size_t PosseManager::getConfirmedSupporterCount() const {
    if (!isChallenger()) return 0;
    size_t confirmed = 0;
    size_t count = receivedConfirmCount.load();
    for (size_t i = 0; i < count; ++i) {
        if (containsMac(supporterRoster, supporterRosterCount, receivedConfirms[i].data())) {
            ++confirmed;
        }
    }
    return confirmed;
}

const uint8_t* PosseManager::getChallengerMac() const {
    if (rdc->isInRing()) return nullptr;
    return challengerMac.has_value() ? challengerMac->data() : nullptr;
}

void PosseManager::clearSupporterConfirms() {
    receivedConfirmCount.store(0);
    nextPendingConfirm = 0;
}

void PosseManager::onRoleAnnounceReceived(
    const uint8_t* fromMac,
    const uint8_t* announcedChallengerMac) {
    const uint8_t* opponentPeer = rdc->getPeerMac(opponentJack());
    if (opponentPeer == nullptr || memcmp(opponentPeer, fromMac, 6) != 0 || !isSupporter()) return;

    // Wire input: the field is always present, so a sender with no challenger sends
    // it zeroed, and a two-bounty ring does exactly that: both clear their challenger,
    // then each announces to the other's opponent jack with a matching role. Caching
    // the zero would cascade it onward as this device's challenger.
    if (MacToUInt64(announcedChallengerMac) == 0) {
        challengerMac.reset();
        forgetSupporterRound();
        resender.cancelAll(PktType::kChainJoin);
        broadcastRoleAndChallenger();
        return;
    }

    std::array<uint8_t, 6> newMac;
    memcpy(newMac.data(), announcedChallengerMac, 6);
    bool changed = !challengerMac.has_value() || *challengerMac != newMac;
    challengerMac = newMac;
    if (changed) {
        forgetSupporterRound();
        resender.cancelAll(PktType::kChainJoin);
    }
    const bool cascadeInFlight = supporterAnnounce.has_value() &&
                                 !supporterAnnounce->delivered &&
                                 roleAnnounceChannel.isPending(supporterAnnounce->peer.data());
    if (changed || !cascadeInFlight) {
        supporterAnnounce.reset();
        broadcastRoleAndChallenger();
    }
    // Re-enrollment can restore a standing press only for the same challenger and round.
    reportSupporterBranch();
    resendConfirm();
}

void PosseManager::recordAnnounceDelivered(uint8_t seqId, const uint8_t* mac) {
    if (mac == nullptr || !supporterAnnounce.has_value()) return;
    if (supporterAnnounce->seqId != seqId ||
        memcmp(supporterAnnounce->peer.data(), mac, 6) != 0) {
        return;
    }
    supporterAnnounce->delivered = true;
}

void PosseManager::broadcastRoleAndChallenger() {
    const uint8_t* supporterPeer = rdc->getPeerMac(supporterJack());
    const uint8_t* challenger = getChallengerMac();
    if (supporterAnnounce.has_value() &&
        (supporterPeer == nullptr || challenger == nullptr ||
         memcmp(supporterAnnounce->peer.data(), supporterPeer, 6) != 0)) {
        roleAnnounceChannel.cancel(supporterAnnounce->peer.data());
        supporterAnnounce.reset();
    }
    if (supporterPeer == nullptr || challenger == nullptr) return;

    RoleAnnounceState content;
    memcpy(content.peer.data(), supporterPeer, 6);
    memcpy(content.challenger.data(), challenger, 6);
    if (supporterAnnounce.has_value() && supporterAnnounce->told(content)) return;

    // Half-open gate, same reasoning as canInitiateMatch. A jack at Connecting has
    // a peer MAC off one inbound serial frame; the supporter has not necessarily
    // parsed ours yet, and it drops announces from a MAC it does not yet hold as a
    // direct peer. The radio would still report the frame delivered, so the retry
    // clears and the announce is simply lost. Connected means its context came back
    // over the radio, which it could only send having already recorded us.
    if (rdc->getJackStatus(supporterJack()) != JackStatus::CONNECTED ||
        peerIsHunter(supporterJack()) != player->isHunter())
        return;

    RoleAnnouncePayload payload{};
    memcpy(payload.challengerMac, content.challenger.data(), 6);

    roleAnnounceSentTimer.setTimer(0);
    content.seqId = roleAnnounceChannel.sendReliable(supporterPeer, payload);
    supporterAnnounce = content;
}

void PosseManager::sync() {
    // Non-latching members learn of a ring from HELLO with both jacks already
    // connected, so neither the jack nor the role callback fires.
    if (rdc->isInRing() != wasInRing) {
        onChainStateChanged();
    }

    // The role announce clears on SEND_SUCCESS; the WIN/LOSS fan-out clears one
    // supporter at a time, since a broadcast carries no per-member evidence.
    resender.sync();

    if (branchReportTimer.expired()) {
        branchReportTimer.invalidate();
        lastReportSeqId = 0;
        if (supporterRosterCount > 1) {
            for (size_t i = 1; i < supporterRosterCount; ++i) {
                removeConfirm(supporterRoster[i].data());
            }
            supporterRosterCount = 1;
            reportSupporterBranch();
        }
    }
    if (roleAnnounceBackstopTimer.expired()) {
        roleAnnounceBackstopTimer.setTimer(ROLE_ANNOUNCE_BACKSTOP_MS);
        // MAC success ends transport retries; it is not an application receipt.
        if (supporterAnnounce.has_value() &&
            roleAnnounceChannel.isPending(supporterAnnounce->peer.data()))
            return;
        supporterAnnounce.reset();
        broadcastRoleAndChallenger();
    }
}
