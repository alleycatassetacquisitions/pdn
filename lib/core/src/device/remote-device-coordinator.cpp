#include "device/remote-device-coordinator.hpp"
#include "device/drivers/serial-wrapper.hpp"
#include "device/serial-manager.hpp"
#include "device/drivers/logger.hpp"
#include "utils/http-date.hpp"
#include "wireless/mac-functions.hpp"
#include "device/drivers/peer-comms-types.hpp"
#include "device/hello-link-machine.hpp"

RemoteDeviceCoordinator::RemoteDeviceCoordinator() = default;

#ifndef NATIVE_BUILD
// Free entry point xTaskCreate can take directly; the loop lives in a member so
// it can read the cooperative-stop flags.
static void connectivityTaskEntry(void* ctx) {
    static_cast<RemoteDeviceCoordinator*>(ctx)->connectivityTaskBody();
}

void RemoteDeviceCoordinator::connectivityTaskBody() {
    for (;;) {
        // Check before touching any state so a stop can never race an emit.
        if (connectivityTaskStopRequested.load()) {
            connectivityTaskExited.store(true);
            vTaskDelete(nullptr);  // self-delete; never returns
        }
        emitHello();
        vTaskDelay(pdMS_TO_TICKS(HELLO_CADENCE_MS));
    }
}
#endif

RemoteDeviceCoordinator::~RemoteDeviceCoordinator() {
#ifndef NATIVE_BUILD
    // Cooperatively stop the emit task before freeing anything it dereferences:
    // request exit, then wait for the task to observe it and self-delete. A
    // cross-core vTaskDelete could otherwise cut it mid-emit, stranding the UART
    // lock or dereferencing freed state.
    if (connectivityTaskHandle != nullptr) {
        connectivityTaskStopRequested.store(true);
        while (!connectivityTaskExited.load()) {
            vTaskDelay(pdMS_TO_TICKS(HELLO_CADENCE_MS));
        }
        connectivityTaskHandle = nullptr;
    }
#endif
    // Drop the byte callbacks: they capture `this` and live on the externally
    // owned jacks, so a post-destruction exec() would otherwise call a lambda
    // over freed memory.
    for (SerialIdentifier jack : HELLO_JACKS) {
        HWSerialWrapper* hw = jackWrapper(jack);
        if (hw != nullptr) hw->setByteCallback(nullptr);
        delete helloByJack[jackIndex(jack)].machine;
        helloByJack[jackIndex(jack)].machine = nullptr;
    }
    // Owns the channels; deletes them and their driver rx bindings.
    delete transport;
}

void RemoteDeviceCoordinator::initialize(WirelessManager* radio, SerialManager* serial,
                                         Device* device) {
    serialManager = serial;
    wirelessManager = radio;
    if (device != nullptr) {
        selfDeviceType = device->getDeviceType();
    }

    // One device-level channel per device-type PktType. Claiming a channel makes
    // its receive path live (the transport installs the driver rx handler). The
    // abandon callback is a no-op: an unreachable peer's jack link self-heals to
    // IDLE via the context-exchange timeout (HelloConnectingState, contextTimeoutMs).
    // The packet's PktType picks the channel that decodes a context; a jack takes
    // it only if that kind is the one its cable HELLO declared. RDC forwards the
    // profile bytes opaquely, reading only FdnProfile::utcUnixMs for the clock.
    transport = new ReliableTransport(wirelessManager);
    pdnContextChannel = transport->channel<PdnConnectionContext>(PktType::PDN_CONNECTION_CONTEXT);
    if (pdnContextChannel != nullptr) {
        pdnContextChannel->onReceive(
        [this](const uint8_t* fromMac, const PdnConnectionContext& ctx) {
            onContextReceived(fromMac, DeviceType::PDN, ctx.chainRole, ctx.player.userId,
                              reinterpret_cast<const uint8_t*>(&ctx.player), sizeof(ctx.player));
        });
    }
    fdnContextChannel = transport->channel<FdnConnectionContext>(PktType::kFdnConnectionContext);
    if (fdnContextChannel != nullptr) {
        fdnContextChannel->onReceive(
        [this](const uint8_t* fromMac, const FdnConnectionContext& ctx) {
            // An FDN carries no player id, so its jack reports none.
            onContextReceived(fromMac, DeviceType::FDN, ctx.chainRole, PEER_USER_ID_NONE,
                              reinterpret_cast<const uint8_t*>(&ctx.fdn), sizeof(ctx.fdn));
        });
    }

    // Last: the jacks start carrying HELLO only once every channel a link event
    // can reach is claimed.
    enableHelloConnectivity();
}

void RemoteDeviceCoordinator::sync(Device* PDN) {
    // Platform-loop-owns-the-pump: drive reliable-transport retransmits/abandon
    // here every tick. Game managers must not pump it.
    if (transport != nullptr) transport->sync();

    for (SerialIdentifier jack : HELLO_JACKS) {
        HelloLinkMachine* machine = helloByJack[jackIndex(jack)].machine;
        if (machine) machine->onStateLoop(PDN);
    }
    // Three separate sites move the derived role: a link commits to CONNECTED in
    // the loop above, dies through the Idle mount inside it, or latches a ring
    // during HELLO parsing between ticks. Poll once per tick to catch all three.
    // onRingClosed keeps firing at its own decision site (it is the shootout
    // coordinator claim point), so a ring closure and the RING role it implies
    // can be up to one tick apart.
    maybeFireChainRoleChange();
}

size_t RemoteDeviceCoordinator::jackIndex(SerialIdentifier jack) const {
    switch (jack) {
        case SerialIdentifier::INPUT_JACK:           return 0;
        case SerialIdentifier::OUTPUT_JACK:          return 1;
        case SerialIdentifier::INPUT_JACK_SECONDARY: return 2;
        default:                                     return 1;
    }
}

JackStatus RemoteDeviceCoordinator::getJackStatus(SerialIdentifier jack) {
    const HelloLinkMachine* machine = helloByJack[jackIndex(jack)].machine;
    if (machine == nullptr) return JackStatus::DISCONNECTED;
    switch (machine->currentStateId()) {
        case HelloLinkStateId::HELLO_LINK_CONNECTED: return JackStatus::CONNECTED;
        case HelloLinkStateId::HELLO_LINK_CONNECTING: return JackStatus::CONNECTING;
        default: return JackStatus::DISCONNECTED;
    }
}

void RemoteDeviceCoordinator::setChainChangeCallback(std::function<void()> callback) {
    chainChangeCallback = std::move(callback);
}

DeviceType RemoteDeviceCoordinator::getPeerDeviceType(SerialIdentifier jack) const {
    // The cable HELLO's kind, reported once a context of that kind has landed.
    const JackHelloLink& link = helloByJack[jackIndex(jack)];
    if (link.machine == nullptr || link.peerProfileLen == 0) return DeviceType::UNKNOWN;
    return link.machine->peerType();
}

const uint8_t* RemoteDeviceCoordinator::getPeerMac(SerialIdentifier jack) const {
    const HelloLinkMachine* machine = helloByJack[jackIndex(jack)].machine;
    // An Idle jack has no peer. It can already hold the MAC that arms next
    // tick's commit to Connecting, and serving that would contradict the same
    // jack reporting DISCONNECTED.
    if (machine == nullptr || machine->currentStateId() == HelloLinkStateId::HELLO_LINK_IDLE) {
        return nullptr;
    }
    return machine->peer().data();
}

bool RemoteDeviceCoordinator::isDirectPeer(const uint8_t* mac) const {
    if (!mac) return false;
    for (SerialIdentifier jack : HELLO_JACKS) {
        const uint8_t* peer = getPeerMac(jack);
        if (peer && memcmp(peer, mac, 6) == 0) return true;
    }
    return false;
}

void RemoteDeviceCoordinator::notifyChainChange() {
    // Copied before the call for the same reason the jack-change dispatch does
    // it: a handler that reacts by tearing its own state down clears this slot,
    // destroying the std::function whose operator() frame is still live.
    std::function<void()> handler = chainChangeCallback;
    if (handler) handler();
}

// ---- Per-jack HELLO connectivity ----

unsigned long RemoteDeviceCoordinator::nowMs() {
    PlatformClock* clock = SimpleTimer::getPlatformClock();
    return clock != nullptr ? clock->milliseconds() : 0;
}

HWSerialWrapper* RemoteDeviceCoordinator::jackWrapper(SerialIdentifier jack) const {
    if (serialManager == nullptr) return nullptr;
    switch (jack) {
        case SerialIdentifier::OUTPUT_JACK: return serialManager->getOutputJack();
        case SerialIdentifier::INPUT_JACK: return serialManager->getInputJack();
        case SerialIdentifier::INPUT_JACK_SECONDARY: return serialManager->getSecondaryInputJack();
        default: return nullptr;
    }
}

void RemoteDeviceCoordinator::enableHelloConnectivity() {
    if (wirelessManager != nullptr) {
        const uint8_t* mac = wirelessManager->getMacAddress();
        if (mac != nullptr) memcpy(selfMac.data(), mac, 6);
    }

    for (SerialIdentifier jack : HELLO_JACKS) {
        HWSerialWrapper* hw = jackWrapper(jack);
        if (hw == nullptr) continue;
        JackHelloLink& link = helloByJack[jackIndex(jack)];
        link.parser.setHelloFrameHandler(
        [this, jack](const HelloPayload& hello) { onHelloReceived(jack, hello); });
        // exec() runs on the main loop, so the parser is fed single-threaded.
        hw->setByteCallback(
        [this, jack](uint8_t b) { helloByJack[jackIndex(jack)].parser.feed(&b, 1); });

        HelloLinkContext context;
        context.jack = jack;
        context.nowMs = [] { return RemoteDeviceCoordinator::nowMs(); };
        context.onContextRequest = [this](SerialIdentifier j) { initiateContextExchange(j); };
        context.onJackChange = [this](SerialIdentifier j, bool connected) {
            // The upstream link reaching Connected is the moment its advertised
            // head becomes adoptable, and the game layer must see the resulting
            // chain state on the connect it is told about — so adopt first.
            if (connected) {
                if (j == SerialIdentifier::INPUT_JACK) {
                    adoptUpstreamHead();
                    if (ringLatched) rosterChanged();
                }
                if (j == SerialIdentifier::OUTPUT_JACK && isChainLink(j)) {
                    downstream = {helloByJack[jackIndex(j)].machine->peer()};
                    rosterChanged();
                }
                publishHelloState();
            }
            // Copied before the call: a handler that reacts by dismounting its own
            // state clears this slot, which would destroy the std::function whose
            // operator() frame is still live.
            JackChangeCallback handler = jackChangeCallback;
            if (handler) handler(j, connected);
            // Connects only. A disconnect reaches here during the Connected
            // state's dismount, while this jack still names its departing peer
            // and still reads CONNECTED, so the chain state a subscriber would
            // read is the one that just stopped being true. onLinkDown below
            // reports that edge instead, from Idle, where the accessors agree.
            if (connected) notifyChainChange();
        };
        // Every link-death path mounts Idle; the initial mount fires this too, a
        // no-op on zero state.
        context.onLinkDown = [this, jack](SerialIdentifier j, const std::array<uint8_t, 6>& mac) {
            helloByJack[jackIndex(jack)].parser.requestReset();
            if (MacToUInt64(mac.data()) != 0) {
                // An FDN can leave before its wireless profile arrives.
                const bool wasFdn =
                helloByJack[jackIndex(j)].machine->peerType() == DeviceType::FDN;
                releaseHelloPeer(j, mac.data());
                if (j == SerialIdentifier::OUTPUT_JACK && !wasFdn) trim(0);
            }
            onLinkLost(jack);
            // This is where a link death is reported: Idle is mounted, so the jack
            // now answers IDLE and hands back no peer. Reporting it from the jack
            // change instead would describe the link as still up — that callback
            // runs during the Connected state's dismount — and a subscriber has no
            // way to ask again later, so a peer returning on the same MAC would
            // look unchanged to everyone downstream.
            notifyChainChange();
        };
        context.silentLinkMs = HELLO_SILENT_LINK_MS;
        context.contextTimeoutMs = CONTEXT_EXCHANGE_TIMEOUT_MS;
        link.machine = new HelloLinkMachine(std::move(context));
        link.machine->initialize(nullptr);  // states ignore Device*; mounts Idle
    }

#ifndef NATIVE_BUILD
    if (!externalConnectivityTask && connectivityTaskHandle == nullptr) {
        xTaskCreate(connectivityTaskEntry, "rdc-hello", CONNECTIVITY_TASK_STACK, this,
                    CONNECTIVITY_TASK_PRIORITY, &connectivityTaskHandle);
    }
#endif
}

void RemoteDeviceCoordinator::emitHello() {
    HelloPayload hello{};
    memcpy(hello.source, selfMac.data(), 6);
    hello.deviceType = static_cast<uint8_t>(selfDeviceType);
    const uint64_t snapshot = publishedHelloState.load();
    for (SerialIdentifier jack : HELLO_JACKS) {
        HWSerialWrapper* hw = jackWrapper(jack);
        if (hw == nullptr) continue;
        const uint64_t state =
        jack == SerialIdentifier::INPUT_JACK ? reverseHello.load() : snapshot;
        unpackMac(state, hello.headMac);
        hello.flags = static_cast<uint8_t>(state >> 48);
        for (uint8_t b : encodeHelloFrame(hello))
            hw->print(static_cast<char>(b));
    }
}

void RemoteDeviceCoordinator::onHelloReceived(SerialIdentifier jack, const HelloPayload& hello) {
    // Reject an all-zero source (open jack) and our own echo before any liveness
    // stamp: the output TX pin can loop back through the TRS contacts, and a
    // self-HELLO must never keep a dead cable "alive" or fake a peer. The RDC owns
    // selfMac, so this guard stays here rather than in the link SM.
    if (MacToUInt64(hello.source) == 0) return;
    if (memcmp(hello.source, selfMac.data(), 6) == 0) return;

    const auto type = static_cast<DeviceType>(hello.deviceType);
    if (type != DeviceType::PDN && type != DeviceType::FDN) return;

    // The machine records the peer MAC and, for a first HELLO on any Idle jack,
    // fires onContextRequest -> initiateContextExchange as it enters Connecting.
    JackHelloLink& link = helloByJack[jackIndex(jack)];
    if (link.machine) link.machine->onHelloReceived(hello);

    if (selfDeviceType != DeviceType::PDN || type != DeviceType::PDN) return;
    if (jack == SerialIdentifier::INPUT_JACK) {
        applyUpstreamHead(hello);
        if (!isChainLink(jack) || memcmp(link.machine->peer().data(), hello.source, 6)) return;
        const uint8_t count = hello.flags >> 2;
        // A count from another cut generation cannot acknowledge our list.
        if (((hello.flags & HELLO_FLAG_CUT) != 0) != cut) {
            if (truncateAt == MAX_CHAIN_MEMBERS) truncateAt = 0;
        } else if (count <= truncateAt) {
            truncateAt = MAX_CHAIN_MEMBERS;
        }
        // Permit one speculative address per advancing prefix. On a stalled
        // acknowledgment hold the gap, even when RX drains several frames.
        if (count != acknowledged) triedAhead = false;
        acknowledged = count;
        lookahead = !triedAhead && (reverseHello.load() >> 50) == count + 1u;
        triedAhead |= lookahead;
        publishDelta();
    } else if (jack == SerialIdentifier::OUTPUT_JACK && isChainLink(jack) &&
               !memcmp(link.machine->peer().data(), hello.source, 6)) {
        receiveDelta(hello);
    }
}

void RemoteDeviceCoordinator::initiateContextExchange(SerialIdentifier jack) {
    HelloLinkMachine* machine = helloByJack[jackIndex(jack)].machine;
    if (machine == nullptr) return;
    const uint8_t* mac = machine->peer().data();
    // Apply any context that beat this jack's HELLO and was cached while it was still
    // Idle. Runs for every jack entering Connecting, before the send-collapse below,
    // so the second jack of a 2-node ring still gets the cached context.
    drainBufferedContext(jack);
    // In a 2-node ring both our jacks face the same peer and connect in the same
    // tick; our context is identical on each, so one copy suffices. Skip if a send
    // to this MAC is already pending rather than putting a second frame on the air
    // (the Resender transmits each send immediately, so it would NOT be collapsed).
    if (isContextSendPending(mac)) return;
    sendSelfContext(mac);
}

void RemoteDeviceCoordinator::sendSelfContext(const uint8_t* mac) {
    // Each device describes itself, so the payload is chosen by THIS device's kind,
    // not the peer's, and the role is read at send time: a resend on a role change
    // has to carry the position this device holds now, not the one it held at plug-in.
    const uint8_t role = static_cast<uint8_t>(getChainRole());
    if (selfDeviceType == DeviceType::FDN) {
        if (fdnContextChannel == nullptr) return;
        FdnConnectionContext ctx{};
        ctx.chainRole = role;
        PlatformClock* clock = SimpleTimer::getPlatformClock();
        const int64_t unixMs = clock != nullptr ? clock->unixMilliseconds() : 0;
        ctx.fdn.utcUnixMs = isValidUtcUnixMs(unixMs) ? unixMs : 0;
        fdnContextChannel->sendReliable(mac, ctx);
        return;
    }
    if (pdnContextChannel == nullptr) return;
    PdnConnectionContext ctx{};
    ctx.chainRole = role;
    if (selfProfileProvider) ctx.player = selfProfileProvider();
    pdnContextChannel->sendReliable(mac, ctx);
}

void RemoteDeviceCoordinator::resendContext() {
    // No pending-send guard, unlike the initiate path: there the queued payload is
    // the one we would re-queue, here it is the STALE one this call exists to
    // replace. The context channels supersede per target, so the fresh send drops
    // the unacked entry and its old bytes.
    std::array<std::array<uint8_t, 6>, NUM_JACKS> alreadySent{};
    size_t sentCount = 0;
    for (SerialIdentifier jack : HELLO_JACKS) {
        JackHelloLink& link = helloByJack[jackIndex(jack)];
        if (link.machine == nullptr ||
            link.machine->currentStateId() != HelloLinkStateId::HELLO_LINK_CONNECTED)
            continue;
        link.contextResendThrottleTimer.setTimer(CONTEXT_EXCHANGE_TIMEOUT_MS);
        const uint8_t* mac = link.machine->peer().data();
        // A 2-node ring faces the same peer on more than one jack and one copy
        // covers them all. Every MAC covered so far is checked, not just the last
        // one: the jacks sharing a peer need not be adjacent in HELLO_JACKS.
        bool covered = false;
        for (size_t i = 0; i < sentCount; ++i) {
            if (memcmp(alreadySent[i].data(), mac, 6) == 0) covered = true;
        }
        if (covered) continue;
        memcpy(alreadySent[sentCount++].data(), mac, 6);
        sendSelfContext(mac);
    }
}

bool RemoteDeviceCoordinator::isContextSendPending(const uint8_t* mac) const {
    if (pdnContextChannel != nullptr && pdnContextChannel->isPending(mac)) return true;
    if (fdnContextChannel != nullptr && fdnContextChannel->isPending(mac)) return true;
    return false;
}

void RemoteDeviceCoordinator::onContextReceived(const uint8_t* fromMac, DeviceType peerType,
                                                uint8_t chainRole, uint16_t peerUserId,
                                                const uint8_t* profile, size_t len) {
    // Radio can beat serial, including on the second jack of a two-device ring.
    // Keep a copy for late HELLOs and match each live jack independently.
    bufferContext(fromMac, peerType, chainRole, peerUserId, profile, len);
    bool appliedToConnectingJack = false;
    JackHelloLink* firstConnectedLink = nullptr;
    for (SerialIdentifier jack : HELLO_JACKS) {
        JackHelloLink& link = helloByJack[jackIndex(jack)];
        if (link.machine == nullptr) continue;
        if (!link.machine->matchesPeer(fromMac, peerType)) continue;
        const int state = link.machine->currentStateId();
        if (state == HelloLinkStateId::HELLO_LINK_CONNECTING) {
            completeJackContext(jack, peerType, chainRole, peerUserId, profile, len);
            appliedToConnectingJack = true;
        } else if (state == HelloLinkStateId::HELLO_LINK_CONNECTED) {
            recordJackContext(jack, peerType, chainRole, peerUserId, profile, len);
            if (firstConnectedLink == nullptr) firstConnectedLink = &link;
        }
    }
    if (firstConnectedLink == nullptr) return;

    const bool resend = !appliedToConnectingJack &&
                        (!firstConnectedLink->contextResendThrottleTimer.isRunning() ||
                         firstConnectedLink->contextResendThrottleTimer.expired()) &&
                        !isContextSendPending(fromMac);
    if (resend) sendSelfContext(fromMac);

    ContextReceivedCallback handler = contextReceivedCallback;
    for (SerialIdentifier jack : HELLO_JACKS) {
        JackHelloLink& link = helloByJack[jackIndex(jack)];
        if (link.machine == nullptr ||
            link.machine->currentStateId() != HelloLinkStateId::HELLO_LINK_CONNECTED)
            continue;
        if (!link.machine->matchesPeer(fromMac, peerType)) continue;
        if (resend) link.contextResendThrottleTimer.setTimer(CONTEXT_EXCHANGE_TIMEOUT_MS);
        if (handler) handler(jack, peerType, profile, len);
    }
}

void RemoteDeviceCoordinator::recordJackContext(SerialIdentifier jack, DeviceType peerType,
                                                uint8_t chainRole, uint16_t peerUserId,
                                                const uint8_t* profile, size_t len) {
    JackHelloLink& link = helloByJack[jackIndex(jack)];
    link.peerChainRole = chainRole;
    // The bound is belt-and-braces: ReliableChannel rejects any frame whose length
    // is not exactly sizeof(P), so both callers pass a compile-time size that fits.
    link.peerProfileLen = std::min(len, link.peerProfile.size());
    memcpy(link.peerProfile.data(), profile, link.peerProfileLen);
    link.peerUserId = peerUserId;

    if (selfDeviceType == DeviceType::PDN && peerType == DeviceType::FDN &&
        len >= sizeof(FdnProfile)) {
        FdnProfile fdn{};
        memcpy(&fdn, profile, sizeof(fdn));
        if (isValidUtcUnixMs(fdn.utcUnixMs)) {
            PlatformClock* clock = SimpleTimer::getPlatformClock();
            if (clock != nullptr) {
                clock->setUnixMilliseconds(fdn.utcUnixMs);
            }
        }
    }
}

void RemoteDeviceCoordinator::completeJackContext(SerialIdentifier jack, DeviceType peerType,
                                                  uint8_t chainRole, uint16_t peerUserId,
                                                  const uint8_t* profile, size_t len) {
    recordJackContext(jack, peerType, chainRole, peerUserId, profile, len);
    JackHelloLink& link = helloByJack[jackIndex(jack)];
    if (link.machine != nullptr && link.machine->didMarkContextComplete()) return;
    if (contextReceivedCallback) contextReceivedCallback(jack, peerType, profile, len);
    onContextExchangeComplete(jack);
}

void RemoteDeviceCoordinator::bufferContext(const uint8_t* fromMac, DeviceType peerType,
                                            uint8_t chainRole, uint16_t peerUserId,
                                            const uint8_t* profile, size_t len) {
    const unsigned long now = nowMs();
    BufferedContext* slot = nullptr;
    BufferedContext* oldest = &contextBuffer[0];
    for (BufferedContext& e : contextBuffer) {
        // Replace only the same MAC and kind while space remains.
        if (e.valid && e.peerType == peerType && memcmp(e.mac.data(), fromMac, 6) == 0) {
            slot = &e;
            break;
        }
        const bool reusable = !e.valid || e.isExpiredAt(now);
        if (reusable && slot == nullptr) slot = &e;
        // Raw stamps invert across clock wraparound; compare elapsed age.
        if (now - e.arrivedAtMs > now - oldest->arrivedAtMs) oldest = &e;
    }
    if (slot == nullptr) slot = oldest;  // full of fresh entries: evict the oldest

    memcpy(slot->mac.data(), fromMac, 6);
    slot->peerType = peerType;
    slot->chainRole = chainRole;
    slot->peerUserId = peerUserId;
    slot->len = len < slot->profile.size() ? len : slot->profile.size();
    memcpy(slot->profile.data(), profile, slot->len);
    slot->arrivedAtMs = now;
    slot->valid = true;
}

void RemoteDeviceCoordinator::drainBufferedContext(SerialIdentifier jack) {
    const HelloLinkMachine& machine = *helloByJack[jackIndex(jack)].machine;
    const unsigned long now = nowMs();
    for (BufferedContext& e : contextBuffer) {
        if (!e.valid) continue;
        if (e.isExpiredAt(now)) {
            e.valid = false;  // expired before its jack ever connected (stale/attacker)
            continue;
        }
        if (!machine.matchesPeer(e.mac.data(), e.peerType)) continue;
        // Apply to THIS jack only, and leave the entry valid: the peer's other jack (a
        // 2-node ring) drains its own copy when it connects a tick later. Applying
        // per-jack keeps the context callback firing exactly once per jack. TTL clears it.
        completeJackContext(jack, e.peerType, e.chainRole, e.peerUserId, e.profile.data(), e.len);
    }
}

void RemoteDeviceCoordinator::releaseHelloPeer(SerialIdentifier jack, const uint8_t* mac) {
    // Per-jack residue clears unconditionally: the next peer on this jack must
    // not inherit the departed peer's chainRole during its CONNECTING window.
    helloByJack[jackIndex(jack)].peerChainRole = 0;
    helloByJack[jackIndex(jack)].peerUserId = PEER_USER_ID_NONE;
    helloByJack[jackIndex(jack)].peerProfileLen = 0;
    // Defence in depth: the zeroed length already hides the bytes from
    // getPeerProfile, but a departed peer's identity should not sit in RAM.
    helloByJack[jackIndex(jack)].peerProfile.fill(0);
    helloByJack[jackIndex(jack)].contextResendThrottleTimer.invalidate();
    // Keep context retries if another jack still faces this peer (2-node ring);
    // this jack is already Idle so isDirectPeer skips it.
    if (!isDirectPeer(mac)) {
        if (pdnContextChannel != nullptr) pdnContextChannel->cancel(mac);
        if (fdnContextChannel != nullptr) fdnContextChannel->cancel(mac);
    }
}

void RemoteDeviceCoordinator::onContextExchangeComplete(SerialIdentifier jack) {
    HelloLinkMachine* machine = helloByJack[jackIndex(jack)].machine;
    if (machine) machine->onContextExchangeComplete();
}

RemoteDeviceCoordinator::HelloLinkState
RemoteDeviceCoordinator::getHelloLinkState(SerialIdentifier jack) const {
    const HelloLinkMachine* machine = helloByJack[jackIndex(jack)].machine;
    if (machine == nullptr) return HelloLinkState::IDLE;
    switch (machine->currentStateId()) {
        case HelloLinkStateId::HELLO_LINK_CONNECTED: return HelloLinkState::CONNECTED;
        case HelloLinkStateId::HELLO_LINK_CONNECTING: return HelloLinkState::CONNECTING;
        default: return HelloLinkState::IDLE;
    }
}

void RemoteDeviceCoordinator::unpackMac(uint64_t value, uint8_t* out) {
    for (int i = 5; i >= 0; --i) {
        out[i] = static_cast<uint8_t>(value & 0xFF);
        value >>= 8;
    }
}

void RemoteDeviceCoordinator::publishHelloState() {
    uint64_t snapshot = MacToUInt64(chainHeadMac.data()) & HEAD_MAC_MASK;
    if (isInRing()) snapshot |= RING_CLOSED_BIT;
    if (receivedCut) snapshot |= CUT_BIT;
    // The first member is known from the source MAC. Acknowledge the rest.
    if (!downstream.empty()) snapshot |= static_cast<uint64_t>(downstream.size() - 1) << 50;
    publishedHelloState.store(snapshot);
    publishDelta();
}

RingRosterStatus RemoteDeviceCoordinator::getRingRosterStatus() const {
    if (!ringLatched || !upstreamRingClosed || !isChainLink(SerialIdentifier::INPUT_JACK))
        return RingRosterStatus::INCOMPLETE;
    if (downstream.size() >= MAX_CHAIN_MEMBERS) return RingRosterStatus::OVERSIZED;
    if (downstream.empty() ||
        downstream.back() != helloByJack[jackIndex(SerialIdentifier::INPUT_JACK)].machine->peer())
        return RingRosterStatus::INCOMPLETE;
    return RingRosterStatus::READY;
}

bool RemoteDeviceCoordinator::isInRing() const {
    if (ringLatched) return true;
    // Relayed membership. An upstream asserting closure only concerns this
    // device while the ring can still run through it, so both chain links must
    // be up — holding a head already implies a Connected INPUT, and the OUTPUT
    // check makes a pulled downstream cable, or an FDN plugged in its place,
    // drop membership here immediately rather than waiting for the head's own
    // evidence window.
    // Requiring a held head is also what keeps the relay acyclic: the latching
    // device holds none, so its assertion is never fed back to it and clearing
    // its latch drains the flag round the ring.
    if (MacToUInt64(chainHeadMac.data()) == 0) return false;
    if (!isChainLink(SerialIdentifier::OUTPUT_JACK)) return false;
    return upstreamRingClosed;
}

bool RemoteDeviceCoordinator::isChainLink(SerialIdentifier jack) const {
    return selfDeviceType == DeviceType::PDN &&
           getHelloLinkState(jack) == HelloLinkState::CONNECTED &&
           getPeerDeviceType(jack) != DeviceType::FDN;
}

ChainRole RemoteDeviceCoordinator::getChainRole() const {
    if (ringLatched) return ChainRole::RING;
    if (isChainLink(SerialIdentifier::INPUT_JACK)) {
        return ChainRole::CHILD;
    }
    if (isChainLink(SerialIdentifier::OUTPUT_JACK)) {
        return ChainRole::HEAD;
    }
    return ChainRole::STANDALONE;
}

const uint8_t* RemoteDeviceCoordinator::getHeadMac() const {
    if (MacToUInt64(chainHeadMac.data()) == 0) return nullptr;
    return chainHeadMac.data();
}

void RemoteDeviceCoordinator::applyUpstreamHead(const HelloPayload& hello) {
    const bool returned = upstreamRingClosed;
    upstreamRingClosed = (hello.flags & HELLO_FLAG_RING_CLOSED) != 0;

    // The upstream peer's effective head: its advertised headMac if it has one,
    // else its own MAC (meaning the peer is itself the head). Inheritance is not
    // an election — the head's MAC flows down the chain unchallenged; MACs are
    // compared only to break the latched-head conflict below.
    const uint8_t* peerEffectiveHead =
    MacToUInt64(hello.headMac) != 0 ? hello.headMac : hello.source;

    const bool peerHeadIsSelf = memcmp(peerEffectiveHead, selfMac.data(), 6) == 0;

    // A latched ring hears its own seeded head return on INPUT every cycle; that
    // return IS the evidence the ring still closes through us, so stamp it.
    if (ringLatched) {
        // Let the closure flag travel around the ring before claiming a
        // tournament. Several devices can latch together on a cold start.
        upstreamRingClosed &= peerHeadIsSelf;
        if (peerHeadIsSelf) lastSelfHeadReturnMs = nowMs();
        if (upstreamRingClosed != returned) rosterChanged();
    }

    // A different head on INPUT while latched is a head conflict: a second
    // latched head (symmetric 2-ring boot, two heads merging) or a replacement
    // head propagating hop-by-hop after a break elsewhere in the ring. Lower MAC
    // wins: stand down at once for a lower head — unlatching
    // unconditionally lets two latched heads depose each other and re-latch in
    // lockstep, re-firing ringClosed every cycle. For a higher head, hold the
    // latch only while self-returns are fresh: in a merge transient our own
    // claim keeps circulating and refreshing the stamp, but after a physical
    // break it can no longer complete the ring, so the evidence times out and
    // the new head must be adopted.
    if (ringLatched && !peerHeadIsSelf) {
        if (MacToUInt64(peerEffectiveHead) > MacToUInt64(selfMac.data()) &&
            nowMs() - lastSelfHeadReturnMs <= RING_EVIDENCE_TIMEOUT_MS) {
            return;
        }
        ringLatched = false;
    }

    // Ring: this device's own MAC returns on its INPUT jack, so the head it seeded
    // traveled the whole ring back. Gate on OUTPUT being a chain link (a downstream
    // exists), NOT on role==HEAD — two already-connected sub-chains merging into a
    // ring deliver our head back on an INPUT that is already CONNECTED, where
    // role==HEAD (which demands INPUT be un-connected) would miss the closure.
    if (!ringLatched && peerHeadIsSelf && isChainLink(SerialIdentifier::OUTPUT_JACK)) {
        ringLatched = true;
        upstreamAdvertisedHead.fill(0);
        upstreamRingClosed = false;
        // Seed the evidence stamp at closure so a break immediately after still
        // has a valid baseline to time out from.
        lastSelfHeadReturnMs = nowMs();
        chainHeadMac.fill(0);
        publishHelloState();
        // Copied before the call, as the chain-change dispatch is:
        // the subscriber is a game-layer manager that clears this slot in its own
        // destructor, so a handler reaching a teardown would free the std::function
        // whose operator() frame is still live.
        RingClosedCallback ringClosed = ringClosedCallback;
        if (ringClosed) ringClosed();
        return;
    }

    // A device never inherits its own MAC as a head (that is what "I am head"
    // encodes as an absent head_mac); the ring case above already handled it.
    if (peerHeadIsSelf) {
        publishHelloState();
        return;
    }

    // Record what the upstream claims and let the link machine decide whether it
    // counts: a HELLO is one-way evidence, adoption is not.
    memcpy(upstreamAdvertisedHead.data(), peerEffectiveHead, 6);
    adoptUpstreamHead();
    publishHelloState();
}

void RemoteDeviceCoordinator::adoptUpstreamHead() {
    // The INPUT link machine is the single authority on whether an upstream is
    // real. A one-way cable delivers its HELLOs forever while this side never
    // establishes; adopting off those would advertise a head no downstream can
    // reach.
    if (!isChainLink(SerialIdentifier::INPUT_JACK)) return;
    if (MacToUInt64(upstreamAdvertisedHead.data()) == 0) return;
    if (memcmp(chainHeadMac.data(), upstreamAdvertisedHead.data(), 6) == 0) return;
    chainHeadMac = upstreamAdvertisedHead;
}

void RemoteDeviceCoordinator::onLinkLost(SerialIdentifier jack) {
    // The FDN secondary input jack is a symbol link, not part of the INPUT/OUTPUT
    // chain, so its teardown must not open the ring or clear the inherited head.
    if (jack == SerialIdentifier::INPUT_JACK_SECONDARY) return;

    // A ring closes through both this device's chain links; losing either the
    // upstream (INPUT) or downstream (OUTPUT) one breaks the ring, so open it.
    ringLatched = false;

    // Only the upstream (INPUT) peer supplies the inherited head; its loss makes
    // this device its own head again.
    if (jack == SerialIdentifier::INPUT_JACK) {
        chainHeadMac.fill(0);
        acknowledged = 0;
        triedAhead = lookahead = false;
        truncateAt = 0;
        // The departed peer's claim dies with it, or the next upstream to reach
        // Connected would be adopted as whatever this one last advertised.
        upstreamAdvertisedHead.fill(0);
        upstreamRingClosed = false;
    }
    publishHelloState();
}

void RemoteDeviceCoordinator::maybeFireChainRoleChange() {
    const ChainRole role = getChainRole();
    if (role == lastChainRole) return;
    lastChainRole = role;
    // Copied before the call; see the ring-closed dispatch for why.
    ChainRoleChangeCallback roleChange = chainRoleChangeCallback;
    if (roleChange) roleChange(role);
}

// A hop can have 63 indirect members beyond its immediate OUTPUT peer.
static_assert(MAX_CHAIN_MEMBERS <= 64, "HELLO slot field overflow");

std::vector<std::array<uint8_t, 6>> RemoteDeviceCoordinator::getChainMembers() const {
    const ChainRole role = getChainRole();
    if (role == ChainRole::HEAD || role == ChainRole::RING) return downstream;
    return {};
}

// Upstream HELLOs carry a one-based position and a MAC. Position zero
// carries a length, retracting the suffix on a cut. Hold an edit until
// the adjacent peer acknowledges it, independently of every other hop.
void RemoteDeviceCoordinator::publishDelta() {
    if (!isChainLink(SerialIdentifier::INPUT_JACK)) {
        reverseHello.store(0);
        return;
    }
    const size_t size =
    ringLatched ? 0u : std::min<size_t>(downstream.size(), MAX_CHAIN_MEMBERS - 1);
    const size_t end = std::min<size_t>(size, truncateAt);
    uint64_t value = end;
    if (acknowledged < end) {
        const size_t index = std::min<size_t>(acknowledged + lookahead, end - 1);
        value = (static_cast<uint64_t>(index + 1) << 50) | MacToUInt64(downstream[index].data());
    }
    reverseHello.store(value | (cut ? CUT_BIT : 0));
}

void RemoteDeviceCoordinator::receiveDelta(const HelloPayload& hello) {
    const size_t position = hello.flags >> 2;
    if (position == 0) {
        const bool changed = receivedCut != ((hello.flags & HELLO_FLAG_CUT) != 0);
        receivedCut = hello.flags & HELLO_FLAG_CUT;
        if (1u + hello.headMac[5] < downstream.size())
            trim(1u + hello.headMac[5]);
        else if (changed)
            publishHelloState();
        return;
    }
    if (position != downstream.size()) return;
    receivedCut = hello.flags & HELLO_FLAG_CUT;
    Mac member;
    memcpy(member.data(), hello.headMac, 6);
    if (member == selfMac || !MacToUInt64(member.data()) ||
        std::find(downstream.begin(), downstream.end(), member) != downstream.end())
        return;
    downstream.push_back(member);
    rosterChanged();
}

void RemoteDeviceCoordinator::trim(size_t count) {
    if (count >= downstream.size()) return;
    downstream.resize(count);
    if (truncateAt == MAX_CHAIN_MEMBERS) cut = !cut;
    truncateAt = std::min<size_t>(truncateAt, count);
    rosterChanged();
}

void RemoteDeviceCoordinator::rosterChanged() {
    publishHelloState();
    MembershipChangeCallback callback = membershipChangeCallback;
    if (callback && !getHeadMac()) callback();
}
