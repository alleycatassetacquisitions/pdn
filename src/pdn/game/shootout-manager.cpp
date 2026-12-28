#include "game/shootout-manager.hpp"
#include "game/match-manager.hpp"
#include "game/posse-manager.hpp"
#include "device/drivers/logger.hpp"
#include "utils/simple-timer.hpp"
#include "wireless/mac-functions.hpp"
#include "wireless/reliable-channel.hpp"
#include "id-generator.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>
#ifndef NATIVE_BUILD
#include <esp_random.h>
#endif

#define TAG "SHT"

namespace {
constexpr size_t RESULT_BYTES = 3 + 2 * sizeof(int32_t);

uint64_t newProposalRequestToken() {
    uint64_t token;
    do {
#ifdef NATIVE_BUILD
        std::random_device random;
        token = static_cast<uint64_t>(random()) << 32;
        token |= random();
#else
        esp_fill_random(&token, sizeof(token));
#endif
    } while (!token);
    return token;
}

void writeRequestToken(uint8_t* bytes, uint64_t token) {
    for (size_t i = 0; i < sizeof(token); ++i) {
        bytes[i] = static_cast<uint8_t>(token);
        token >>= 8;
    }
}

void deriveShootoutMatchId(int matchIndex, char* out, size_t outSize) {
    // Deterministic ID so both players prime MatchManager with the same
    // value without a SEND_MATCH_ID handshake.
    snprintf(out, outSize, "%s%032d", kShootoutMatchIdPrefix, matchIndex);
}
}

ShootoutManager::ShootoutManager(Player* player, WirelessManager* wirelessManager,
                                 RemoteDeviceCoordinator* rdc, uint8_t initialSeqId)
    : player(player)
    , wirelessManager(wirelessManager)
    , rdc(rdc)
    , nextShootoutSeqId(initialSeqId ? initialSeqId : seedInitialSeqId())
    , resender(wirelessManager) {
    resender.setAbandonCallback(
        [this](PktType, uint8_t seqId, const uint8_t* targetMac,
               const uint8_t* packet, size_t len) {
            onCommandAbandoned(seqId, targetMac, packet, len);
        });
    if (rdc == nullptr) return;
    // Subscribed here rather than by whoever builds this manager: see
    // PosseManager's constructor for the reasoning.
    rdc->setOnRingClosed([this]() { onRingClosed(); });
    rdc->setOnMembershipChange([this]() {
        if (headsRing()) onRingClosed();
    });
}

ShootoutManager::~ShootoutManager() {
    if (rdc == nullptr) return;
    rdc->setOnRingClosed(nullptr);
    rdc->setOnMembershipChange(nullptr);
}

bool ShootoutManager::active() const {
    return phase != Phase::IDLE;
}

ShootoutManager::Phase ShootoutManager::getPhase() const {
    return phase;
}

size_t ShootoutManager::getConfirmedCount() const {
    return confirmedSet.size();
}

std::vector<std::array<uint8_t, 6>> ShootoutManager::getBracket() const {
    return bracket;
}

bool ShootoutManager::hasBye() const {
    return bracket.size() % 2 == 1;
}

size_t ShootoutManager::getPendingAckCount(uint8_t seqId) const {
    return resender.pendingCount(PktType::kShootoutCommand, seqId);
}

uint8_t ShootoutManager::getLastBracketSeqId() const {
    return lastBracketSeqId;
}

int ShootoutManager::getCurrentMatchIndex() const {
    return currentMatchIndex;
}

bool ShootoutManager::isInCurrentMatch() const {
    const uint8_t* selfMac = wirelessManager->getMacAddress();
    if (selfMac == nullptr) return false;
    return memcmp(selfMac, currentPlayerA.data(), 6) == 0 ||
           memcmp(selfMac, currentPlayerB.data(), 6) == 0;
}

// The single seqId allocator for every reliably-sent command this manager
// sends, and for proposals echoed by unacknowledged confirmations. That
// is load-bearing, not incidental: because one counter serves all of them, a
// seqId in flight names exactly one of this device's frames, which is what lets
// an ack be answered on its seqId alone.
uint8_t ShootoutManager::nextSeqId() {
    uint8_t id = nextShootoutSeqId++;
    if (nextShootoutSeqId == 0) nextShootoutSeqId = 1;
    return id;
}

bool ShootoutManager::containsMac(const std::vector<std::array<uint8_t, 6>>& set,
                                  const uint8_t* mac) {
    if (mac == nullptr) return false;
    for (const std::array<uint8_t, 6>& entry : set) {
        if (memcmp(entry.data(), mac, 6) == 0) return true;
    }
    return false;
}

bool ShootoutManager::isFromCoordinator(const uint8_t* mac) const {
    // An all-zero anchor (no ring closed yet) matches no real sender.
    return mac != nullptr && memcmp(mac, coordinatorMac.data(), 6) == 0;
}

bool ShootoutManager::isRingMember(const uint8_t* mac) const {
    if (containsMac(bracket, mac)) return true;
    if (containsMac(confirmedSet, mac)) return true;
    return containsMac(getRingMembers(), mac);
}

void ShootoutManager::broadcastCommand(const uint8_t* packet, size_t len) {
    wirelessManager->sendEspNowData(wirelessManager->getBroadcastAddress(),
                                    PktType::kShootoutCommand, packet, len);
}

void ShootoutManager::broadcastToRing(const std::vector<std::array<uint8_t, 6>>& peers,
                                      const uint8_t* packet, size_t len) {
    // A ring fan-out is one broadcast frame, not one unicast per member: the
    // ESP-NOW peer table holds 20 entries, so unicast addressing cannot reach a
    // ring larger than that at all, whereas the broadcast slot is registered once
    // at radio init. Receivers must drop commands naming MACs outside their own ring.
    if (peersExcludingSelf(peers).empty()) return;
    broadcastCommand(packet, len);
}

// Who a ring fan-out is addressed to. One spelling, asked by both send paths, so
// a device can never end up owing an ack to itself.
std::vector<std::array<uint8_t, 6>> ShootoutManager::peersExcludingSelf(
    const std::vector<std::array<uint8_t, 6>>& peers) const {
    const uint8_t* selfMac = wirelessManager->getMacAddress();
    std::vector<std::array<uint8_t, 6>> others;
    for (const std::array<uint8_t, 6>& m : peers) {
        if (selfMac != nullptr && memcmp(m.data(), selfMac, 6) == 0) continue;
        others.push_back(m);
    }
    return others;
}

void ShootoutManager::sendReliablyToPeers(const std::vector<std::array<uint8_t, 6>>& peers,
                                          uint8_t seqId, const uint8_t* packet, size_t len) {
    resender.sendBroadcast(peersExcludingSelf(peers), PktType::kShootoutCommand,
                           seqId, packet, len);
}

void ShootoutManager::onCommandAckReceived(const uint8_t* fromMac, uint8_t seqId) {
    // seqId alone names the fan-out: nextSeqId() is the single allocator for all
    // five command families, so no two frames in flight from this device share
    // one. Cross-checking the ack's command against a per-family cursor would
    // catch nothing — an ack echoes both fields out of the frame it answers —
    // and would refuse a valid ack for a still-armed frame that is no longer its
    // family's latest.
    resender.onAck(PktType::kShootoutCommand, seqId, fromMac);
}

void ShootoutManager::onCommandAbandoned(uint8_t seqId, const uint8_t* targetMac,
                                         const uint8_t* packet, size_t len) {
    if (len == 0) return;
    const ShootoutCmd cmd = static_cast<ShootoutCmd>(packet[0]);

    // A delayed MATCH_START abandonment belongs to the pair named in that frame.
    bool blocksTournament = false;
    if (cmd == ShootoutCmd::BRACKET) {
        blocksTournament = containsMac(bracket, targetMac) && !isEliminated(targetMac);
    } else if (cmd == ShootoutCmd::MATCH_START && len >= 14) {
        blocksTournament = memcmp(&packet[2], targetMac, 6) == 0 ||
                           memcmp(&packet[8], targetMac, 6) == 0;
    }

    // A short blackout can outlast all three retransmits. Allow one more window.
    if (cmd == ShootoutCmd::MATCH_RESULT && len == RESULT_BYTES && packet[2] == currentMatchIndex &&
        phase == Phase::MATCH_IN_PROGRESS && !retriedTime) {
        retriedTime = true;
        resender.send(targetMac, PktType::kShootoutCommand, seqId, packet, len,
                      Resender::SendMode::KEEP_DISTINCT);
        return;
    }
    if (blocksTournament) {
        LOG_E(TAG, "shootout cmd=%u seq=%u unacked by %s; ending tournament",
              (unsigned)packet[0], (unsigned)seqId, MacToString(targetMac));
        abortTournament();
        return;
    }
    LOG_W(TAG, "shootout cmd=%u seq=%u unacked by %s",
          (unsigned)packet[0], (unsigned)seqId, MacToString(targetMac));
}

std::array<uint8_t, 6> ShootoutManager::getOpponentMac() const {
    return opponentMac;
}

uint8_t ShootoutManager::getLastMatchStartSeqId() const {
    return lastMatchStartSeqId;
}

std::array<uint8_t, 6> ShootoutManager::getTournamentWinner() const {
    return tournamentWinner;
}

void ShootoutManager::setRingMembersForTest(const std::vector<std::array<uint8_t, 6>>& members) {
    testRingMembers = members;
    testRingMembersOverride = !members.empty();
}

std::vector<std::array<uint8_t, 6>> ShootoutManager::getRingMembers() const {
    if (testRingMembersOverride) return testRingMembers;
    return buildRingMemberSet();
}

void ShootoutManager::resetToIdle() {
    LOG_W(TAG, "resetToIdle from phase=%d", static_cast<int>(phase));
    resetTournamentState();
    ringMembers.clear();
    ringClosedRebroadcastTimer.invalidate();
}

void ShootoutManager::resetTournamentState() {
    phase = Phase::IDLE;
    proposalRequestToken = 0;
    // Retire a match this tournament primed: the match app's dismount is the only
    // other path and cannot run for a match abandoned before that app mounts,
    // and Idle mounts a match from whatever match is ready.
    if (matchManager) matchManager->clearShootoutMatch();
    confirmedSet.clear();
    bracket.clear();
    currentRound.clear();
    memset(coordinatorMac.data(), 0, 6);
    // A retransmit landing after the reset would speak for a tournament that no
    // longer exists — except the frame reporting the ending, whose recipients are
    // exactly the members yet to hear it. Both the screen showing the ending and
    // the proposal after it reset, so it has to survive more than one.
    resender.cancelAllExcept(PktType::kShootoutCommand, terminalFanOutSeqId);
    if (getPendingAckCount(terminalFanOutSeqId) == 0) terminalFanOutSeqId = 0;
    eliminated = 0;
    finishedLocalIndex = -1;
    replaying = false;
    names.clear();
    currentMatchIndex = -1;
    roundPairIndex = -1;
    memset(tournamentWinner.data(), 0, 6);
    memset(opponentMac.data(), 0, 6);
    memset(currentPlayerA.data(), 0, 6);
    memset(currentPlayerB.data(), 0, 6);
}

void ShootoutManager::startProposal() {
    LOG_W(TAG, "startProposal");
    resetTournamentState();
    phase = Phase::PROPOSAL;
    if (ringMembers.empty() && headsRing()) onRingClosed();
}

void ShootoutManager::onRingClosed() {
    if (phase != Phase::IDLE && phase != Phase::PROPOSAL) {
        LOG_W(TAG, "onRingClosed ignored; phase=%d", static_cast<int>(phase));
        return;
    }
    if (!rdc || !rdc->ringRosterReady()) {
        ringMembers.clear();
        confirmedSet.clear();
        return;
    }
    std::vector<std::array<uint8_t, 6>> members = getRingMembers();
    if (members.size() > MAX_BRACKET_SIZE) {
        if (phase == Phase::PROPOSAL) abortTo(ringMembers.empty() ? members : ringMembers);
        else
            ringMembers.clear();
        return;
    }
    if (members.size() < MIN_PARTICIPANTS) {
        ringMembers.clear();
        confirmedSet.clear();
        return;
    }
    if (ringMembers == members) return;
    ringMembers.swap(members);
    proposalId = nextSeqId();
    proposalRequestToken = 0;
    confirmedSet.clear();
    sendRingClosed();
}

const uint8_t* ShootoutManager::observeProposalHead() {
    const uint8_t* head = ringHead();
    if (proposalRequestToken && (!head || memcmp(head, proposalRequestHead.data(), 6)))
        proposalRequestToken = 0;
    if (!ringMembers.empty() &&
        (!head || (!headsRing() && memcmp(head, ringMembers.back().data(), 6)))) {
        ringMembers.clear();
        // The break debounce still owes these peers an ABORT. No vote can
        // count without a roster, and installing its replacement clears them.
    }
    return head;
}

void ShootoutManager::onRingClosedReceived(const uint8_t* fromMac, uint8_t id,
                                           const std::vector<std::array<uint8_t, 6>>& members) {
    if (phase != Phase::IDLE && phase != Phase::PROPOSAL) return;
    const uint8_t* head = observeProposalHead();
    if (headsRing() || !head || !fromMac || memcmp(fromMac, head, 6) || !id ||
        members.size() < MIN_PARTICIPANTS || members.size() > MAX_BRACKET_SIZE ||
        memcmp(members.back().data(), head, 6) ||
        !containsMac(members, wirelessManager->getMacAddress()))
        return;
    if (!proposalRequestToken) {
        if (id == proposalId && members == ringMembers) return;
        proposalRequestToken = newProposalRequestToken();
        memcpy(proposalRequestHead.data(), head, 6);
    }
    // Reuse the challenge until answered: a response delayed past another
    // announcement is still useful, even if dozens of members are asking.
    uint8_t packet[2 + sizeof(proposalRequestToken)] = {
    static_cast<uint8_t>(ShootoutCmd::PROPOSAL_REQUEST), 0};
    writeRequestToken(packet + 2, proposalRequestToken);
    wirelessManager->sendEspNowData(head, PktType::kShootoutCommand, packet, sizeof(packet));
}

void ShootoutManager::onProposalFrame(ShootoutCmd cmd, const uint8_t* fromMac, uint8_t seqId,
                                      const uint8_t* payload, size_t len) {
    if (phase != Phase::IDLE && phase != Phase::PROPOSAL) return;
    const uint8_t* head = observeProposalHead();
    if (!head || !fromMac || !payload || len < sizeof(uint64_t)) return;
    uint64_t token = 0;
    for (size_t i = 0; i < sizeof(token); ++i)
        token |= static_cast<uint64_t>(payload[i]) << (8 * i);
    if (!token) return;
    if (cmd == ShootoutCmd::PROPOSAL_REQUEST) {
        if (seqId || len != sizeof(token) || !headsRing() || !rdc->ringRosterReady() ||
            !proposalId || ringMembers.empty() || memcmp(ringMembers.back().data(), head, 6) ||
            !memcmp(head, fromMac, 6) || !containsMac(ringMembers, fromMac))
            return;
        std::vector<uint8_t> packet =
        buildMacListPacket(ShootoutCmd::PROPOSAL_SNAPSHOT, proposalId, ringMembers, token);
        wirelessManager->sendEspNowData(fromMac, PktType::kShootoutCommand, packet.data(),
                                        packet.size());
        return;
    }
    if (cmd != ShootoutCmd::PROPOSAL_SNAPSHOT || !seqId || headsRing() ||
        token != proposalRequestToken || memcmp(fromMac, head, 6) || len <= sizeof(token))
        return;
    const size_t count = payload[sizeof(token)];
    if (count < MIN_PARTICIPANTS || count > MAX_BRACKET_SIZE ||
        len != sizeof(token) + 1 + 6 * count)
        return;
    const uint8_t* macs = payload + sizeof(token) + 1;
    if (memcmp(macs + 6 * (count - 1), head, 6)) return;
    const uint8_t* selfMac = wirelessManager->getMacAddress();
    if (!selfMac) return;
    size_t i = 0;
    while (i < count && memcmp(macs + 6 * i, selfMac, 6))
        ++i;
    if (i == count) return;

    proposalRequestToken = 0;
    static_assert(sizeof(ringMembers.front()) == 6, "roster entries must be contiguous MAC bytes");
    if (seqId == proposalId && count == ringMembers.size() &&
        !memcmp(macs, ringMembers.data(), 6 * count))
        return;
    ringMembers.resize(count);
    memcpy(ringMembers.data(), macs, 6 * count);
    proposalId = seqId;
    confirmedSet.clear();
}

bool ShootoutManager::shouldEnterProposal() const {
    // A member may enter only under the head that sent its active roster.
    if (phase != Phase::IDLE) return false;
    if (headsRing()) return rdc->ringRosterReady();
    const uint8_t* head = ringHead();
    return head && !ringMembers.empty() && !memcmp(ringMembers.back().data(), head, 6);
}

void ShootoutManager::sendRingClosed() {
    LOG_W(TAG, "ring closed; announcing members=%zu", ringMembers.size());
    std::vector<uint8_t> packet =
    buildMacListPacket(ShootoutCmd::RING_CLOSED, proposalId, ringMembers);
    broadcastToRing(ringMembers, packet.data(), packet.size());
    ringClosedRebroadcastTimer.setTimer(kConfirmRebroadcastMs);
}

void ShootoutManager::confirmLocal() {
    // Gate on PROPOSAL: stale ShootoutProposal button callbacks can fire in
    // later phases and re-advance the bracket if not guarded.
    if (phase != Phase::PROPOSAL || !observeProposalHead() || ringMembers.empty() ||
        (headsRing() && !rdc->ringRosterReady())) {
        LOG_W(TAG, "confirmLocal ignored; phase=%d", static_cast<int>(phase));
        return;
    }
    LOG_W(TAG, "confirmLocal; confirmedCount before=%zu", confirmedSet.size());
    const uint8_t* selfMac = wirelessManager->getMacAddress();
    if (selfMac == nullptr) return;
    std::array<uint8_t, 6> mac;
    memcpy(mac.data(), selfMac, 6);
    if (!hasConfirmed(mac.data())) {
        confirmedSet.push_back(mac);
    }
    if (player != nullptr) {
        recordName(selfMac, player->getName().c_str());
    }
    sendLocalConfirm();
    if (headsRing()) tryDrawBracket(ringMembers);
}

void ShootoutManager::onConfirmReceived(const uint8_t* fromMac, uint8_t id, const char* name) {
    if (!id || id != proposalId || ringMembers.empty()) return;
    if (phase != Phase::PROPOSAL || (headsRing() && !rdc->ringRosterReady())) return;
    // Fast path: already-confirmed peers bypass the ring-membership scan (this
    // is the common case during 1Hz rebroadcasts — the gate only needs to
    // block first-time stray CONFIRMs from outside the ring).
    if (!hasConfirmed(fromMac) && !containsMac(ringMembers, fromMac)) return;
    recordName(fromMac, name);
    bool added = !hasConfirmed(fromMac);
    if (added) {
        std::array<uint8_t, 6> mac;
        memcpy(mac.data(), fromMac, 6);
        confirmedSet.push_back(mac);
        LOG_W(TAG, "onConfirmReceived from=%s count=%zu",
              MacToString(fromMac), confirmedSet.size());
    }
    if (headsRing()) tryDrawBracket(ringMembers);
}

void ShootoutManager::recordName(const uint8_t* mac, const char* name) {
    if (name == nullptr) return;
    char buf[kNameLength + 1];
    strncpy(buf, name, kNameLength);
    buf[kNameLength] = '\0';
    if (buf[0] == '\0') return;
    for (auto& entry : names) {
        if (memcmp(entry.mac.data(), mac, 6) == 0) {
            entry.name = buf;
            return;
        }
    }
    NameEntry e;
    memcpy(e.mac.data(), mac, 6);
    e.name = buf;
    names.push_back(std::move(e));
}

std::string ShootoutManager::getNameForMac(const uint8_t* mac) const {
    for (const auto& entry : names) {
        if (memcmp(entry.mac.data(), mac, 6) == 0) return entry.name;
    }
    char fallback[4];
    snprintf(fallback, sizeof(fallback), "%02X", mac[5]);
    return fallback;
}

bool ShootoutManager::hasConfirmed(const uint8_t* mac) const {
    return containsMac(confirmedSet, mac);
}

std::array<uint8_t, 6> ShootoutManager::getCoordinatorMac() const {
    return coordinatorMac;
}

bool ShootoutManager::headsRing() const {
    return rdc != nullptr && rdc->getChainRole() == ChainRole::RING;
}

const uint8_t* ShootoutManager::ringHead() const {
    if (headsRing()) return wirelessManager->getMacAddress();
    if (rdc == nullptr || !rdc->isInRing()) return nullptr;
    return rdc->getHeadMac();
}

bool ShootoutManager::isCoordinator() const {
    const uint8_t* selfMac = wirelessManager->getMacAddress();
    if (selfMac == nullptr) return false;
    auto coord = getCoordinatorMac();
    return memcmp(coord.data(), selfMac, 6) == 0;
}

void ShootoutManager::generateBracket() {
    // std::random_device is deterministic under newlib on ESP32, so seed
    // from platform clock XOR self-MAC to get real variation.
    unsigned long seed = 0;
    auto* clk = SimpleTimer::getPlatformClock();
    if (clk != nullptr) seed = clk->milliseconds();
    const uint8_t* selfMac = wirelessManager->getMacAddress();
    if (selfMac != nullptr) {
        for (int i = 0; i < 6; i++) {
            seed ^= static_cast<unsigned long>(selfMac[i]) << ((i % 4) * 8);
        }
    }
    std::mt19937 rng(seed);
    std::shuffle(bracket.begin(), bracket.end(), rng);
    currentRound = bracket;
}

void ShootoutManager::primeMatchManagerForMatch() {
    if (!shouldPlay()) return;
    const uint8_t* selfMac = wirelessManager->getMacAddress();
    opponentMac = memcmp(selfMac, currentPlayerA.data(), 6) == 0 ? currentPlayerB : currentPlayerA;
    if (!matchManager || matchManager->getCurrentMatch()) return;

    // Role-for-this-match from MAC ordering: both sides compute the same
    // ordering so the hunter_draw_time and bounty_time slots in MatchManager
    // are written by exactly one player each. It goes to the match, never to the
    // Player: the standing role outlives the match and answers other questions.
    const bool localIsHunterForMatch = memcmp(selfMac, opponentMac.data(), 6) < 0;
    char matchId[IdGenerator::UUID_BUFFER_SIZE];
    deriveShootoutMatchId(currentMatchIndex, matchId, sizeof(matchId));
    LOG_W(TAG, "primeMatchManagerForMatch matchIndex=%d localHunter=%d",
          currentMatchIndex, localIsHunterForMatch);
    matchManager->initializeShootoutMatch(matchId, opponentMac.data(),
                                          localIsHunterForMatch);
}

void ShootoutManager::tryDrawBracket(const std::vector<std::array<uint8_t, 6>>& members) {
    if (!rdc || !rdc->ringRosterReady()) return;
    const uint8_t* selfMac = wirelessManager->getMacAddress();
    if (!selfMac || members.size() < MIN_PARTICIPANTS) return;
    for (const auto& member : members)
        if (!hasConfirmed(member.data())) return;
    bracket = members;
    phase = Phase::BRACKET_REVEAL;
    phaseTimer.setTimer(kBracketRevealMs);
    memcpy(coordinatorMac.data(), selfMac, 6);
    generateBracket();
    sendBracketToPeers();
}

std::vector<uint8_t>
ShootoutManager::buildMacListPacket(ShootoutCmd cmd, uint8_t seqId,
                                    const std::vector<std::array<uint8_t, 6>>& macs,
                                    uint64_t requestToken) const {
    const size_t rosterOffset = 2 + (requestToken ? sizeof(requestToken) : 0);
    std::vector<uint8_t> packet(rosterOffset + 1 + 6 * macs.size());
    packet[0] = static_cast<uint8_t>(cmd);
    packet[1] = seqId;
    if (requestToken) writeRequestToken(packet.data() + 2, requestToken);
    packet[rosterOffset] = static_cast<uint8_t>(macs.size());
    if (!macs.empty()) memcpy(packet.data() + rosterOffset + 1, macs.data(), 6 * macs.size());
    return packet;
}

void ShootoutManager::sendBracketToPeers() {
    if (bracket.empty()) return;
    lastBracketSeqId = nextSeqId();
    std::vector<uint8_t> packet =
        buildMacListPacket(ShootoutCmd::BRACKET, lastBracketSeqId, bracket);
    sendReliablyToPeers(bracket, lastBracketSeqId, packet.data(), packet.size());
}

void ShootoutManager::abortTournament() {
    if (isTerminalPhase()) return;
    abortTo(bracket.empty() ? confirmedSet : bracket);
}

void ShootoutManager::abortTo(const std::vector<std::array<uint8_t, 6>>& roster) {
    const std::vector<std::array<uint8_t, 6>> targets = roster;
    resetToIdle();
    phase = Phase::ABORTED;

    // Reliable rather than rebroadcast on a timer like RING_CLOSED and CONFIRM:
    // this device has already left the tournament and has nothing to rebroadcast
    // from. Load-bearing on the abandonment path, where the ring is still closed
    // and no member's own ring-break guard will ever fire.
    uint8_t packet[2];
    packet[0] = static_cast<uint8_t>(ShootoutCmd::ABORT);
    packet[1] = nextSeqId();
    sendReliablyToPeers(targets, packet[1], packet, sizeof(packet));
    // Only if one actually went out. A ring of one names no recipients, so there
    // is no group to spare and a seqId recorded here would spare a later frame
    // that happens to reuse it.
    terminalFanOutSeqId = getPendingAckCount(packet[1]) > 0 ? packet[1] : 0;
}

void ShootoutManager::sendLocalConfirm() {
    // [cmd, seq, 6-byte MAC, kNameLength-byte null-padded name]
    uint8_t payload[2 + 6 + kNameLength];
    payload[0] = static_cast<uint8_t>(ShootoutCmd::CONFIRM);
    payload[1] = proposalId;
    const uint8_t* selfMac = wirelessManager->getMacAddress();
    memcpy(&payload[2], selfMac, 6);
    memset(&payload[8], 0, kNameLength);
    if (player != nullptr) {
        const std::string& n = player->getName();
        size_t copyLen = n.size() < kNameLength ? n.size() : kNameLength;
        memcpy(&payload[8], n.data(), copyLen);
    }

    broadcastToRing(ringMembers, payload, sizeof(payload));
    confirmRebroadcastTimer.setTimer(kConfirmRebroadcastMs);
}

void ShootoutManager::sync() {
    // No event means "the ring opened": a device still holding the peer on its
    // other jack cannot tell a ring-open from a chain getting shorter, so only
    // polling the ring flag sees it. The phase test sits inside the condition
    // because heldFor has to be sampled every tick or its window ages unwatched.
    const bool ringBrokeDuringTournament = active() && !isTerminalPhase() &&
                                           rdc != nullptr && !rdc->isInRing();
    if (ringBreakDebounce.heldFor(ringBrokeDuringTournament, RING_BREAK_DEBOUNCE_MS)) {
        abortTournament();
    }

    const bool offering = phase == Phase::IDLE || phase == Phase::PROPOSAL;
    if (offering && observeProposalHead() && !ringMembers.empty()) {
        if (headsRing() && rdc->ringRosterReady() && ringClosedRebroadcastTimer.expired()) {
            sendRingClosed();
        }
        const uint8_t* selfMac = wirelessManager->getMacAddress();
        if (phase == Phase::PROPOSAL && confirmRebroadcastTimer.expired() && selfMac &&
            hasConfirmed(selfMac)) {
            sendLocalConfirm();
        }
    }

    // Every command family retransmits and abandons here; which one gave up is
    // read off the frame in onCommandAbandoned.
    resender.sync();

    maybeStartNextMatch();
    // A newer pairing can arrive before MatchApp tears down the previous draw.
    if (matchManager && !matchManager->getCurrentMatch()) primeMatchManagerForMatch();
}

std::pair<std::array<uint8_t,6>, std::array<uint8_t,6>>
ShootoutManager::getCurrentMatchPair() const {
    if (currentMatchIndex < 0) return {};
    return {currentPlayerA, currentPlayerB};
}

std::vector<uint8_t> ShootoutManager::buildMatchStartPacket() const {
    std::vector<uint8_t> packet;
    packet.push_back(static_cast<uint8_t>(ShootoutCmd::MATCH_START));
    packet.push_back(lastMatchStartSeqId);
    packet.insert(packet.end(), currentPlayerA.begin(), currentPlayerA.end());
    packet.insert(packet.end(), currentPlayerB.begin(), currentPlayerB.end());
    packet.push_back(static_cast<uint8_t>(currentMatchIndex));
    // Bit i names the ith entry of the immutable bracket, low byte first.
    for (unsigned shift = 0; shift < 64; shift += 8)
        packet.push_back(static_cast<uint8_t>(eliminated >> shift));
    return packet;
}

void ShootoutManager::sendMatchStartToPeers() {
    lastMatchStartSeqId = nextSeqId();

    currentPlayerA = currentRound[roundPairIndex * 2];
    currentPlayerB = currentRound[roundPairIndex * 2 + 1];
    currentMatchIndex++;
    timeA = timeB = MISSING_TIME;
    phaseTimer.setTimer(MATCH_DEADLINE_MS);
    phase = Phase::MATCH_IN_PROGRESS;
    primeMatchManagerForMatch();
    std::vector<uint8_t> packet = buildMatchStartPacket();
    sendReliablyToPeers(bracket, lastMatchStartSeqId, packet.data(), packet.size());
}

void ShootoutManager::maybeStartNextMatch() {
    if (!isCoordinator()) return;
    if (phase == Phase::MATCH_IN_PROGRESS) {
        const bool missing = timeA == MISSING_TIME || timeB == MISSING_TIME;
        if (missing && !phaseTimer.expired()) return;
        if (missing || (timeA == timeB && timeA != INT32_MAX)) {
            if (replaying) return abortTournament();
            replaying = true;
            return sendMatchStartToPeers();
        }
        // If neither pressed, retain the existing lower-MAC forfeit.
        bool aLost = timeA == timeB ? currentPlayerA < currentPlayerB : timeA > timeB;
        eliminated |= memberBit((aLost ? currentPlayerA : currentPlayerB).data());
        recordLocalOutcome();
        replaying = false;
    } else if (phase == Phase::BRACKET_REVEAL) {
        if (!phaseTimer.expired() || getPendingAckCount(lastBracketSeqId) > 0) return;
    } else {
        return;
    }
    if (++roundPairIndex * 2 + 1 < static_cast<int>(currentRound.size()))
        return sendMatchStartToPeers();
    currentRound.erase(std::remove_if(currentRound.begin(), currentRound.end(),
                                      [this](const std::array<uint8_t, 6>& player) {
                                          return isEliminated(player.data());
                                      }),
                       currentRound.end());
    if (currentRound.size() == 1) {
        sendTournamentEndToPeers(currentRound[0].data());
        return;
    }
    roundPairIndex = 0;
    sendMatchStartToPeers();
}

void ShootoutManager::onBracketReceived(
    const uint8_t* fromMac, const std::vector<std::array<uint8_t, 6>>& offeredBracket,
    uint8_t seqId) {
    const uint8_t* selfMac = wirelessManager->getMacAddress();
    // BRACKET is broadcast, so the roster is what says whether this frame is ours.
    if (offeredBracket.size() > MAX_BRACKET_SIZE || !containsMac(offeredBracket, selfMac)) return;
    if (isTerminalPhase()) return;
    const uint8_t* author = bracket.empty() ? ringHead() : coordinatorMac.data();
    if (author == nullptr || memcmp(fromMac, author, 6) != 0) return;
    if (!bracket.empty()) {
        sendShootoutAck(ShootoutCmd::BRACKET, seqId, coordinatorMac.data());
        return;
    }
    // Adopting a bracket is the one way into a tournament that runs no reset, so
    // an exemption left by the last one is retired here instead.
    terminalFanOutSeqId = 0;
    bracket = offeredBracket;
    memcpy(coordinatorMac.data(), fromMac, 6);
    phase = Phase::BRACKET_REVEAL;
    sendShootoutAck(ShootoutCmd::BRACKET, seqId, coordinatorMac.data());
}

void ShootoutManager::onMatchStartFrame(const uint8_t* fromMac, const uint8_t* payload, size_t len,
                                        uint8_t seqId) {
    if (len != 21) return;
    uint64_t snapshot = 0;
    for (unsigned i = 0; i < 8; ++i)
        snapshot |= static_cast<uint64_t>(payload[13 + i]) << (8 * i);
    onMatchStartReceived(fromMac, payload, payload + 6, payload[12], seqId, snapshot);
}

void ShootoutManager::onMatchStartReceived(const uint8_t* fromMac, const uint8_t* playerA,
                                           const uint8_t* playerB, uint8_t matchIndex,
                                           uint8_t seqId, uint64_t snapshot) {
    if (isCoordinator()) return;
    if (!isFromCoordinator(fromMac)) return;
    // The coordinator and bracket outlive the final match.
    if (isTerminalPhase()) return;
    // Admitted on the sender, so the ack is owed however the payload reads.
    sendShootoutAck(ShootoutCmd::MATCH_START, seqId, coordinatorMac.data());
    if (static_cast<int>(matchIndex) <= currentMatchIndex) return;
    const uint64_t a = memberBit(playerA);
    const uint64_t b = memberBit(playerB);
    if (!a || !b || a == b || (snapshot & (a | b))) return;
    if (bracket.size() < 64 && (snapshot >> bracket.size())) return;
    eliminated = snapshot;
    // A replay eliminates neither participant.
    if (isEliminated(currentPlayerA.data()) || isEliminated(currentPlayerB.data()))
        recordLocalOutcome();
    currentMatchIndex = matchIndex;
    memcpy(currentPlayerA.data(), playerA, 6);
    memcpy(currentPlayerB.data(), playerB, 6);
    phase = Phase::MATCH_IN_PROGRESS;
    primeMatchManagerForMatch();
}

void ShootoutManager::sendShootoutAck(ShootoutCmd cmd, uint8_t seqId, const uint8_t* toMac) {
    ShootoutAckPayload ack{cmd, seqId};
    wirelessManager->sendEspNowData(toMac, PktType::kShootoutCommandAck,
                                    reinterpret_cast<uint8_t*>(&ack), sizeof(ack));
}

uint64_t ShootoutManager::memberBit(const uint8_t* mac) const {
    for (size_t i = 0; i < bracket.size() && i < 64; ++i)
        if (memcmp(bracket[i].data(), mac, 6) == 0) return uint64_t{1} << i;
    return 0;
}

bool ShootoutManager::isEliminated(const uint8_t* mac) const {
    // A spectator may have missed the final. The announced winner is the sole survivor.
    if (phase == Phase::ENDED) {
        return memberBit(mac) != 0 && memcmp(mac, tournamentWinner.data(), 6) != 0;
    }
    return (eliminated & memberBit(mac)) != 0;
}

bool ShootoutManager::shouldPlay() const {
    return phase == Phase::MATCH_IN_PROGRESS && currentMatchIndex != finishedLocalIndex &&
           isInCurrentMatch();
}

bool ShootoutManager::shouldWatch() const {
    const uint8_t* self = wirelessManager->getMacAddress();
    return phase == Phase::MATCH_IN_PROGRESS && self && !isInCurrentMatch() && !isEliminated(self);
}

bool ShootoutManager::currentDrawMounted() const {
    if (!matchManager || !shouldPlay()) return false;
    const std::optional<Match>& match = matchManager->getCurrentMatch();
    char expected[IdGenerator::UUID_BUFFER_SIZE];
    deriveShootoutMatchId(currentMatchIndex, expected, sizeof(expected));
    return match && strcmp(match->getMatchId(), expected) == 0;
}

void ShootoutManager::finishLocalMatch() {
    if (!currentDrawMounted()) return;
    finishedLocalIndex = currentMatchIndex;
    retriedTime = false;
    const std::array<int32_t, 2> times = matchManager->shootoutTimes();
    matchManager->clearShootoutMatch();
    if (isCoordinator())
        return onMatchResultReceived(wirelessManager->getMacAddress(), currentMatchIndex, times[0],
                                     0, times[1]);
    uint8_t packet[RESULT_BYTES] = {static_cast<uint8_t>(ShootoutCmd::MATCH_RESULT), nextSeqId(),
                                    static_cast<uint8_t>(currentMatchIndex)};
    memcpy(packet + 3, times.data(), RESULT_BYTES - 3);
    resender.send(coordinatorMac.data(), PktType::kShootoutCommand, packet[1], packet,
                  sizeof(packet), Resender::SendMode::KEEP_DISTINCT);
}

void ShootoutManager::onMatchResultFrame(const uint8_t* fromMac, const uint8_t* payload, size_t len,
                                         uint8_t seqId) {
    if (len != RESULT_BYTES - 2) return;
    std::array<int32_t, 2> times;
    memcpy(times.data(), payload + 1, RESULT_BYTES - 3);
    onMatchResultReceived(fromMac, payload[0], times[0], seqId, times[1]);
}

void ShootoutManager::onMatchResultReceived(const uint8_t* fromMac, uint8_t index, int32_t time,
                                            uint8_t seqId, int32_t opponent) {
    if (!isCoordinator() || !memberBit(fromMac)) return;
    if (seqId) sendShootoutAck(ShootoutCmd::MATCH_RESULT, seqId, fromMac);
    if (phase != Phase::MATCH_IN_PROGRESS || index != currentMatchIndex) return;
    const int32_t minimum = -static_cast<int32_t>(PosseManager::getMaxBoostMs());
    if (time < minimum || (opponent != MISSING_TIME && opponent < minimum)) return;
    if (!memcmp(fromMac, currentPlayerB.data(), 6))
        std::swap(time, opponent);
    else if (memcmp(fromMac, currentPlayerA.data(), 6))
        return;
    // Each slot keeps its first observation, including across reordered retries.
    if (timeA == MISSING_TIME) timeA = time;
    if (timeB == MISSING_TIME) timeB = opponent;
}

void ShootoutManager::recordLocalOutcome() {
    // The other player can supply both times before this device leaves the draw.
    if (currentMatchIndex < 0 || !isInCurrentMatch()) return;
    player->incrementMatchesPlayed();
    if (localEliminated()) {
        player->resetStreak();
        player->incrementLosses();
    } else {
        player->incrementWins();
        player->incrementStreak();
    }
}

void ShootoutManager::sendTournamentEndToPeers(const uint8_t* winner) {
    LOG_W(TAG, "tournamentEnd winner=%s", MacToString(winner));
    lastTournamentEndSeqId = nextSeqId();
    uint8_t packet[8];
    packet[0] = static_cast<uint8_t>(ShootoutCmd::TOURNAMENT_END);
    packet[1] = lastTournamentEndSeqId;
    memcpy(&packet[2], winner, 6);
    // Eliminated players also need the final standings.
    sendReliablyToPeers(confirmedSet, lastTournamentEndSeqId, packet, sizeof(packet));
    terminalFanOutSeqId = lastTournamentEndSeqId;
    memcpy(tournamentWinner.data(), winner, 6);
    phase = Phase::ENDED;
}

void ShootoutManager::onTournamentEndReceived(const uint8_t* fromMac,
                                              const uint8_t* winner, uint8_t seqId) {
    if (!isFromCoordinator(fromMac)) return;
    // Admitted on the sender, so the ack is owed however the payload reads.
    sendShootoutAck(ShootoutCmd::TOURNAMENT_END, seqId, coordinatorMac.data());
    if (isTerminalPhase()) return;
    if (!containsMac(bracket, winner)) {
        LOG_E(TAG, "TOURNAMENT_END from coordinator names a winner outside our bracket");
        return;
    }
    memcpy(tournamentWinner.data(), winner, 6);
    phase = Phase::ENDED;
    recordLocalOutcome();
}

void ShootoutManager::onAbortReceived(const uint8_t* fromMac, uint8_t seqId) {
    // One broadcast reaches every device in radio range, other rings included.
    // The ack stays behind this filter because a unicast takes one of the radio's
    // 20 peer slots, evicting whatever sat there longest. A follower that already
    // aborted fails it too, its rosters cleared, so the sender spends retries on a
    // device that has stopped; a still-cabled head keeps answering, its roster
    // coming live from the RDC.
    if (!isRingMember(fromMac)) return;
    // Addressed to fromMac because any ring member may abort, not just the
    // coordinator.
    if (seqId != 0) sendShootoutAck(ShootoutCmd::ABORT, seqId, fromMac);
    // A member that missed the ending may still send ABORT after the winner appears.
    if (isTerminalPhase() || phase == Phase::IDLE) return;
    resetToIdle();
    phase = Phase::ABORTED;
}

std::vector<std::array<uint8_t, 6>> ShootoutManager::buildRingMemberSet() const {
    // The RDC serves a roster only where it is the authority, which inside a ring
    // is the head that latched it. Every other member holds the copy that head
    // sent in response to its proposal request.
    if (rdc == nullptr || rdc->getChainRole() != ChainRole::RING) return ringMembers;

    std::vector<std::array<uint8_t, 6>> members = rdc->getChainMembers();
    // The ordered path ends with the head after its downstream peers.
    const uint8_t* selfMac = wirelessManager->getMacAddress();
    if (selfMac != nullptr && !containsMac(members, selfMac)) {
        std::array<uint8_t, 6> self;
        memcpy(self.data(), selfMac, 6);
        members.push_back(self);
    }
    return members;
}
