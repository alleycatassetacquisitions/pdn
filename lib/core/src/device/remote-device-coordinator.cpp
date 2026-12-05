#include "device/remote-device-coordinator.hpp"
#include "device/drivers/serial-wrapper.hpp"
#include "device/serial-manager.hpp"
#include "device/drivers/logger.hpp"
#include "wireless/mac-functions.hpp"
#include "device/drivers/peer-comms-types.hpp"
#include "device/hello-link-machine.hpp"
#include "protocol-constants.hpp"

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

void RemoteDeviceCoordinator::initialize(WirelessManager* radio, SerialManager* serial, Device* device) {
    serialManager = serial;
    wirelessManager = radio;
    if (device != nullptr) {
        selfDeviceType = device->getDeviceType();
    }

    // One device-level channel per device-type PktType. Claiming a channel makes
    // its receive path live (the transport installs the driver rx handler). A
    // PDN context's abandon is a no-op: an unreachable peer's jack link self-heals
    // to IDLE via the context-exchange timeout (HelloConnectingState, contextTimeoutMs).
    // The packet's PktType alone picks which channel decodes a context; the
    // HELLO deviceType is not consulted. RDC forwards the profile bytes opaquely.
    transport = new ReliableTransport(wirelessManager);
    pdnContextChannel = transport->channel<PdnConnectionContext>(
        PktType::kPdnConnectionContext);
    if (pdnContextChannel != nullptr) {
        pdnContextChannel->onReceive(
            [this](const uint8_t* fromMac, const PdnConnectionContext& ctx) {
                onContextReceived(fromMac, DeviceType::PDN, ctx.chainRole, ctx.player.userId,
                                  reinterpret_cast<const uint8_t*>(&ctx.player),
                                  sizeof(ctx.player));
            });
    }
    // An FDN context carries the registration turn, so one given up on would
    // leave its PDN showing a turn the FDN has since moved: it goes again while
    // that peer stays Connected.
    fdnContextChannel = transport->channel<FdnConnectionContext>(
    PktType::kFdnConnectionContext, [this](uint8_t, const uint8_t* toMac) {
        for (SerialIdentifier jack : HELLO_JACKS) {
            const uint8_t* peer = getPeerMac(jack);
            if (getJackStatus(jack) == JackStatus::CONNECTED && peer != nullptr &&
                memcmp(peer, toMac, 6) == 0) {
                sendSelfContext(toMac);
                return;
            }
        }
    });
    if (fdnContextChannel != nullptr) {
        fdnContextChannel->onReceive(
            [this](const uint8_t* fromMac, const FdnConnectionContext& ctx) {
                // An FDN carries no player id, so its jack reports none.
                onContextReceived(fromMac, DeviceType::FDN, ctx.chainRole, PEER_USER_ID_NONE,
                                  reinterpret_cast<const uint8_t*>(&ctx.fdn),
                                  sizeof(ctx.fdn));
            });
    }

    // Head-roster channels. Abandons are no-ops: an unreachable head means
    // the member simply stays unconfirmed (or the roster edit is lost) until the
    // chain state changes and re-triggers the send — the accepted residual of the
    // no-ack design.
    connectionAnnounceChannel = transport->channel<ConnectionAnnouncePayload>(
        PktType::kConnectionAnnounce);
    if (connectionAnnounceChannel != nullptr) {
        connectionAnnounceChannel->onReceive(
            [this](const uint8_t* fromMac, const ConnectionAnnouncePayload& announce) {
                onConnectionAnnounce(fromMac, announce);
            });
        // SEND_SUCCESS on the announce IS its delivery signal: only then
        // may the HELLO confirmed bit rise. A head change mid-flight makes an
        // older announce's delivery stale — the re-announce to the current head
        // is what gates confirmed — so the seqId must match the latest announce
        // sent AND the destination must still be the head currently held.
        // confirmed therefore means "the head's radio took it", not "the head
        // admitted me": a roster at MAX_CHAIN_MEMBERS drops the announce after
        // the ack.
        connectionAnnounceChannel->setOnDelivered([this](uint8_t seqId, const uint8_t* toMac) {
            if (seqId != pendingAnnounceSeqId) return;
            if (MacToUInt64(chainHeadMac.data()) == 0 ||
                memcmp(chainHeadMac.data(), toMac, 6) != 0) {
                return;
            }
            chainHeadConfirmed = true;
            publishHelloState();
        });
    }
    // KEEP_DISTINCT: each report is a distinct event, not current state. A
    // demoted device routinely forwards two children's reports to the same head
    // in one tick; per-target supersede would erase the first one's retry slot.
    disconnectReportChannel = transport->channel<DisconnectReportPayload>(
        PktType::kDisconnectReport, {}, Resender::SendMode::KEEP_DISTINCT);
    if (disconnectReportChannel != nullptr) {
        disconnectReportChannel->onReceive(
            [this](const uint8_t* fromMac, const DisconnectReportPayload& report) {
                onDisconnectReport(fromMac, report);
            });
        // Only the newest report is tracked for the head-change re-send; an
        // older report's late delivery must not clear the newer pending one.
        disconnectReportChannel->setOnDelivered([this](uint8_t seqId, const uint8_t*) {
            if (seqId != pendingReportSeqId) return;
            clearPendingReport();
        });
    }
    headTransferChannel = transport->channel<HeadTransferPayload>(
        PktType::kHeadTransfer);
    if (headTransferChannel != nullptr) {
        headTransferChannel->onReceive(
            [this](const uint8_t* fromMac, const HeadTransferPayload& transfer) {
                onHeadTransfer(fromMac, transfer);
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
        JackHelloLink& link = helloByJack[jackIndex(jack)];
        // Ahead of the link machine: a frame written since the last tick is
        // reported while the link it went out on still stands, if it does.
        reportApplicationFrameOutcome(jack, link.applicationFrameHandOff.takeWritten());
        if (link.machine) link.machine->onStateLoop(PDN);
        if (link.pendingDeskExit.held) {
            const uint32_t session = getJackSession(jack);
            if (session != link.deskExitSession ||
                offerApplicationFrame(jack, ApplicationFrameKind::DESK_TRANSACTION,
                                      link.pendingDeskExit.payload.data(),
                                      link.pendingDeskExit.header.length, nullptr)) {
                link.pendingDeskExit.clear();
            }
        }
    }
    // Three separate sites move the derived role: a link commits to CONNECTED in
    // the loop above, dies through the Idle mount inside it, or latches a ring
    // during HELLO parsing between ticks. Poll once per tick to catch all three.
    // onRingClosed keeps firing at its own decision site (it is the shootout
    // coordinator claim point), so a ring closure and the RING role it implies
    // can be up to one tick apart.
    maybeFireChainRoleChange();
}

bool RemoteDeviceCoordinator::hasDeskWriteStarted(SerialIdentifier jack) const {
    return helloByJack[jackIndex(jack)].applicationFrameHandOff.hasStarted(
    ApplicationFrameKind::DESK_TRANSACTION);
}

uint32_t RemoteDeviceCoordinator::getJackSession(SerialIdentifier jack) const {
    const JackHelloLink& link = helloByJack[jackIndex(jack)];
    return link.machine != nullptr && link.machine->isConnectedAndLive() ? link.session.load() : 0;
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
        case HELLO_LINK_CONNECTED: return JackStatus::CONNECTED;
        case HELLO_LINK_CONNECTING: return JackStatus::CONNECTING;
        default: return JackStatus::DISCONNECTED;
    }
}

void RemoteDeviceCoordinator::setChainChangeCallback(std::function<void()> callback) {
    chainChangeCallback = std::move(callback);
}

DeviceType RemoteDeviceCoordinator::getPeerDeviceType(SerialIdentifier jack) const {
    // The kind comes from the peer's context, so it reads UNKNOWN until that
    // exchange completes.
    return helloByJack[jackIndex(jack)].peerDeviceType;
}

const uint8_t* RemoteDeviceCoordinator::getPeerMac(SerialIdentifier jack) const {
    const HelloLinkMachine* machine = helloByJack[jackIndex(jack)].machine;
    // An Idle jack has no peer. It can already hold the MAC that arms next
    // tick's commit to Connecting, and serving that would contradict the same
    // jack reporting DISCONNECTED.
    if (machine == nullptr || machine->currentStateId() == HELLO_LINK_IDLE) {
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
        link.parser.setApplicationFrameHandler(
        [this, jack](const ApplicationFrameHeader& header, const uint8_t* payload) {
            onApplicationFrameReceived(jack, header, payload);
        });
        // exec() runs on the main loop, so the parser is fed single-threaded.
        hw->setByteCallback([this, jack](uint8_t b) {
            helloByJack[jackIndex(jack)].parser.feed(&b, 1);
        });

        HelloLinkContext context(link.liveness);
        context.jack = jack;
        context.nowMs = [] { return RemoteDeviceCoordinator::nowMs(); };
        context.onContextRequest = [this](SerialIdentifier j) {
            // Ahead of this attempt's context send, which the peer needs to reach
            // Connected and re-announce.
            if (j == SerialIdentifier::OUTPUT_JACK) {
                retractReportFor(helloByJack[jackIndex(j)].machine->peer().data());
            }
            initiateContextExchange(j);
        };
        context.onJackChange = [this](SerialIdentifier j, bool connected) {
            // The upstream link reaching Connected is the moment its advertised
            // head becomes adoptable, and the game layer must see the resulting
            // chain state on the connect it is told about — so adopt first.
            if (connected) {
                if (j == SerialIdentifier::INPUT_JACK) adoptUpstreamHead();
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
            if (!connected) return;
            std::atomic<uint32_t>& session = helloByJack[jackIndex(j)].session;
            if (++session == 0) ++session;
            notifyChainChange();
            // After the connect, so a receiver already sees the peer Connected.
            JackHelloLink::HeldApplicationFrame& held =
            helloByJack[jackIndex(j)].heldApplicationFrame;
            if (held.held) {
                // The link now reads Connected, so this hands it straight up.
                onApplicationFrameReceived(j, held.header, held.payload.data());
                held.clear();
            }
        };
        // Every link-death path mounts Idle; the initial mount fires this too, a
        // no-op on zero state.
        context.onLinkDown = [this, jack](SerialIdentifier j, const std::array<uint8_t, 6>& mac) {
            helloByJack[jackIndex(jack)].parser.requestReset();
            // The peer a waiting frame was for is gone. Settled here, where the
            // jack already reads Idle, so its outcome cannot outlive the link
            // and a send from inside the outcome observer is refused.
            JackHelloLink& link = helloByJack[jackIndex(jack)];
            const std::optional<SettledApplicationFrame> settled =
            link.applicationFrameHandOff.drop();
            if (++link.session == 0) ++link.session;
            reportApplicationFrameOutcome(j, settled);
            link.heldApplicationFrame.clear();
            if (MacToUInt64(mac.data()) != 0) {
                const bool wasFdn = getPeerDeviceType(j) == DeviceType::FDN;
                releaseHelloPeer(j, mac.data());
                // Downstream (OUTPUT) departures are this device's to report: it
                // is the only node that sees that HELLO go silent. An FDN was
                // never a chain member, so its departure is nobody's news.
                if (j == SerialIdentifier::OUTPUT_JACK && !wasFdn) {
                    reportDownstreamLoss(mac.data());
                }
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
        context.contextTimeoutMs = CONTEXT_EXCHANGE_TIMEOUT_MS;
        link.machine = new HelloLinkMachine(std::move(context));
        link.machine->initialize(nullptr);  // states ignore Device*; mounts Idle
    }

#ifndef NATIVE_BUILD
    if (!externalConnectivityTask && connectivityTaskHandle == nullptr) {
        xTaskCreate(connectivityTaskEntry, "rdc-hello", kConnectivityTaskStack, this,
                    kConnectivityTaskPriority, &connectivityTaskHandle);
    }
#endif
}

void RemoteDeviceCoordinator::emitHello() {
    HelloPayload hello{};
    memcpy(hello.source, selfMac.data(), 6);
    hello.deviceType = static_cast<uint8_t>(selfDeviceType);
    const uint64_t snapshot = publishedHelloState.load();
    const uint64_t mac48 = snapshot & HEAD_MAC_MASK;
    if (mac48 != 0) unpackMac(mac48, hello.headMac);
    if ((snapshot & CONFIRMED_BIT) != 0) hello.flags |= HELLO_FLAG_CONFIRMED;
    if ((snapshot & RING_CLOSED_BIT) != 0) hello.flags |= HELLO_FLAG_RING_CLOSED;

    const std::array<uint8_t, HELLO_FRAME_LEN> frame = encodeHelloFrame(hello);
    for (SerialIdentifier jack : HELLO_JACKS) {
        HWSerialWrapper* hw = jackWrapper(jack);
        if (hw == nullptr) continue;
        for (uint8_t b : frame)
            hw->print(static_cast<char>(b));
        // This task is the jack's only writer and has just finished its HELLO,
        // so the frame cannot land inside one.
        ApplicationFrameHandOff& handOff = helloByJack[jackIndex(jack)].applicationFrameHandOff;
        size_t length = 0;
        const uint8_t* applicationFrame = handOff.takeForWrite(length, nowMs);
        if (applicationFrame == nullptr) continue;
        for (size_t i = 0; i < length; ++i)
            hw->print(static_cast<char>(applicationFrame[i]));
        handOff.finish();
    }
}

// One application frame per jack per emit pass, after its HELLO: the peer's
// HELLO gap is at most one cadence plus both frames' wire time (8N1, about
// 30 ms at 19200) against the silent-link window.
static_assert(RemoteDeviceCoordinator::HELLO_CADENCE_MS +
              (HELLO_FRAME_LEN + APPLICATION_FRAME_MAX_LEN) * 10 * 1000 / BAUDRATE <
              RemoteDeviceCoordinator::HELLO_SILENT_LINK_MS,
              "an application frame between two HELLO frames must fit the silent-link window");

bool RemoteDeviceCoordinator::sendApplicationFrame(SerialIdentifier jack, ApplicationFrameKind kind,
                                                   const uint8_t* payload, size_t length) {
    if (kind == ApplicationFrameKind::DESK_TRANSACTION &&
        helloByJack[jackIndex(jack)].pendingDeskExit.held)
        return false;
    return offerApplicationFrame(jack, kind, payload, length, nullptr);
}

bool RemoteDeviceCoordinator::sendDeskData(SerialIdentifier jack, const uint8_t* payload,
                                           size_t length, unsigned long deadline) {
    JackHelloLink& link = helloByJack[jackIndex(jack)];
    const uint32_t session = getJackSession(jack);
    if (session == 0) return false;
    const ApplicationFrameHandOff::WriteLease lease{&link.session, &link.liveness, session,
                                                    deadline};
    return offerApplicationFrame(jack, ApplicationFrameKind::DESK_TRANSACTION, payload, length,
                                 &lease);
}

void RemoteDeviceCoordinator::cancelDeskWrite(SerialIdentifier jack) {
    cancelDeskWriteIf(jack, [] { return true; });
}

void RemoteDeviceCoordinator::deferDeskExit(SerialIdentifier jack, const uint8_t* payload,
                                            size_t length) {
    JackHelloLink& link = helloByJack[jackIndex(jack)];
    const uint32_t session = getJackSession(jack);
    if (session == 0 || length > APPLICATION_PAYLOAD_MAX_LEN) return;
    if (link.pendingDeskExit.held && link.deskExitSession == session) return;
    cancelDeskWrite(jack);
    link.deskExitSession = session;
    link.pendingDeskExit.header.length = static_cast<uint8_t>(length);
    memcpy(link.pendingDeskExit.payload.data(), payload, length);
    link.pendingDeskExit.held = true;
}

bool RemoteDeviceCoordinator::offerApplicationFrame(
SerialIdentifier jack, ApplicationFrameKind kind, const uint8_t* payload, size_t length,
const ApplicationFrameHandOff::WriteLease* lease) {
    if (length > APPLICATION_PAYLOAD_MAX_LEN || (payload == nullptr && length > 0)) {
        LOG_E("RDC", "application frame refused: %u bytes", static_cast<unsigned>(length));
        return false;
    }
    JackHelloLink& link = helloByJack[jackIndex(jack)];
    if (link.machine == nullptr || link.machine->currentStateId() != HELLO_LINK_CONNECTED) {
        LOG_E("RDC", "application frame refused: no peer Connected on the jack");
        return false;
    }
    ApplicationFrameHeader header{};
    header.kind = static_cast<uint8_t>(kind);
    memcpy(header.source, selfMac.data(), sizeof(header.source));
    header.length = static_cast<uint8_t>(length);
    if (!link.applicationFrameHandOff.offer(header, payload, lease)) {
        LOG_E("RDC", "application frame refused: the jack's last one is not finished");
        return false;
    }
    return true;
}

void RemoteDeviceCoordinator::onApplicationFrameReceived(SerialIdentifier jack,
                                                         const ApplicationFrameHeader& header,
                                                         const uint8_t* payload) {
    // Only the jack's HELLO peer counts. That drops this device's own frame,
    // echoed as the plug leaves (no peer is ever this device), and a stranger's.
    const uint8_t* peer = getPeerMac(jack);
    if (peer == nullptr || memcmp(header.source, peer, sizeof(header.source)) != 0) {
        LOG_W("RDC", "application frame dropped: not from the jack's HELLO peer");
        return;
    }
    if (header.kind >= APPLICATION_FRAME_KIND_COUNT) {
        LOG_W("RDC", "application frame of unknown kind %u dropped", header.kind);
        return;
    }
    JackHelloLink& link = helloByJack[jackIndex(jack)];
    if (header.kind == static_cast<uint8_t>(ApplicationFrameKind::DESK_TRANSACTION)) {
        if (getJackSession(jack) == 0) return;
        // Deliver desk controls on the parser's stack: a withdrawal can revoke
        // DATA before the next acquisition and an earlier CONFIRM precedes a
        // later replacement HELLO. The receiver only records deferred work.
        reportApplicationFrameOutcome(jack, link.applicationFrameHandOff.takeWritten());
        ApplicationFrameCallback receiver = applicationFrameOwners[header.kind].onFrame;
        if (receiver) receiver(jack, payload, header.length);
        return;
    }
    if (link.machine->currentStateId() == HELLO_LINK_CONNECTED) {
        // Copied before the call: a receiver that removes itself would otherwise
        // destroy the std::function whose operator() frame is still live.
        ApplicationFrameCallback receiver = applicationFrameOwners[header.kind].onFrame;
        if (receiver) receiver(jack, payload, header.length);
        return;
    }
    // The sender connects on our context, which can be before we have its
    // own; hold the frame for the Connected edge rather than lose it.
    JackHelloLink::HeldApplicationFrame& held = link.heldApplicationFrame;
    held.held = true;
    held.header = header;
    memcpy(held.payload.data(), payload, header.length);
}

void RemoteDeviceCoordinator::reportApplicationFrameOutcome(
SerialIdentifier jack, std::optional<SettledApplicationFrame> settled) {
    if (!settled) return;
    ApplicationFrameOutcomeCallback observer =
    applicationFrameOwners[static_cast<size_t>(settled->kind)].onOutcome;
    if (observer) observer(jack, settled->outcome);
}

bool RemoteDeviceCoordinator::setOnApplicationFrame(ApplicationFrameKind kind,
                                                    ApplicationFrameCallback onFrame,
                                                    ApplicationFrameOutcomeCallback onOutcome) {
    ApplicationFrameOwner& owner = applicationFrameOwners[static_cast<size_t>(kind)];
    if ((onFrame || onOutcome) && (owner.onFrame || owner.onOutcome)) {
        LOG_E("RDC", "application frame kind %u refused: already registered",
              static_cast<unsigned>(kind));
        return false;
    }
    owner = ApplicationFrameOwner{std::move(onFrame), std::move(onOutcome)};
    return true;
}

void RemoteDeviceCoordinator::onHelloReceived(SerialIdentifier jack, const HelloPayload& hello) {
    // Reject an all-zero source (open jack) and our own echo before any liveness
    // stamp: the output TX pin can loop back through the TRS contacts, and a
    // self-HELLO must never keep a dead cable "alive" or fake a peer. The RDC owns
    // selfMac, so this guard stays here rather than in the link SM.
    if (MacToUInt64(hello.source) == 0) return;
    if (memcmp(hello.source, selfMac.data(), 6) == 0) return;

    // The machine records the peer MAC and, for a first HELLO on any Idle jack,
    // fires onContextRequest -> initiateContextExchange as it enters Connecting.
    JackHelloLink& link = helloByJack[jackIndex(jack)];
    if (link.machine != nullptr && link.machine->currentStateId() == HELLO_LINK_CONNECTED) {
        bool wasSilent = false;
        cancelDeskWriteIf(jack, [&] {
            const unsigned long receivedAt = nowMs();
            wasSilent = !link.liveness.isLiveAt(receivedAt);
            link.liveness.observe(receivedAt);
            return wasSilent || memcmp(link.machine->peer().data(), hello.source, 6) != 0;
        });
        // Replacement enters Idle and advances the generation there. A late
        // HELLO from the same peer can recover gameplay without that edge.
        if (wasSilent && ++link.session == 0) ++link.session;
    } else {
        link.liveness.observe(nowMs());
    }
    if (link.machine) link.machine->onHelloReceived(hello);

    // INPUT-only so the head's MAC cascades downstream, and on a PDN only: an FDN
    // that took its PDN's head would announce itself into that head's roster.
    if (jack == SerialIdentifier::INPUT_JACK && selfDeviceType == DeviceType::PDN) {
        applyUpstreamHead(hello);
    }
}

void RemoteDeviceCoordinator::initiateContextExchange(SerialIdentifier jack) {
    HelloLinkMachine* machine = helloByJack[jackIndex(jack)].machine;
    if (machine == nullptr) return;
    const uint8_t* mac = machine->peer().data();
    // Apply any context that beat this jack's HELLO and was cached while it was still
    // Idle. Runs for every jack entering Connecting, before the send-collapse below,
    // so the second jack of a 2-node ring still gets the cached context.
    drainBufferedContext(jack, mac);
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
        ctx.fdn.registrationTurn = registrationTurnProvider && registrationTurnProvider(mac)
                                   ? RegistrationTurn::OPEN
                                   : RegistrationTurn::CLOSED;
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
        if (link.machine == nullptr || link.machine->currentStateId() != HELLO_LINK_CONNECTED)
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
    // Every jack sends its own context on connecting, so receiving the peer's just
    // completes our matching jack(s); no reply in the normal exchange. Cache it keyed by MAC AND
    // apply it now: caching (not only applying) covers a jack that reaches CONNECTING
    // AFTER this arrives. That happens two ways — a context beats its own HELLO
    // (ESP-NOW vs serial) so no jack is CONNECTING yet, and in a 2-node ring the two
    // jacks facing this peer enter CONNECTING one tick apart (sync() drives them in
    // order), so the later jack must still find the context. The TTL clears the cache.
    // A peer cannot change kind while its link stays up; chain role reads the
    // kind, and this frame arrives over unauthenticated ESP-NOW.
    for (SerialIdentifier jack : HELLO_JACKS) {
        const JackHelloLink& link = helloByJack[jackIndex(jack)];
        if (link.machine == nullptr || link.peerDeviceType == DeviceType::UNKNOWN) continue;
        if (memcmp(link.machine->peer().data(), fromMac, 6) != 0) continue;
        if (link.peerDeviceType != peerType) {
            LOG_W("RDC", "ignoring a context of another device kind for a live jack");
            return;
        }
    }
    bufferContext(fromMac, peerType, chainRole, peerUserId, profile, len);
    applyContextToJacks(fromMac, peerType, chainRole, peerUserId, profile, len);
}

void RemoteDeviceCoordinator::applyContextToJacks(const uint8_t* fromMac, DeviceType peerType,
                                                  uint8_t chainRole, uint16_t peerUserId,
                                                  const uint8_t* profile, size_t len) {
    bool appliedToConnectingJack = false;
    JackHelloLink* firstConnectedLink = nullptr;
    for (SerialIdentifier jack : HELLO_JACKS) {
        JackHelloLink& link = helloByJack[jackIndex(jack)];
        if (link.machine == nullptr) continue;
        if (memcmp(link.machine->peer().data(), fromMac, 6) != 0) continue;
        const int state = link.machine->currentStateId();
        if (state == HELLO_LINK_CONNECTING) {
            completeJackContext(jack, peerType, chainRole, peerUserId, profile, len);
            appliedToConnectingJack = true;
        } else if (state == HELLO_LINK_CONNECTED) {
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
    JackContextCallback jackHandler = jackContextCallback;
    for (SerialIdentifier jack : HELLO_JACKS) {
        JackHelloLink& link = helloByJack[jackIndex(jack)];
        if (link.machine == nullptr || link.machine->currentStateId() != HELLO_LINK_CONNECTED)
            continue;
        if (memcmp(link.machine->peer().data(), fromMac, 6) != 0) continue;
        if (resend) link.contextResendThrottleTimer.setTimer(CONTEXT_EXCHANGE_TIMEOUT_MS);
        if (handler) handler(jack, peerType, profile, len);
        if (jackHandler) jackHandler(jack);
    }
}

void RemoteDeviceCoordinator::recordJackContext(SerialIdentifier jack, DeviceType peerType,
                                                uint8_t chainRole, uint16_t peerUserId,
                                                const uint8_t* profile, size_t len) {
    JackHelloLink& link = helloByJack[jackIndex(jack)];
    // The kind comes from the channel that decoded this context, not the HELLO
    // deviceType byte: the two are independently spoofable, and a consumer reading
    // peerDeviceType to decide how to cast the profile bytes needs the kind that
    // produced them.
    link.peerDeviceType = peerType;
    link.peerChainRole = chainRole;
    // The bound is belt-and-braces: ReliableChannel rejects any frame whose length
    // is not exactly sizeof(P), so both callers pass a compile-time size that fits.
    link.peerProfileLen = std::min(len, link.peerProfile.size());
    memcpy(link.peerProfile.data(), profile, link.peerProfileLen);
    link.peerUserId = peerUserId;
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
        if (e.valid && memcmp(e.mac.data(), fromMac, 6) == 0) {  // latest for a MAC wins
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

void RemoteDeviceCoordinator::drainBufferedContext(SerialIdentifier jack, const uint8_t* mac) {
    const unsigned long now = nowMs();
    for (BufferedContext& e : contextBuffer) {
        if (!e.valid) continue;
        if (e.isExpiredAt(now)) {
            e.valid = false;  // expired before its jack ever connected (stale/attacker)
            continue;
        }
        if (memcmp(e.mac.data(), mac, 6) != 0) continue;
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
    helloByJack[jackIndex(jack)].peerDeviceType = DeviceType::UNKNOWN;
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
        case HELLO_LINK_CONNECTED:  return HelloLinkState::CONNECTED;
        case HELLO_LINK_CONNECTING: return HelloLinkState::CONNECTING;
        default:                    return HelloLinkState::IDLE;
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
    if (chainHeadConfirmed) snapshot |= CONFIRMED_BIT;
    if (isInRing()) snapshot |= RING_CLOSED_BIT;
    publishedHelloState.store(snapshot);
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
    upstreamRingClosed = (hello.flags & HELLO_FLAG_RING_CLOSED) != 0;

    // The upstream peer's effective head: its advertised headMac if it has one,
    // else its own MAC (meaning the peer is itself the head). Inheritance is not
    // an election — the head's MAC flows down the chain unchallenged; MACs are
    // compared only to break the latched-head conflict below.
    const uint8_t* peerEffectiveHead =
        MacToUInt64(hello.headMac) != 0 ? hello.headMac : hello.source;

    const bool peerHeadIsSelf =
        memcmp(peerEffectiveHead, selfMac.data(), 6) == 0;

    // A latched ring hears its own seeded head return on INPUT every cycle; that
    // return IS the evidence the ring still closes through us, so stamp it.
    if (ringLatched && peerHeadIsSelf) lastSelfHeadReturnMs = nowMs();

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
        // Seed the evidence stamp at closure so a break immediately after still
        // has a valid baseline to time out from.
        lastSelfHeadReturnMs = nowMs();
        // Our own MAC came back, so we ARE the head: drop any head adopted while the
        // ring was forming, or we would sit in RING advertising a stale foreign head.
        const std::array<uint8_t, 6> formingHead = chainHeadMac;
        chainHeadMac.fill(0);
        chainHeadConfirmed = false;
        // Becoming our own head voids the pending report, or adoptUpstreamHead's
        // successor-chase would ship it to an unrelated new head and prune a live member.
        clearPendingReport();
        cancelHeadRosterTraffic(formingHead.data());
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
    // reach and hand this device's roster to a peer that cannot answer.
    if (!isChainLink(SerialIdentifier::INPUT_JACK)) return;
    if (MacToUInt64(upstreamAdvertisedHead.data()) == 0) return;
    if (memcmp(chainHeadMac.data(), upstreamAdvertisedHead.data(), 6) == 0) return;
    const uint8_t* headMac = upstreamAdvertisedHead.data();

    // Announce, report and transfer are all addressed to the head as head, so
    // they die with the role rather than following the device.
    cancelHeadRosterTraffic(chainHeadMac.data());
    // Adopt the upstream head, dropping to confirmed=0 until re-confirmed under
    // it. The new head then propagates in our own HELLO.
    memcpy(chainHeadMac.data(), headMac, 6);
    chainHeadConfirmed = false;
    // A demoted head hands its roster to the successor; for a plain child
    // the roster is empty and this no-ops. Then announce under the new head so
    // confirmed can rise again.
    transferRosterTo(headMac);
    maybeAnnounceToHead();
    // cancelHeadRosterTraffic above cancelled the report channel to the old head, and
    // nothing else re-triggers a report (the announce path re-announces, the
    // report path has no equivalent), so an undelivered report must chase the
    // successor head or its member stays a phantom in that roster.
    if (MacToUInt64(pendingReportMac.data()) != 0) {
        sendDisconnectReport(headMac, pendingReportMac.data());
    }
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
        const std::array<uint8_t, 6> lostHead = chainHeadMac;
        chainHeadMac.fill(0);
        chainHeadConfirmed = false;
        // The departed peer's claim dies with it, or the next upstream to reach
        // Connected would be adopted as whatever this one last advertised.
        upstreamAdvertisedHead.fill(0);
        upstreamRingClosed = false;
        // Becoming our own head voids the pending report, or adoptUpstreamHead's
        // successor-chase would ship it to an unrelated new head and prune a live member.
        clearPendingReport();
        cancelHeadRosterTraffic(lostHead.data());
    }
    publishHelloState();
}

void RemoteDeviceCoordinator::cancelHeadRosterTraffic(const uint8_t* headMac) {
    if (MacToUInt64(headMac) == 0) return;
    if (connectionAnnounceChannel != nullptr) connectionAnnounceChannel->cancel(headMac);
    if (disconnectReportChannel != nullptr) disconnectReportChannel->cancel(headMac);
    if (headTransferChannel != nullptr) headTransferChannel->cancel(headMac);
}

void RemoteDeviceCoordinator::maybeFireChainRoleChange() {
    const ChainRole role = getChainRole();
    if (role == lastChainRole) return;
    lastChainRole = role;
    // Copied before the call; see the ring-closed dispatch for why.
    ChainRoleChangeCallback roleChange = chainRoleChangeCallback;
    if (roleChange) roleChange(role);
}

// ---- Head roster ----

bool RemoteDeviceCoordinator::isRosterAuthority() const {
    // Only the device currently heading a chain (or a latched ring, its own
    // head) may edit a roster. Gating on role rather than "no head held"
    // matters for STANDALONE: an ex-head holds no head after its
    // chain dies, and late Resender retries from members would otherwise seed
    // phantom entries that resurface the next time it heads a chain.
    const ChainRole role = getChainRole();
    return role == ChainRole::HEAD || role == ChainRole::RING;
}

std::vector<std::array<uint8_t, 6>> RemoteDeviceCoordinator::getChainMembers() const {
    // A RING device is its own head, so it serves its roster like a HEAD does.
    if (!isRosterAuthority()) return {};
    std::vector<std::array<uint8_t, 6>> members;
    members.reserve(chainRoster.size());
    for (const auto& entry : chainRoster)
        members.push_back(entry.first);
    return members;
}

void RemoteDeviceCoordinator::maybeAnnounceToHead() {
    if (connectionAnnounceChannel == nullptr) return;
    // No upstream head held: this device IS its chain's head (or standalone, or a
    // latched ring, which stores no head). Nothing to announce, no self-sends.
    if (MacToUInt64(chainHeadMac.data()) == 0) return;
    // The announce names the upstream neighbour, which is known because a head is
    // only ever held while that link is Connected (adoptUpstreamHead).
    const HelloLinkMachine* upstream =
        helloByJack[jackIndex(SerialIdentifier::INPUT_JACK)].machine;
    if (upstream == nullptr) return;
    ConnectionAnnouncePayload announce{};
    memcpy(announce.upstreamMac, upstream->peer().data(), 6);
    pendingAnnounceSeqId = connectionAnnounceChannel->sendReliable(chainHeadMac.data(), announce);
}

void RemoteDeviceCoordinator::reportDownstreamLoss(const uint8_t* lostMac) {
    if (MacToUInt64(chainHeadMac.data()) == 0) {
        // This device is the head (incl. a latched ring) and its only OUTPUT
        // link died, so the entire chain below is unreachable — not just
        // lostMac's subtree. A full clear also flushes any entry whose recorded
        // upstream path had gone gappy and a subtree walk would miss.
        if (!chainRoster.empty()) {
            chainRoster.clear();
            if (membershipChangeCallback) membershipChangeCallback();
        }
        return;
    }
    // Losing the cable to our own head (a ring's closing link) strands nobody:
    // every member is still chained beneath the head. Suppressing the
    // head-naming report here is the outer of two guards — it avoids dead
    // traffic; the head's own self-report reject is the trust boundary.
    if (memcmp(chainHeadMac.data(), lostMac, 6) == 0) return;
    sendDisconnectReport(chainHeadMac.data(), lostMac);
}

void RemoteDeviceCoordinator::sendDisconnectReport(const uint8_t* headMac,
                                                   const uint8_t* lostMac) {
    if (disconnectReportChannel == nullptr) return;
    DisconnectReportPayload report{};
    memcpy(report.disconnectedMac, lostMac, 6);
    pendingReportSeqId = disconnectReportChannel->sendReliable(headMac, report);
    // memmove, not memcpy: the successor-chase re-send passes pendingReportMac
    // back in as lostMac, so source and destination alias on that path.
    memmove(pendingReportMac.data(), lostMac, 6);
}

void RemoteDeviceCoordinator::retractReportFor(const uint8_t* returnedMac) {
    if (disconnectReportChannel == nullptr) return;
    // By what each frame names, not by the newest-report slot: a later report
    // overwrites that slot while this peer's own report is still retrying.
    disconnectReportChannel->cancelMatching([returnedMac](const DisconnectReportPayload& report) {
        return memcmp(report.disconnectedMac, returnedMac, 6) == 0;
    });
    if (memcmp(pendingReportMac.data(), returnedMac, 6) == 0) clearPendingReport();
}

void RemoteDeviceCoordinator::clearPendingReport() {
    pendingReportMac.fill(0);
    pendingReportSeqId = 0;
}

void RemoteDeviceCoordinator::removeChainMemberSubtree(const uint8_t* mac) {
    // Everything downstream of the departed MAC is unreachable too. Forks are
    // impossible by construction (transfers skip a member whose upstream slot is
    // already held via isUpstreamHeldByOther, announces evict stale claimants),
    // so this walk is a list traversal that finds at
    // most one child per step by scanning — no reverse index kept. Tolerating
    // multiple children anyway is cheap defense. `gone` doubles as the frontier.
    std::vector<std::array<uint8_t, 6>> gone;
    gone.emplace_back();
    memcpy(gone.back().data(), mac, 6);
    bool changed = chainRoster.erase(gone.back()) > 0;
    for (size_t i = 0; i < gone.size(); ++i) {
        for (auto it = chainRoster.begin(); it != chainRoster.end();) {
            if (it->second == gone[i]) {
                gone.push_back(it->first);
                it = chainRoster.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
    }
    if (changed && membershipChangeCallback) membershipChangeCallback();
}

void RemoteDeviceCoordinator::transferRosterTo(const uint8_t* newHeadMac) {
    if (chainRoster.empty() || headTransferChannel == nullptr) return;
    HeadTransferPayload transfer{};
    for (const auto& entry : chainRoster) {
        // Both insert paths cap at MAX_CHAIN_MEMBERS; this bounds the payload
        // array regardless.
        if (transfer.memberCount >= MAX_CHAIN_MEMBERS) break;
        memcpy(transfer.memberMacs[transfer.memberCount], entry.first.data(), 6);
        memcpy(transfer.upstreamMacs[transfer.memberCount], entry.second.data(), 6);
        transfer.memberCount++;
    }
    headTransferChannel->sendReliable(newHeadMac, transfer);
    chainRoster.clear();
    if (membershipChangeCallback) membershipChangeCallback();
}

void RemoteDeviceCoordinator::onConnectionAnnounce(const uint8_t* fromMac,
                                                   const ConnectionAnnouncePayload& announce) {
    // Only the roster authority accepts announces; a stale one reaching a
    // demoted head is dropped, and the member re-announces once the new head
    // propagates via HELLO. An announce racing this head's own OUTPUT
    // Connected commit is dropped too — the same accepted residual class as a
    // lost radio frame, healed by the member's next head change or replug.
    if (!isRosterAuthority()) return;
    std::array<uint8_t, 6> member;
    std::array<uint8_t, 6> upstream;
    memcpy(member.data(), fromMac, 6);
    memcpy(upstream.data(), announce.upstreamMac, 6);
    const bool isNew = chainRoster.count(member) == 0;
    if (!isNew && chainRoster[member] == upstream) return;  // resend duplicate
    // Evict before the capacity check: a new member claiming an upstream a stale
    // claimant still occupies would otherwise be dropped at a full roster even
    // though eviction frees the slot. Re-read size after the eviction.
    evictStaleUpstreamClaimant(member, upstream);
    if (isNew && chainRoster.size() >= MAX_CHAIN_MEMBERS) {
        // The member cannot be told: its announce already drew SEND_SUCCESS, so
        // its HELLO confirmed bit reads 1 while it is absent from this roster
        // (see MAX_CHAIN_MEMBERS). Loud because the cap sits past any real chain
        // — reaching it means the roster is being fed by something else.
        LOG_E("RDC", "chain roster full (%u); dropping announce from %s, which "
                     "will still read as confirmed",
              MAX_CHAIN_MEMBERS, MacToString(fromMac));
        return;
    }
    chainRoster[member] = upstream;
    if (membershipChangeCallback) membershipChangeCallback();
}

void RemoteDeviceCoordinator::evictStaleUpstreamClaimant(
    const std::array<uint8_t, 6>& member, const std::array<uint8_t, 6>& upstream) {
    // Hardware invariant: one OUTPUT jack means one downstream, so at most one
    // member can hang off any upstream. A fresh announce claiming an upstream
    // some OTHER member already recorded proves the old claimant unplugged
    // (its departure report may still be in flight); drop it and its subtree.
    // Only announces evict — a head-transfer snapshot is older than any
    // announce and must not displace one.
    for (const auto& entry : chainRoster) {
        // entry.first == member guards self-eviction (wiping our own subtree);
        // the caller's duplicate check makes it unreachable today, kept so the
        // helper stays correct independent of caller ordering.
        if (entry.second != upstream || entry.first == member) continue;
        removeChainMemberSubtree(entry.first.data());
        return;
    }
}

bool RemoteDeviceCoordinator::isUpstreamHeldByOther(
    const std::array<uint8_t, 6>& upstream, const std::array<uint8_t, 6>& member) const {
    for (const auto& entry : chainRoster) {
        if (entry.second == upstream && entry.first != member) return true;
    }
    return false;
}

void RemoteDeviceCoordinator::onDisconnectReport(const uint8_t* fromMac,
                                                 const DisconnectReportPayload& report) {
    // Trust boundary: no report may name this device. A member that lost the
    // link to its own head sends nothing, so a self-referential report is
    // bogus — and honoring it would erase the whole roster via the subtree walk.
    if (memcmp(report.disconnectedMac, selfMac.data(), 6) == 0) {
        LOG_W("RDC", "dropping self-referential disconnect report");
        return;
    }
    if (!isRosterAuthority()) {
        // Head propagation is hop-by-hop, so a just-demoted head can still be
        // addressed under the old regime; forward the edit to the head now
        // held rather than dropping it.
        // Never forward a report back to the device it arrived from: during a
        // head transient two mutually-stale non-authorities can each hold the
        // other as head and bounce the report between them, and with
        // KEEP_DISTINCT every hop would pile up a fresh pending retry entry.
        if (MacToUInt64(chainHeadMac.data()) == 0 || memcmp(chainHeadMac.data(), fromMac, 6) == 0) {
            return;
        }
        sendDisconnectReport(chainHeadMac.data(), report.disconnectedMac);
        return;
    }
    removeChainMemberSubtree(report.disconnectedMac);
}

void RemoteDeviceCoordinator::onHeadTransfer(const uint8_t* /*fromMac*/,
                                             const HeadTransferPayload& transfer) {
    if (!isRosterAuthority()) return;
    if (transfer.memberCount > MAX_CHAIN_MEMBERS) {
        // Every sender caps at MAX_CHAIN_MEMBERS, so an oversized count means a
        // corrupt frame; the clamp bounds the array walk either way.
        LOG_W("RDC", "head transfer memberCount %u exceeds cap %u; clamping",
              (unsigned)transfer.memberCount, (unsigned)MAX_CHAIN_MEMBERS);
    }
    const uint8_t count =
        transfer.memberCount <= MAX_CHAIN_MEMBERS ? transfer.memberCount : MAX_CHAIN_MEMBERS;
    // Each pair carries the member's true recorded upstream, so the transferred
    // chain keeps its order and a mid-chain departure prunes exactly its tail.
    // A transfer snapshot is older than any announce, so it never displaces one:
    // it is skipped when the member already exists, or when its upstream slot is
    // already claimed by another member (a fresher announce that reached us
    // first). That skip, paired with the announce-side eviction, keeps the
    // one-downstream invariant true so a stale post-replug snapshot cannot fork.
    bool changed = false;
    for (uint8_t i = 0; i < count; ++i) {
        std::array<uint8_t, 6> member;
        std::array<uint8_t, 6> upstream;
        memcpy(member.data(), transfer.memberMacs[i], 6);
        memcpy(upstream.data(), transfer.upstreamMacs[i], 6);
        if (memcmp(member.data(), selfMac.data(), 6) == 0) continue;  // never roster self
        if (chainRoster.count(member) != 0) continue;
        if (isUpstreamHeldByOther(upstream, member)) continue;
        // Unlike the announce path this drop is self-healing: the head change that
        // triggered the transfer clears each member's confirmed bit and makes it
        // re-announce, so a member cut here comes back under its own announce.
        if (chainRoster.size() >= MAX_CHAIN_MEMBERS) break;
        chainRoster[member] = upstream;
        changed = true;
    }
    if (changed && membershipChangeCallback) membershipChangeCallback();
}
