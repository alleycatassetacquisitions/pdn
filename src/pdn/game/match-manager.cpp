#include "game/match-manager.hpp"
#include "game/ndn-match-store.hpp"
#include "utils/http-date.hpp"
#include <ArduinoJson.h>
#include "device/drivers/logger.hpp"
#include "wireless/match-packet.hpp"
#include "game/posse-manager.hpp"
#include "game/shootout-manager.hpp"
#include "id-generator.hpp"
#include <optional>
#include <algorithm>
#include <cstring>

static constexpr const char* PREF_COUNT_KEY = "count";
static constexpr const char* PREF_MATCH_KEY  = "match_";
static constexpr uint8_t     MAX_MATCHES      = 255;
static constexpr unsigned long HANDSHAKE_MARGIN_MS = 250;
static constexpr unsigned long LEGACY_HANDSHAKE_TIMEOUT_MS =
2 * Resender::RETRANSMIT_SPAN_MS + HANDSHAKE_MARGIN_MS;
static constexpr unsigned long REGISTERED_ROUND_TRIP_TIMEOUT_MS =
2 * Resender::STALE_AFTER_MS + HANDSHAKE_MARGIN_MS;
static constexpr unsigned long MATCH_RETRY_DELAY_MS =
2 * Resender::RETRANSMIT_SPAN_MS + HANDSHAKE_MARGIN_MS;

static const char* const MATCH_MANAGER_TAG = "MATCH_MANAGER";

uint8_t MatchFrameChannel::sendReliable(const uint8_t* mac, RegisteredMatchPacket& packet,
                                        Resender::SendMode mode) {
    packet.gameplay.seqId = nextSeqId();
    const size_t length =
    MatchCmd::isRegistered(packet.gameplay.command) ? sizeof(packet) : sizeof(MatchPacket);
    resender->send(mac, packetType, packet.gameplay.seqId,
                   reinterpret_cast<const uint8_t*>(&packet), length, mode);
    return packet.gameplay.seqId;
}

bool MatchFrameChannel::deliverBytes(const uint8_t* from, const uint8_t* data, size_t length) {
    const bool registered = length == sizeof(RegisteredMatchPacket);
    if (length != sizeof(MatchPacket) && !registered) {
        logLengthMismatch(packetType, length, sizeof(MatchPacket));
        return false;
    }
    RegisteredMatchPacket packet;
    std::memcpy(&packet, data, length);
    const MatchPacket& gameplay = packet.gameplay;
    if (MatchCmd::isRegistered(gameplay.command) != registered) {
        // An extended frame from the unnegotiated protocol draft must never ready a match.
        return false;
    }
    if (!isDuplicateReliableRx(from, gameplay.seqId) && receive) {
        receive(from, gameplay, registered ? &packet : nullptr);
    }
    return true;
}

void MatchFrameChannel::onSendResult(const uint8_t* to, const uint8_t* data, size_t length,
                                     bool success) {
    if (!success || (length != sizeof(MatchPacket) && length != sizeof(RegisteredMatchPacket))) {
        return;
    }
    const uint8_t sequence = data[offsetof(MatchPacket, seqId)];
    if (sequence != 0 && resender->onAck(packetType, sequence, to) && delivered) {
        delivered(sequence, to);
    }
}

MatchManager::MatchManager(WirelessManager* wirelessManager)
    : player(nullptr)
    , storage(nullptr)
    , resender(wirelessManager)
    , matchChannel(wirelessManager, &resender, PktType::kMatchCommand, nullptr) {
    matchChannel.onReceive([this](const uint8_t* from, const MatchPacket& packet,
                                  const RegisteredMatchPacket* registration) {
        MatchCommand command(from, packet.command, packet.matchId, packet.playerId,
                             packet.playerDrawTime, packet.isHunter);
        command.boostMs = packet.boostMs;
        listenForMatchEvents(command, registration);
    });
    // The responder starts only after its actual ACK is reported delivered.
    matchChannel.setOnDelivered([this](uint8_t sequence, const uint8_t* mac) {
        if (activeMatchState.handshake != MatchHandshake::AWAITING_ACK_DELIVERY ||
            sequence != activeMatchState.handshakeSeqId ||
            std::memcmp(mac, activeMatchState.opponentMac.data(), 6) != 0) {
            return;
        }
        activeMatchState.handshakeSeqId = 0;
        activeMatchState.handshake = MatchHandshake::NONE;
        activeMatchState.matchIsReady = true;
    });
    resender.setAbandonCallback(
    [this](PktType, uint8_t sequence, const uint8_t* mac, const uint8_t*, size_t) {
        if (activeMatchState.handshake == MatchHandshake::AWAITING_ACK_DELIVERY &&
            sequence == activeMatchState.handshakeSeqId &&
            std::memcmp(mac, activeMatchState.opponentMac.data(), 6) == 0) {
            clearCurrentMatch();
        }
    });
}

void MatchManager::sync() {
    if (activeMatchState.handshakeTimer.expired()) {
        abandonHandshake();
    }
    resender.sync();
}

uint8_t MatchManager::sendCommand(const uint8_t* mac, int command, const char* matchId,
                                  long drawTime, unsigned long boostMs, bool isHunter,
                                  Resender::SendMode mode) {
    RegisteredMatchPacket frame{};
    MatchPacket& packet = frame.gameplay;
    packet.command = command;
    packet.playerDrawTime = drawTime;
    packet.boostMs = static_cast<uint32_t>(boostMs);
    packet.isHunter = isHunter;
    IdGenerator::copyId(packet.matchId, matchId);
    IdGenerator::copyId(packet.playerId, player->getUserID().c_str());
    LOG_I(MATCH_MANAGER_TAG, "Sending command %i to %s", command, MacToString(mac));
    if (MatchCmd::isRegistered(command)) {
        std::memcpy(frame.registeredPlayer, player->getServerPlayerId().bytes, UUIDBytes::SIZE);
        std::memcpy(frame.registeredTeam, player->getRegistrationTeam().id.bytes, UUIDBytes::SIZE);
    }
    return matchChannel.sendReliable(mac, frame, mode);
}

void MatchManager::sendHandshakeCommand(int command, unsigned long boostMs) {
    cancelHandshake();
    activeMatchState.handshakeSeqId =
    sendCommand(activeMatchState.opponentMac.data(), command, activeMatchState.match->getMatchId(),
                0, boostMs, activeMatchState.localIsHunter, Resender::SendMode::EXPIRE_IN_RADIO);
}

void MatchManager::cancelHandshake() {
    if (activeMatchState.handshakeSeqId == 0) return;
    resender.cancelExpiringUnicast(PktType::kMatchCommand, activeMatchState.handshakeSeqId,
                                   activeMatchState.opponentMac.data());
    activeMatchState.handshakeSeqId = 0;
}

MatchManager::~MatchManager() {
    cancelHandshake();
    if (storage) {
        storage->end();
    }
}

void MatchManager::setBoostProvider(std::function<unsigned long()> provider) {
    boostProvider = std::move(provider);
}

void MatchManager::setRemoteDeviceCoordinator(RemoteDeviceCoordinator* rdc) {
    rdc_ = rdc;
}

void MatchManager::setShootoutManager(ShootoutManager* shootoutManager) {
    shootoutManager_ = shootoutManager;
}

ShootoutManager* MatchManager::getShootoutManager() const {
    return shootoutManager_;
}

bool MatchManager::currentMatchIsShootout() const {
    return activeMatchState.match.has_value() &&
           strncmp(activeMatchState.match->getMatchId(), kShootoutMatchIdPrefix,
                   sizeof(kShootoutMatchIdPrefix) - 1) == 0;
}

void MatchManager::clearShootoutMatch() {
    if (!currentMatchIsShootout()) return;
    clearCurrentMatch();
}

void MatchManager::clearCurrentMatch() {
    if (!activeMatchState.match) return;
    LOG_I(MATCH_MANAGER_TAG, "Clearing current match");
    cancelHandshake();
    activeMatchState = ActiveMatchState{};
}

void MatchManager::abandonHandshake() {
    const bool locallyInitiated =
    isAwaitingInitialMatchReply() ||
    activeMatchState.handshake == MatchHandshake::SENT_REGISTERED_MATCH_ID;
    clearCurrentMatch();
    if (locallyInitiated) {
        // A failed offer must leave an idle window for the record relay.
        matchRetryTimer.setTimer(MATCH_RETRY_DELAY_MS);
    }
}

void MatchManager::primeMatch(const char* matchId, const uint8_t* opponentMac,
                              bool localIsHunter) {
    activeMatchState.localIsHunter = localIsHunter;
    activeMatchState.match.emplace(matchId, player->getUserID().c_str(), localIsHunter);
    memcpy(activeMatchState.opponentMac.data(), opponentMac, 6);
}

void MatchManager::initializeMatch(uint8_t* opponentMac) {
    if (activeMatchState.match || (matchRetryTimer.isRunning() && !matchRetryTimer.expired())) {
        return;
    }
    matchRetryTimer.invalidate();

    auto* clock = SimpleTimer::getPlatformClock();
    LOG_D(MATCH_MANAGER_TAG, "TIMING initializeMatch T=%lu", clock ? clock->milliseconds() : 0UL);

    primeMatch(IdGenerator::getInstance().generateId(), opponentMac, player->isHunter());
    const bool offersRegistration = !player->getServerPlayerId().isZero();
    activeMatchState.handshake = offersRegistration ? MatchHandshake::SENT_REGISTRATION_OFFER
                                                    : MatchHandshake::SENT_LEGACY_OFFER;
    // The registered offer gets a second retry window only once a peer accepts.
    activeMatchState.handshakeTimer.setTimer(offersRegistration ? REGISTERED_ROUND_TRIP_TIMEOUT_MS
                                                                : LEGACY_HANDSHAKE_TIMEOUT_MS);
    sendHandshakeCommand(MatchCmd::SEND_MATCH_ID,
                         offersRegistration ? MatchCmd::REGISTRATION_OFFER : 0);
}

void MatchManager::initializeShootoutMatch(const char* matchId, uint8_t* opponentMac,
                                           bool localIsHunter) {
    // A repeat MATCH_START names a match that may already be mounted; the live one
    // wins, since re-priming would reset a draw already in progress.
    if (activeMatchState.match.has_value()) return;

    auto* clock = SimpleTimer::getPlatformClock();
    LOG_D(MATCH_MANAGER_TAG, "TIMING initializeShootoutMatch T=%lu",
          clock ? clock->milliseconds() : 0UL);

    primeMatch(matchId, opponentMac, localIsHunter);
    activeMatchState.matchIsReady = true;
}

void MatchManager::receiveMatch(const char* matchId, const char* opponentId, bool opponentIsHunter,
                                uint8_t* opponentMac) {
    receiveMatchOffer(
    MatchCommand(opponentMac, MatchCmd::SEND_MATCH_ID, matchId, opponentId, 0, opponentIsHunter));
}

void MatchManager::receiveMatchOffer(const MatchCommand& command) {
    if (activeMatchState.match) {
        return;
    }

    primeMatch(command.matchId, command.wifiMacAddr, player->isHunter());
    if (command.isHunter) {
        activeMatchState.match->setHunterId(command.playerId);
    } else {
        activeMatchState.match->setBountyId(command.playerId);
    }

    if (command.boostMs == MatchCmd::REGISTRATION_OFFER && player->isHunter() != command.isHunter &&
        !player->getServerPlayerId().isZero()) {
        activeMatchState.handshake = MatchHandshake::AWAITING_REGISTERED_MATCH_ID;
        // Let acceptance and the registered offer each spend a retry window, even when a
        // link-level success on acceptance leaves no pending frame to abandon.
        activeMatchState.handshakeTimer.setTimer(REGISTERED_ROUND_TRIP_TIMEOUT_MS);
        sendHandshakeCommand(MatchCmd::ACCEPT_REGISTRATION);
    } else {
        acknowledgeMatch(MatchCmd::MATCH_ID_ACK);
    }
}

void MatchManager::acknowledgeMatch(int command) {
    activeMatchState.handshake = MatchHandshake::AWAITING_ACK_DELIVERY;
    activeMatchState.handshakeTimer.invalidate();
    sendHandshakeCommand(command);
}

void MatchManager::setOpponentRegistration(const RegisteredMatchPacket& registration) {
    std::memcpy(activeMatchState.opponentPlayerId.bytes, registration.registeredPlayer,
                UUIDBytes::SIZE);
    std::memcpy(activeMatchState.opponentTeamId.bytes, registration.registeredTeam,
                UUIDBytes::SIZE);
}

bool MatchManager::isAwaitingInitialMatchReply() const {
    return activeMatchState.handshake == MatchHandshake::SENT_LEGACY_OFFER ||
           activeMatchState.handshake == MatchHandshake::SENT_REGISTRATION_OFFER;
}

void MatchManager::setMatchLocalStartTime(unsigned long localStartTimeMs) {
    activeMatchState.matchLocalStartTime = localStartTimeMs;
}

unsigned long MatchManager::getMatchLocalStartTime() const {
    return activeMatchState.matchLocalStartTime;
}

bool MatchManager::matchResultsAreIn() {
    if (!activeMatchState.match) {
        return false;
    }

    // Final clause is the deadlock escape for both-timed-out matches where the
    // opponent's NEVER_PRESSED packet drops. Gated on !hasPressedButton so a
    // button-press in the same tick as grace expiry still takes the press
    // path (clauses 1/2) — otherwise didWin() would spuriously return false.
    return (activeMatchState.hasReceivedDrawResult && activeMatchState.hasPressedButton) ||
           (activeMatchState.opponentNeverPressed && activeMatchState.hasPressedButton) ||
           (activeMatchState.gracePeriodExpiredNoResult && !activeMatchState.hasPressedButton);
}

void MatchManager::setNeverPressed() { activeMatchState.gracePeriodExpiredNoResult = true; }

bool MatchManager::didWin() {
    if (!activeMatchState.match) {
        return false;
    }
    // An exact tie is a loss on both screens; the record still needs one winner.
    if (activeMatchState.hasReceivedDrawResult && !activeMatchState.opponentNeverPressed &&
        getEffectiveDrawTime(true) == getEffectiveDrawTime(false)) {
        return false;
    }
    return isHunterWinner() == activeMatchState.localIsHunter;
}

bool MatchManager::isHunterWinner() const {
    const bool localIsHunter = activeMatchState.localIsHunter;
    if (activeMatchState.opponentNeverPressed) {
        return localIsHunter;
    }
    // A boosted time below zero must not beat a result that never arrived.
    if (activeMatchState.gracePeriodExpiredNoResult || !activeMatchState.hasReceivedDrawResult) {
        return !localIsHunter;
    }
    // The record gives an exact tie to the Bounty.
    return getEffectiveDrawTime(true) < getEffectiveDrawTime(false);
}

bool MatchManager::finalizeMatch() {
    if (!activeMatchState.match) {
        LOG_E(MATCH_MANAGER_TAG, "Cannot finalize match - no active match or ID mismatch\n");
        return false;
    }

    const long hunterTime = getEffectiveDrawTime(true);
    const long bountyTime = getEffectiveDrawTime(false);
    // The record keeps raw times, so it is told the winner.
    activeMatchState.match->setWinnerIsHunter(isHunterWinner());

    // The whole result-screen snapshot is taken here, before clearCurrentMatch wipes the match.
    lastMatchDisplay.myTimeMs = activeMatchState.localIsHunter ? hunterTime : bountyTime;
    lastMatchDisplay.opponentTimeMs = activeMatchState.localIsHunter ? bountyTime : hunterTime;
    lastMatchDisplay.boostMs = activeMatchState.boostMs;
    lastMatchDisplay.penaltyMs = activeMatchState.penaltyMs;
    lastMatchDisplay.hasData = true;

    std::string matchId = activeMatchState.match->getMatchId();

    // Shootout matches are local-ephemeral: no save, no upload.
    if (currentMatchIsShootout()) {
        clearCurrentMatch();
        return true;
    }

    const Match& match = *activeMatchState.match;
    const UUIDBytes& ownId = player->getServerPlayerId();
    const UUIDBytes& peerId = activeMatchState.opponentPlayerId;
    NdnMatchRecord record{};
    const bool usesNdnQueue =
    ndnMatchStore && !ownId.isZero() && !peerId.isZero() && ownId != peerId &&
    UUIDBytes::parse(match.getMatchId(), record.matchId) && !record.matchId.isZero() &&
    match.getHunterDrawTime() <= UINT32_MAX && match.getBountyDrawTime() <= UINT32_MAX &&
    canAdmitNdnMatch && canAdmitNdnMatch();
    if (usesNdnQueue) {
        const bool hunter = activeMatchState.localIsHunter;
        const UUIDBytes& ownTeam = player->getRegistrationTeam().id;
        record.hunterId = hunter ? ownId : peerId;
        record.bountyId = hunter ? peerId : ownId;
        record.hunterTeamId = hunter ? ownTeam : activeMatchState.opponentTeamId;
        record.bountyTeamId = hunter ? activeMatchState.opponentTeamId : ownTeam;
        record.hunterDrawTimeMs = static_cast<uint32_t>(match.getHunterDrawTime());
        record.bountyDrawTimeMs = static_cast<uint32_t>(match.getBountyDrawTime());
        record.winnerId = isHunterWinner() ? record.hunterId : record.bountyId;
        // Zero means unavailable; a desk is not a time source and uptime is not UTC.
        if (PlatformClock* clock = SimpleTimer::getPlatformClock()) {
            const int64_t now = clock->unixMilliseconds();
            if (isValidUtcUnixMs(now)) record.occurredAtUnixMs = now;
        }
    }
    const bool admitted = usesNdnQueue && ndnMatchStore->append(record);
    if (usesNdnQueue && !admitted)
        LOG_W(MATCH_MANAGER_TAG, "Signed admission not confirmed; saving local result");
    if (admitted || appendMatchToStorage(&match)) {
        clearCurrentMatch();
        LOG_I(MATCH_MANAGER_TAG, "Successfully finalized match %s\n", matchId.c_str());
        return true;
    }

    LOG_E("PDN", "Failed to finalize match %s\n", matchId.c_str());
    return false;
}

bool MatchManager::getHasReceivedDrawResult() const {
    return activeMatchState.hasReceivedDrawResult;
}

bool MatchManager::getHasPressedButton() const { return activeMatchState.hasPressedButton; }

void MatchManager::setReceivedDrawResult() { activeMatchState.hasReceivedDrawResult = true; }

parameterizedCallbackFunction MatchManager::getMatchButtonPush() { return matchButtonPush; }

void MatchManager::setReceivedButtonPush() { activeMatchState.hasPressedButton = true; }

bool MatchManager::setHunterDrawTime(unsigned long hunter_time_ms) {
    if (!activeMatchState.match) {
        return false;
    }
    activeMatchState.match->setHunterDrawTime(hunter_time_ms);
    return true;
}

bool MatchManager::setBountyDrawTime(unsigned long bounty_time_ms) {
    if (!activeMatchState.match) {
        return false;
    }
    activeMatchState.match->setBountyDrawTime(bounty_time_ms);
    return true;
}

long MatchManager::getEffectiveDrawTime(bool hunterSlot) const {
    const Match& match = *activeMatchState.match;
    const unsigned long rawTimeMs =
    hunterSlot ? match.getHunterDrawTime() : match.getBountyDrawTime();
    const unsigned long boostMs = hunterSlot == activeMatchState.localIsHunter
                                  ? activeMatchState.boostMs
                                  : activeMatchState.opponentBoostMs;
    return static_cast<long>(rawTimeMs) - static_cast<long>(boostMs);
}

std::string MatchManager::toJson() {
    // Create JSON document with an object at the root
    JsonDocument doc;  // Adjust size based on max matches
    
    // Create a "matches" array within the root object
    JsonArray matchArray = doc["matches"].to<JsonArray>();

    // Read all matches from storage
    uint8_t count = getStoredMatchCount();
    for (uint8_t i = 0; i < count; i++) {
        Match* match = readMatchFromStorage(i);
        if (match) {
            // Add match to array
            std::string matchJson = match->toJson();
            JsonDocument matchDoc;
            deserializeJson(matchDoc, matchJson);
            matchArray.add(matchDoc.as<JsonObject>());
            delete match;
        }
    }

    // Serialize to string
    std::string output;
    serializeJson(doc, output);
    return output;
}

size_t MatchManager::getStoredMatchCount() {
    size_t count = storage->readUChar(MATCHES_PREFS_NAMESPACE, PREF_COUNT_KEY, 0);
    // A reboot between the payload and count writes must not overwrite that payload.
    while (count < MAX_MATCHES && !readStoredMatchJson(static_cast<uint8_t>(count)).empty()) {
        ++count;
    }
    return count;
}

bool MatchManager::appendMatchToStorage(const Match* match) {
    if (!match) return false;

    uint8_t count = getStoredMatchCount();
    if (count >= MAX_MATCHES) {
        LOG_E("PDN", "Cannot save match - storage full\n");
        return false;
    }

    const std::string matchJson = match->toJson();
    char key[16];
    snprintf(key, sizeof(key), "%s%d", PREF_MATCH_KEY, count);
    if (storage->write(MATCHES_PREFS_NAMESPACE, key, matchJson) != matchJson.length()) {
        LOG_E(MATCH_MANAGER_TAG, "Failed to store match in slot %u", static_cast<unsigned>(count));
        return false;
    }
    if (storage->writeUChar(MATCHES_PREFS_NAMESPACE, PREF_COUNT_KEY, count + 1) != 1) {
        LOG_E(MATCH_MANAGER_TAG, "Match stored, but count update failed");
    }
    return true;
}

std::string MatchManager::readStoredMatchJson(uint8_t index) {
    char key[16];
    snprintf(key, sizeof(key), "%s%d", PREF_MATCH_KEY, index);
    return storage->read(MATCHES_PREFS_NAMESPACE, key, "");
}

Match* MatchManager::readMatchFromStorage(uint8_t index) {
    std::string matchJson = readStoredMatchJson(index);
    if (matchJson.empty()) {
        return nullptr;
    }

    // Create and deserialize match
    Match* match = new Match();
    match->fromJson(matchJson);
    return match;
}

parameterizedCallbackFunction MatchManager::getButtonMasher() {
    return buttonMasher;
}

void MatchManager::clearButtonMasherCount() { activeMatchState.buttonMasherCount = 0; }

void MatchManager::initialize(Player* player, StorageInterface* storage) {
    this->player = player;
    this->storage = storage;

    matchButtonPush = [](void* ctx) {
        if (!ctx) {
            LOG_E(MATCH_MANAGER_TAG, "Button press handler received null context");
            return;
        }

        auto* clock = SimpleTimer::getPlatformClock();
        if (!clock) {
            LOG_E(MATCH_MANAGER_TAG, "Button press handler called with no platform clock");
            return;
        }
        unsigned long now = clock->milliseconds();

        MatchManager* matchManager = static_cast<MatchManager*>(ctx);
        ActiveMatchState* activeMatchState = &matchManager->activeMatchState;
        Player* player = matchManager->player;

        if(matchManager->getHasPressedButton()) {
            LOG_I(MATCH_MANAGER_TAG, "Button already pressed - skipping");
            return;
        }

        if(!matchManager->getCurrentMatch().has_value()) {
            LOG_E(MATCH_MANAGER_TAG, "No current match - skipping");
            return;
        }

        unsigned long reactionTimeMs = now - matchManager->getMatchLocalStartTime();

        const unsigned long penaltyMs = activeMatchState->calculateButtonMasherPenalty();
        reactionTimeMs += penaltyMs;

        // Same bound the opponent applies to the frame's boost.
        const unsigned long boost =
        std::min(matchManager->boostProvider ? matchManager->boostProvider() : 0UL,
                 PosseManager::getMaxBoostMs());

        // Snapshot boost at press time so the result screen can display it
        // even if supporters unplug before the match finalizes.
        activeMatchState->boostMs = boost;
        activeMatchState->penaltyMs = penaltyMs;

        LOG_I(MATCH_MANAGER_TAG, "Button pressed! Reaction time: %lu ms (boost %lu) for %s",
              reactionTimeMs, boost, activeMatchState->localIsHunter ? "Hunter" : "Bounty");

        activeMatchState->localIsHunter ? matchManager->setHunterDrawTime(reactionTimeMs)
                                        : matchManager->setBountyDrawTime(reactionTimeMs);

        // Player stats record the raw (unboosted) reaction time — boost is a
        // match-time advantage, not an achievement the player actually made.
        player->addReactionTime(reactionTimeMs);

        LOG_I(MATCH_MANAGER_TAG, "Stored reaction time in MatchManager");

        LOG_I(MATCH_MANAGER_TAG, "Broadcasting DRAW_RESULT to opponent MAC: %s",
              MacToString(activeMatchState->opponentMac.data()));

        // Raw time for the opponent's record, boost for its comparison.
        matchManager->sendCommand(activeMatchState->opponentMac.data(), MatchCmd::DRAW_RESULT,
                                  matchManager->getCurrentMatch()->getMatchId(), reactionTimeMs,
                                  boost, activeMatchState->localIsHunter);

        matchManager->setReceivedButtonPush();
    };

    buttonMasher = [](void *ctx) {
        MatchManager* matchManager = static_cast<MatchManager*>(ctx);
        matchManager->activeMatchState.buttonMasherCount++;
        LOG_I(MATCH_MANAGER_TAG, "Button masher count: %d",
              matchManager->activeMatchState.buttonMasherCount);
    };
}

bool MatchManager::isFromActiveMatchOpponent(const MatchCommand& command) const {
    if (!activeMatchState.match.has_value()) return false;
    if (memcmp(command.wifiMacAddr, activeMatchState.opponentMac.data(), 6) != 0) return false;
    if (strcmp(command.matchId, activeMatchState.match->getMatchId()) != 0) return false;
    return true;
}

void MatchManager::listenForMatchEvents(const MatchCommand& command) {
    listenForMatchEvents(command, nullptr);
}

void MatchManager::listenForMatchEvents(const MatchCommand& command,
                                        const RegisteredMatchPacket* registration) {
    LOG_I(MATCH_MANAGER_TAG, "Received command: %d", command.command);

    if (command.command == MatchCmd::SEND_MATCH_ID) {
        // Before a match exists, accept offers only from a cable-established direct peer.
        LOG_I(MATCH_MANAGER_TAG, "Received SEND_MATCH_ID command from opponent");
        if (!rdc_ || !rdc_->isDirectPeer(command.wifiMacAddr)) {
            LOG_W(MATCH_MANAGER_TAG, "Rejecting SEND_MATCH_ID: sender not an RDC direct peer");
            return;
        }
        if (activeMatchState.match &&
            (!isAwaitingInitialMatchReply() || isFromActiveMatchOpponent(command))) {
            return;
        }
        bool shootoutActive = shootoutManager_ && shootoutManager_->active();
        if(!shootoutActive && player->isHunter() == command.isHunter) {
            // Echo the sender's matchId/MAC: activeMatchState.match is still empty.
            sendCommand(command.wifiMacAddr, MatchCmd::MATCH_ROLE_MISMATCH, command.matchId, 0, 0,
                        player->isHunter());
            return;
        }
        receiveMatchOffer(command);
    } else if (command.command == MatchCmd::ACCEPT_REGISTRATION) {
        if (!isFromActiveMatchOpponent(command) ||
            command.isHunter == activeMatchState.localIsHunter ||
            activeMatchState.handshake != MatchHandshake::SENT_REGISTRATION_OFFER) {
            return;
        }
        activeMatchState.handshake = MatchHandshake::SENT_REGISTERED_MATCH_ID;
        activeMatchState.handshakeTimer.setTimer(REGISTERED_ROUND_TRIP_TIMEOUT_MS);
        sendHandshakeCommand(MatchCmd::SEND_REGISTERED_MATCH_ID);
    } else if (command.command == MatchCmd::SEND_REGISTERED_MATCH_ID) {
        if (!registration || !isFromActiveMatchOpponent(command) ||
            command.isHunter == activeMatchState.localIsHunter ||
            activeMatchState.handshake != MatchHandshake::AWAITING_REGISTERED_MATCH_ID) {
            return;
        }
        setOpponentRegistration(*registration);
        acknowledgeMatch(MatchCmd::REGISTERED_MATCH_ID_ACK);
    } else if (command.command == MatchCmd::MATCH_ID_ACK ||
               command.command == MatchCmd::REGISTERED_MATCH_ID_ACK) {
        if (!isFromActiveMatchOpponent(command)) return;
        if (command.command == MatchCmd::MATCH_ID_ACK) {
            if (!isAwaitingInitialMatchReply()) return;
        } else {
            if (!registration ||
                activeMatchState.handshake != MatchHandshake::SENT_REGISTERED_MATCH_ID ||
                command.isHunter == activeMatchState.localIsHunter) {
                return;
            }
            setOpponentRegistration(*registration);
        }
        cancelHandshake();
        if (activeMatchState.localIsHunter) {
            activeMatchState.match->setBountyId(command.playerId);
        } else {
            activeMatchState.match->setHunterId(command.playerId);
        }
        activeMatchState.handshake = MatchHandshake::NONE;
        activeMatchState.handshakeTimer.invalidate();
        auto* clock = SimpleTimer::getPlatformClock();
        LOG_D(MATCH_MANAGER_TAG, "TIMING matchAck-ready T=%lu", clock ? clock->milliseconds() : 0UL);
        activeMatchState.matchIsReady = true;
    } else if (command.command == MatchCmd::MATCH_ROLE_MISMATCH) {
        LOG_I(MATCH_MANAGER_TAG, "Received MATCH_ROLE_MISMATCH command from opponent");
        if (!isFromActiveMatchOpponent(command)) return;
        if (!isAwaitingInitialMatchReply()) return;
        abandonHandshake();
        return;
    } else if (command.command == MatchCmd::DRAW_RESULT ||
               command.command == MatchCmd::NEVER_PRESSED) {
        LOG_I(MATCH_MANAGER_TAG, "Received DRAW_RESULT command from opponent");
        if (!isFromActiveMatchOpponent(command)) return;
        // A frame naming this device's own slot would overwrite the local time.
        if (command.isHunter == activeMatchState.localIsHunter) {
            LOG_W(MATCH_MANAGER_TAG, "Rejecting draw result: names the local draw slot");
            return;
        }
        // A negative raw time would beat every honest draw.
        if (command.playerDrawTime < 0) {
            LOG_W(MATCH_MANAGER_TAG, "Rejecting draw result: negative draw time");
            return;
        }

        const long opponentTime = command.playerDrawTime;
        // No frame earns more than a full posse can give.
        activeMatchState.opponentBoostMs = std::min(command.boostMs, PosseManager::getMaxBoostMs());

        LOG_I(MATCH_MANAGER_TAG, "Opponent reaction time: %ld ms (boost %lu)", opponentTime,
              activeMatchState.opponentBoostMs);

        command.isHunter ? setHunterDrawTime(opponentTime) : setBountyDrawTime(opponentTime);

        if (command.command == MatchCmd::NEVER_PRESSED) {
            activeMatchState.opponentNeverPressed = true;
        }

        setReceivedDrawResult();
    } else {
        LOG_W(MATCH_MANAGER_TAG, "Received unexpected command in Match Manager: %d", command.command);
    }
}

void MatchManager::sendNeverPressed(unsigned long pityTime) {
    if (!activeMatchState.match.has_value()) {
        LOG_E(MATCH_MANAGER_TAG, "Cannot send NEVER_PRESSED - no active match");
        return;
    }

    activeMatchState.localIsHunter ? setHunterDrawTime(pityTime) : setBountyDrawTime(pityTime);
    setNeverPressed();
    // Mirror what gets uploaded: every match contributes a draw time to the server,
    // so on-device "average reaction" should include pity times too.
    player->addReactionTime(pityTime);

    sendCommand(activeMatchState.opponentMac.data(), MatchCmd::NEVER_PRESSED,
                activeMatchState.match->getMatchId(), pityTime, 0, activeMatchState.localIsHunter);
}

bool MatchManager::isMatchReady() const { return activeMatchState.matchIsReady; }