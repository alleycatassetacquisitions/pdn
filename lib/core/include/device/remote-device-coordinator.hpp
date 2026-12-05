#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <vector>
#include "device/serial-manager.hpp"
#include "device/serial-frame-parser.hpp"
#include "device/application-frame-hand-off.hpp"
#include "utils/simple-timer.hpp"
#include "device/wireless-manager.hpp"
#include "wireless/reliable-transport.hpp"
#include "device/device-type.hpp"

#ifndef NATIVE_BUILD
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

class Device;
class HelloLinkMachine;
class RDCHelloTests;  // drives the context exchange via the owned transport in tests

enum class JackStatus {
    DISCONNECTED = 0,  // No HELLO peer on the jack.
    CONNECTING = 1,    // A HELLO peer is present, its context exchange unfinished.
    CONNECTED = 2,     // Jack is connected to a peer.
};

// This device's position in the physical chain, derived from jack state:
// head has no in-peer, a child has one, RING is the head of a chain whose ends
// met. RING is deliberately head-only — it is the roster/coordinator authority.
// Ring MEMBERSHIP, which every device on the ring shares, is isInRing().
// Device-level (not per-jack): whether a connection makes this device a head
// or child is a chain concern surfaced here, never a JackStatus.
enum class ChainRole {
    STANDALONE = 0,
    HEAD = 1,
    CHILD = 2,
    RING = 3,
};

class RemoteDeviceCoordinator {
    // Reaches the owned transport to inject SEND_SUCCESS / inbound contexts without
    // a radio; the transport stays out of the public API.
    friend class RDCHelloTests;

public:
    /** Fires on a per-jack connect (true) / disconnect (false) transition. */
    using JackChangeCallback = std::function<void(SerialIdentifier jack, bool connected)>;
    /** Fires when this device's ChainRole changes. */
    using ChainRoleChangeCallback = std::function<void(ChainRole role)>;
    /**
     * Fires when the chain member roster changes; read the new roster via
     * getChainMembers(). Only a head holds a roster, but the last firing comes
     * as one hands its roster to a successor, so a handler may already read a
     * role that is no longer HEAD.
     */
    using MembershipChangeCallback = std::function<void()>;
    /**
     * Head-only: fires when the ring fully closes. This is the shootout
     * coordinator claim point.
     */
    using RingClosedCallback = std::function<void()>;

    /** Inert until initialize(). */
    RemoteDeviceCoordinator();
    /** Stops the emit task, unhooks the jacks and frees the link machines. */
    ~RemoteDeviceCoordinator();

    /**
     * Claims the RDC packet channels, then brings HELLO connectivity up on
     * every jack the SerialManager reports. Call once, before sync().
     */
    void initialize(WirelessManager* radio, SerialManager* serial, Device* device);

    /**
     * Must be called every loop tick (from PDN::loop). Pumps the reliable
     * transport and drives each jack's HELLO link machine.
     */
    void sync(Device* PDN);

    /**
     * Connection state of one jack (device-level chain facts live in
     * getChainRole(), not here).
     */
    virtual JackStatus getJackStatus(SerialIdentifier jack);
    /** No peer id known: an FDN peer, an unregistered player, or no peer at all. */
    static constexpr uint16_t PEER_USER_ID_NONE = 0xFFFF;

    /**
     * Returns a pointer to the jack's direct peer MAC address, or nullptr when the
     * jack tracks no peer. Known from the first HELLO, so it is served from
     * CONNECTING onward, not only once CONNECTED.
     */
    virtual const uint8_t* getPeerMac(SerialIdentifier jack) const;

    /** Local generation of this Connected jack, or zero when it has no live session. */
    uint32_t getJackSession(SerialIdentifier jack) const;

    /** The direct peer's hardware kind (PDN/FDN) for the given jack. */
    virtual DeviceType getPeerDeviceType(SerialIdentifier jack) const;

    /**
     * The direct peer's 4-digit player id for the given jack, lifted from the
     * PlayerProfile its context exchange delivered; PEER_USER_ID_NONE until then.
     * Gated on getPeerMac so the two never disagree about the jack having a peer.
     */
    virtual uint16_t getPeerUserId(SerialIdentifier jack) const {
        if (getPeerMac(jack) == nullptr) return PEER_USER_ID_NONE;
        return helloByJack[jackIndex(jack)].peerUserId;
    }

    /** Returns true iff `mac` matches the direct peer on either jack. */
    virtual bool isDirectPeer(const uint8_t* mac) const;

    // ---- Chain-level surface ----

    /** This device's chain role, derived from its PDN-to-PDN jack links plus the ring latch. */
    virtual ChainRole getChainRole() const;

    /**
     * The chain head's MAC, or nullptr when this device is the head or
     * standalone. Also nullptr for a CHILD during re-convergence: after an
     * OUTPUT-side ring break the latch clears while INPUT stays connected, and
     * no replacement head has propagated yet.
     */
    virtual const uint8_t* getHeadMac() const;

    /** Head-only chain member roster; empty for a child or standalone device. */
    virtual std::vector<std::array<uint8_t, 6>> getChainMembers() const;

    /**
     * True on EVERY device sitting on a closed ring, not just the one that
     * detected the closure. The detecting device latches locally; the rest
     * learn it from the HELLO ring flag relayed down the chain.
     */
    virtual bool isInRing() const;

    /**
     * Registers the per-jack connect/disconnect observer. The connect fires
     * after the chain state it implies is in place; the disconnect fires BEFORE
     * chain-state teardown, so handlers must not read chain state there —
     * consistent chain facts arrive via setOnChainRoleChange.
     */
    void setOnJackChange(JackChangeCallback callback) {
        jackChangeCallback = std::move(callback);
    }

    // ---- Per-jack HELLO connectivity ----
    // HELLO carries discovery, liveness and hop-by-hop chain context; the only
    // other jack traffic is the application frame. Each jack runs an
    // independent link SM fed by the real exec()-driven RX byte pump.

    // The jacks that can carry a HELLO link, in the order sync() drives them.
    static constexpr std::array<SerialIdentifier, 3> HELLO_JACKS = {
        SerialIdentifier::OUTPUT_JACK,
        SerialIdentifier::INPUT_JACK,
        SerialIdentifier::INPUT_JACK_SECONDARY,
    };

    static constexpr unsigned long HELLO_CADENCE_MS = 20;
    static constexpr unsigned long HELLO_SILENT_LINK_MS = 100;
    // A link stuck mid-context-exchange past this falls back to IDLE.
    static constexpr unsigned long CONTEXT_EXCHANGE_TIMEOUT_MS = 500;
    // A ring latch is evidence-based: it survives a higher-MAC head claim only
    // while this device's own MAC keeps returning on INPUT within this window, so
    // it has to outlast a replacement claim's walk round the ring. Hand-set at 25
    // HELLO cadences, not derived: a hop also costs the receiving device's
    // exec()-to-parse gap, which nothing caps, so this is slack rather than
    // arithmetic and not a bound on any particular chain length. Deliberately not
    // sized off MAX_CHAIN_MEMBERS, a roster-array cap set past any real chain.
    static constexpr unsigned long RING_EVIDENCE_TIMEOUT_MS = 500;

    enum class HelloLinkState { IDLE,
                                CONNECTING,
                                CONNECTED };

    // Sized to the larger of the two context profiles so a stored profile is never
    // truncated; both are packed wire structs, so sizeof is the wire length.
    static constexpr size_t MAX_PEER_PROFILE_BYTES =
        std::max(sizeof(PlayerProfile), sizeof(FdnProfile));

    /**
     * Hands a received peer context to the game layer opaquely: the jack it
     * arrived on, the peer's device kind, and the raw profile bytes
     * (PlayerProfile for PDN, FdnProfile for FDN).
     */
    using ContextReceivedCallback =
        std::function<void(SerialIdentifier jack, DeviceType peerType,
                           const uint8_t* profile, size_t len)>;
    /** Registers the opaque peer-context consumer. */
    void setOnContextReceived(ContextReceivedCallback callback) {
        contextReceivedCallback = std::move(callback);
    }

    /** Told the jack whose Connected peer sent a fresh context. */
    using JackContextCallback = std::function<void(SerialIdentifier jack)>;

    /**
     * One slot, held by the mounted ConnectState: told each time the peer already Connected on a
     * jack sends a fresh context (its first context comes with the connect edge instead).
     */
    void setOnJackContext(JackContextCallback callback) {
        jackContextCallback = std::move(callback);
    }

    /**
     * Yields this device's outgoing player profile, forwarded verbatim in the
     * context this device sends. Opaque to RDC.
     */
    using SelfProfileProvider = std::function<PlayerProfile()>;

    /**
     * Registers the outgoing-profile source. A provider rather than a stored
     * copy because the id, name, faction and role each settle at a different
     * point in registration: reading at send time keeps a context honest
     * without every one of those setters having to re-push here.
     */
    void setSelfProfileProvider(SelfProfileProvider provider) {
        selfProfileProvider = std::move(provider);
    }

    /**
     * Answers, on an FDN, whether the registration turn is with the PDN whose
     * radio MAC is `peerMac`. Read at send time, as the self profile is.
     */
    using RegistrationTurnProvider = std::function<bool(const uint8_t* peerMac)>;

    /**
     * Registers the registration-turn source an FDN's contexts carry; null
     * removes it, and with none every context says the turn is closed. An FDN
     * context whose send is abandoned while its peer stays Connected is sent
     * again, so a PDN never keeps a turn the FDN has moved on from.
     */
    void setRegistrationTurnProvider(RegistrationTurnProvider provider) {
        registrationTurnProvider = std::move(provider);
    }

    /**
     * Queues a fresh context to the peer on every Connected jack. The exchange
     * is otherwise once-per-connect, so a profile field a peer acts on (the
     * hunter/bounty role, an FDN's registration turn) changing on an
     * already-open link has to push itself or the peer keeps acting on the
     * stale value until the next replug.
     */
    void resendContext();

    /**
     * The peer's own ChainRole as of the context it sent on `jack`, recorded but
     * not acted on here. 0 before any context arrives, which is also STANDALONE:
     * a peer whose only link is the one still connecting reports exactly that.
     */
    uint8_t getPeerChainRole(SerialIdentifier jack) const {
        return helloByJack[jackIndex(jack)].peerChainRole;
    }

    /**
     * The peer's opaque profile bytes on `jack`, or nullptr before its context
     * arrives. PlayerProfile for a PDN peer, FdnProfile for an FDN one; which it
     * is given by getPeerDeviceType. The bytes are held per jack so a state mounting later still
     * gets the peer's identity instead of only whoever was mounted at the time.
     */
    virtual const uint8_t* getPeerProfile(SerialIdentifier jack, size_t& length) const {
        const JackHelloLink& link = helloByJack[jackIndex(jack)];
        length = link.peerProfileLen;
        return link.peerProfileLen == 0 ? nullptr : link.peerProfile.data();
    }

    /**
     * Copies the PlayerProfile the PDN peer on `jack` sent. False, leaving
     * `profile` as it was, while the jack holds no PDN profile.
     */
    bool getPeerPlayerProfile(SerialIdentifier jack, PlayerProfile& profile) const {
        size_t length = 0;
        const uint8_t* bytes = getPeerProfile(jack, length);
        if (getPeerDeviceType(jack) != DeviceType::PDN || bytes == nullptr ||
            length < sizeof(PlayerProfile)) {
            return false;
        }
        memcpy(&profile, bytes, sizeof(profile));
        return true;
    }

    /** True while a context send to `mac` is still awaiting its SEND_SUCCESS. */
    bool isContextSendPending(const uint8_t* mac) const;

    // ---- Application frame ----
    // The one frame a jack carries besides HELLO: a kind and up to
    // APPLICATION_PAYLOAD_MAX_LEN bytes for the peer on that jack, for bytes
    // that must not cross the radio. RDC routes it by kind with the jack and
    // never reads the payload.

    /** One received frame of the registered kind; `payload` is valid for the call. */
    using ApplicationFrameCallback =
    std::function<void(SerialIdentifier jack, const uint8_t* payload, size_t length)>;

    /** How one frame of the registered kind this device sent ended, and on which jack. */
    using ApplicationFrameOutcomeCallback =
    std::function<void(SerialIdentifier jack, ApplicationFrameOutcome outcome)>;

    /**
     * Registers the one owner of `kind`: its receiver, its outcome observer,
     * either may be null. Both null removes it. False, with a LOG_E and the
     * owner kept, when `kind` already has one. Receivers get, on the main
     * loop, only frames whose source is the jack's HELLO peer (never this
     * device's own echo), and only once that peer is Connected: a frame from
     * a peer still Connecting is held, latest wins, until it connects, and
     * wiped if it leaves first. Each accepted send is reported once: WRITTEN
     * at the sync() after every byte went to the UART (nothing confirms the
     * peer parsed it), or DROPPED at link-down for a frame not yet begun;
     * every outcome is out before another peer can be Connected on the jack.
     */
    bool setOnApplicationFrame(ApplicationFrameKind kind, ApplicationFrameCallback onFrame,
                               ApplicationFrameOutcomeCallback onOutcome = nullptr);

    /**
     * Queues one frame of `kind` carrying `length` bytes of `payload` for the
     * peer Connected on `jack`, written whole straight after that jack's next
     * HELLO. Main loop only. False, with a LOG_E, when `length` exceeds
     * APPLICATION_PAYLOAD_MAX_LEN or `payload` is null with a length, no peer
     * is Connected on `jack`, or the jack's last frame has no outcome reported
     * yet. The coordinator's copy is wiped once written or dropped.
     */
    virtual bool sendApplicationFrame(SerialIdentifier jack, ApplicationFrameKind kind,
                                      const uint8_t* payload, size_t length);

    /** Queues desk DATA with a lease the UART writer rechecks at acquisition. */
    bool sendDeskData(SerialIdentifier jack, const uint8_t* payload, size_t length,
                      unsigned long deadline);
    /** Revokes the current desk's unwritten queued frame without touching other kinds. */
    void cancelDeskWrite(SerialIdentifier jack);
    /** Evaluates a local, nonblocking withdrawal predicate under the writer's ownership lock. */
    template <typename Predicate>
    void cancelDeskWriteIf(SerialIdentifier jack, Predicate shouldRevoke) {
        reportApplicationFrameOutcome(
        jack, helloByJack[jackIndex(jack)].applicationFrameHandOff.dropIfKind(
              ApplicationFrameKind::DESK_TRANSACTION, shouldRevoke));
    }
    /** Whether the UART writer has acquired the queued desk frame. */
    bool hasDeskWriteStarted(SerialIdentifier jack) const;
    /** Revokes the unwritten opt-in and queues its withdrawal behind anything already writing. */
    void deferDeskExit(SerialIdentifier jack, const uint8_t* payload, size_t length);

    /**
     * Native/test hook: suppress the FreeRTOS emit-task spawn so the caller
     * drives emitHello() and the per-jack link machines (via sync()) on one thread.
     */
    void setExternalConnectivityTask(bool external) { externalConnectivityTask = external; }

    /**
     * Emits one HELLO frame on every jack from the published atomic snapshot,
     * each followed by the application frame queued for that jack, if any;
     * touches no other main-loop state and fires no callback.
     */
    void emitHello();

#ifndef NATIVE_BUILD
    /**
     * FreeRTOS task body: emit at HELLO_CADENCE_MS until the destructor requests
     * a stop, then self-delete. A member so it can read the stop flags directly.
     */
    void connectivityTaskBody();
#endif

    /**
     * Driven by a completed context exchange: CONNECTING->CONNECTED, whose mount
     * fires the jack-connect observer.
     */
    void onContextExchangeComplete(SerialIdentifier jack);

    /** This jack's HELLO link state (observability / tests). */
    HelloLinkState getHelloLinkState(SerialIdentifier jack) const;

    /** Registers the chain-role transition observer. */
    void setOnChainRoleChange(ChainRoleChangeCallback callback) {
        chainRoleChangeCallback = std::move(callback);
    }

    /** Registers the head-only roster observer. */
    void setOnMembershipChange(MembershipChangeCallback callback) {
        membershipChangeCallback = std::move(callback);
    }

    /** Registers the head-only ring-closure observer. */
    void setOnRingClosed(RingClosedCallback callback) {
        ringClosedCallback = std::move(callback);
    }

    /**
     * Registers an observer for any jack connect/disconnect. Coarser than
     * setOnJackChange: it says the chain moved, not which jack or which way.
     */
    void setChainChangeCallback(std::function<void()> callback);

private:
    static constexpr size_t NUM_JACKS = 3;

    size_t jackIndex(SerialIdentifier jack) const;

    void notifyChainChange();
    void recordJackContext(SerialIdentifier jack, DeviceType peerType, uint8_t chainRole,
                           uint16_t peerUserId, const uint8_t* profile, size_t len);
    void onApplicationFrameReceived(SerialIdentifier jack, const ApplicationFrameHeader& header,
                                    const uint8_t* payload);
    void reportApplicationFrameOutcome(SerialIdentifier jack,
                                       std::optional<SettledApplicationFrame> settled);
    bool offerApplicationFrame(SerialIdentifier jack, ApplicationFrameKind kind,
                               const uint8_t* payload, size_t length,
                               const ApplicationFrameHandOff::WriteLease* lease);

    SerialManager* serialManager = nullptr;
    WirelessManager* wirelessManager = nullptr;
    std::function<void()> chainChangeCallback;
    JackChangeCallback jackChangeCallback;
    JackContextCallback jackContextCallback;
    ChainRoleChangeCallback chainRoleChangeCallback;
    MembershipChangeCallback membershipChangeCallback;
    RingClosedCallback ringClosedCallback;

    // ---- HELLO connectivity internals ----
    struct JackHelloLink {
        SerialFrameParser parser;  // non-copyable; default-constructed in place
        HelloLinkMachine* machine = nullptr;  // per-jack link SM; owned, deleted in dtor
        // Recorded from the peer's received context; consumed by the chain SM.
        uint8_t peerChainRole = 0;
        // Which context channel the peer's context arrived on, so the kind and the
        // profile bytes below always describe the same peer and the same moment.
        DeviceType peerDeviceType = DeviceType::UNKNOWN;
        std::array<uint8_t, MAX_PEER_PROFILE_BYTES> peerProfile{};
        size_t peerProfileLen = 0;
        // The only profile field lifted onto the jack surface; the profile itself
        // stays opaque and reaches the game layer as raw bytes.
        uint16_t peerUserId = PEER_USER_ID_NONE;
        SimpleTimer contextResendThrottleTimer;
        ApplicationFrameHandOff applicationFrameHandOff;
        // The latest frame from a peer still Connecting, handed up on its
        // Connected edge and wiped at link-down.
        struct HeldApplicationFrame {
            bool held = false;
            ApplicationFrameHeader header{};
            std::array<uint8_t, APPLICATION_PAYLOAD_MAX_LEN> payload{};
            /** Wipes a frame still held. */
            ~HeldApplicationFrame() { clear(); }
            /** Lets go of the frame and wipes its bytes. */
            void clear() {
                held = false;
                secureWipe(payload.data(), payload.size());
            }
        } heldApplicationFrame;
        std::atomic<uint32_t> session{0};
        HelloLiveness liveness{HELLO_SILENT_LINK_MS};
        HeldApplicationFrame pendingDeskExit;
        uint32_t deskExitSession = 0;
    };
    std::array<JackHelloLink, NUM_JACKS> helloByJack;
    bool externalConnectivityTask = false;
    ContextReceivedCallback contextReceivedCallback;
    SelfProfileProvider selfProfileProvider;
    RegistrationTurnProvider registrationTurnProvider;
    std::array<uint8_t, 6> selfMac{};
    DeviceType selfDeviceType = DeviceType::UNKNOWN;

    struct ApplicationFrameOwner {
        ApplicationFrameCallback onFrame;
        ApplicationFrameOutcomeCallback onOutcome;
    };
    std::array<ApplicationFrameOwner, APPLICATION_FRAME_KIND_COUNT> applicationFrameOwners;

    // Owned reliable transport + one context channel per device-type PktType.
    // Device-level, not per-jack: on receive the source MAC is matched back to a
    // jack. Constructed in initialize() once the WirelessManager is known.
    ReliableTransport* transport = nullptr;
    ReliableChannel<PdnConnectionContext>* pdnContextChannel = nullptr;
    ReliableChannel<FdnConnectionContext>* fdnContextChannel = nullptr;
    ReliableChannel<ConnectionAnnouncePayload>* connectionAnnounceChannel = nullptr;
    ReliableChannel<DisconnectReportPayload>* disconnectReportChannel = nullptr;
    ReliableChannel<HeadTransferPayload>* headTransferChannel = nullptr;

    // A context (ESP-NOW) can beat its own HELLO (serial) and arrive before any jack
    // is CONNECTING for that MAC. Rather than drop it, hold it here and apply it when
    // the jack connects. Bounded + TTL'd on purpose: an on-channel attacker who knows
    // our MAC can spray contexts from fabricated sources, so the fixed cap is the OOM
    // guard and the short TTL clears junk; the worst it can do is evict a genuine
    // early-arrival (that link then half-opens, same as with no buffer). Legitimate
    // occupancy is at most one per jack.
    static constexpr size_t CONTEXT_BUFFER_SLOTS = 8;
    // TTL = silent-link window on purpose: a live peer's HELLO lands inside that
    // window, so a context older than it can never pair with a connecting jack.
    static constexpr unsigned long CONTEXT_BUFFER_TTL_MS = HELLO_SILENT_LINK_MS;
    struct BufferedContext {
        std::array<uint8_t, 6> mac{};
        DeviceType peerType = DeviceType::UNKNOWN;
        uint8_t chainRole = 0;
        uint16_t peerUserId = PEER_USER_ID_NONE;
        std::array<uint8_t, MAX_PEER_PROFILE_BYTES> profile{};
        size_t len = 0;
        unsigned long arrivedAtMs = 0;
        bool valid = false;
        bool isExpiredAt(unsigned long now) const {
            return now - arrivedAtMs > CONTEXT_BUFFER_TTL_MS;
        }
    };
    std::array<BufferedContext, CONTEXT_BUFFER_SLOTS> contextBuffer;

    // A jack entering Connecting initiates: apply any context buffered for its peer,
    // then reliably send this device's context (skipped if our other jack already
    // has a send pending to that same peer).
    void initiateContextExchange(SerialIdentifier jack);
    // Serialize + reliably send this device's context to `mac` per selfDeviceType.
    void sendSelfContext(const uint8_t* mac);
    // Cache a received peer context by MAC, then apply it to jacks (rationale in .cpp).
    void onContextReceived(const uint8_t* fromMac, DeviceType peerType, uint8_t chainRole,
                           uint16_t peerUserId, const uint8_t* profile, size_t len);
    void applyContextToJacks(const uint8_t* fromMac, DeviceType peerType, uint8_t chainRole,
                             uint16_t peerUserId, const uint8_t* profile, size_t len);
    // Assumes `jack` is CONNECTING to this peer; both timing paths route through here,
    // so the context callback fires once per connect.
    void completeJackContext(SerialIdentifier jack, DeviceType peerType, uint8_t chainRole,
                             uint16_t peerUserId, const uint8_t* profile, size_t len);
    // Holds a context whose jack is not yet CONNECTING; evicts oldest when full.
    void bufferContext(const uint8_t* fromMac, DeviceType peerType, uint8_t chainRole,
                       uint16_t peerUserId, const uint8_t* profile, size_t len);
    // Applies any cached context for `jack`'s peer to `jack` as it connects. Leaves
    // the cache entry for the peer's other jack (2-node ring); the TTL clears it.
    void drainBufferedContext(SerialIdentifier jack, const uint8_t* mac);
    // Link death on `jack`: clear the jack's peer residue; kill its context retries
    // unless another jack still faces this peer.
    void releaseHelloPeer(SerialIdentifier jack, const uint8_t* mac);
#ifndef NATIVE_BUILD
    TaskHandle_t connectivityTaskHandle = nullptr;
    // Cooperative stop: the destructor sets stopRequested and waits for the task
    // to observe it and self-delete (setting exited), rather than a cross-core
    // vTaskDelete that could truncate an in-flight emit or strand the UART lock.
    std::atomic<bool> connectivityTaskStopRequested{false};
    std::atomic<bool> connectivityTaskExited{false};
    static constexpr uint32_t kConnectivityTaskStack = 4096;
    static constexpr unsigned kConnectivityTaskPriority = 1;
#endif

    /**
     * Wires byte callbacks + parsers on every present jack and (unless the
     * caller drives it) spawns the emit task. Called once, from initialize().
     */
    void enableHelloConnectivity();

    HWSerialWrapper* jackWrapper(SerialIdentifier jack) const;
    void onHelloReceived(SerialIdentifier jack, const HelloPayload& hello);
    static unsigned long nowMs();

    // ---- Device-level chain state machine ----
    // Main-loop-owned; chainHeadMac is all-zero when no upstream head is held.
    std::array<uint8_t, 6> chainHeadMac{};
    bool chainHeadConfirmed = false;
    // Latched when this structural head sees its own MAC return on the INPUT jack;
    // cleared when any ring link drops. Dominates getChainRole().
    bool ringLatched = false;
    // The ring flag the INPUT peer last advertised. Only the latching device can
    // observe closure, so every other member learns it from upstream and relays
    // it on. Relayed only while a head is held, which keeps the assertion
    // single-sourced: the latching device holds no head, so its own flag is
    // never fed back to it and a cleared latch drains round the ring.
    bool upstreamRingClosed = false;
    // Written only by publishHelloState() on the main loop so emitHello() reads
    // a consistent view in one load.
    static constexpr uint64_t HEAD_MAC_MASK = 0xFFFFFFFFFFFFULL;
    static constexpr uint64_t CONFIRMED_BIT = 1ULL << 48;
    static constexpr uint64_t RING_CLOSED_BIT = 1ULL << 49;
    std::atomic<uint64_t> publishedHelloState{0};
    // Last time the own-MAC head returned on INPUT while latched (seeded at
    // closure): the ring-latch evidence stamp checked against RING_EVIDENCE_TIMEOUT_MS.
    unsigned long lastSelfHeadReturnMs = 0;
    // Last role reported to chainRoleChangeCallback, for edge-triggered firing.
    ChainRole lastChainRole = ChainRole::STANDALONE;
    // The effective head the INPUT peer last advertised (all-zero = none), kept
    // apart from chainHeadMac: a HELLO can advertise a head long before the
    // link carrying it is established, and only the latter may be acted on.
    std::array<uint8_t, 6> upstreamAdvertisedHead{};

    static void unpackMac(uint64_t value, uint8_t* out);
    void publishHelloState();
    // A Connected jack counts toward the chain unless either end is an FDN, which
    // is a jack peer for symbol match and never a chain member.
    bool isChainLink(SerialIdentifier jack) const;
    // Ring detection and the latched-head conflict, driven by every INPUT HELLO a
    // PDN hears; taking on a foreign head is left to adoptUpstreamHead.
    void applyUpstreamHead(const HelloPayload& hello);
    // Adopts upstreamAdvertisedHead once the INPUT jack is a chain link: hands
    // over the roster and announces. No-op before that.
    void adoptUpstreamHead();
    void onLinkLost(SerialIdentifier jack);
    void maybeFireChainRoleChange();
    // Roster traffic is addressed to the head as head, so it dies with the role.
    // A surviving retransmit would address a device that is no longer the head.
    void cancelHeadRosterTraffic(const uint8_t* headMac);

    // ---- Head roster ----
    // member MAC -> its direct upstream MAC. Only the roster authority (see
    // isRosterAuthority) accepts roster traffic or serves getChainMembers.
    std::map<std::array<uint8_t, 6>, std::array<uint8_t, 6>> chainRoster;
    // seqId of the announce most recently sent; delivery of any earlier one is
    // stale and must not raise the confirmed bit.
    uint8_t pendingAnnounceSeqId = 0;
    // disconnectedMac of the report most recently sent whose delivery is not yet
    // confirmed (all-zero = none). A head change cancels the in-flight report to
    // the old head, and unlike the announce path nothing re-triggers it, so
    // adoptUpstreamHead re-sends it to the successor — otherwise the departed
    // member stays a phantom in the new head's roster.
    std::array<uint8_t, 6> pendingReportMac{};
    uint8_t pendingReportSeqId = 0;
    bool isRosterAuthority() const;
    // Send ConnectionAnnounce{INPUT peer} to the held head, once the upstream
    // context exchange has completed. No-op for a head/ring/standalone device.
    void maybeAnnounceToHead();
    // OUTPUT (downstream) link death: report to the head (unless the lost link
    // IS the head), or clear the roster when this device is the head.
    void reportDownstreamLoss(const uint8_t* lostMac);
    // Reliable-send a DisconnectReport naming `lostMac` to `headMac`, tracking
    // it as the pending report until its delivery is confirmed.
    void sendDisconnectReport(const uint8_t* headMac, const uint8_t* lostMac);
    // Stop retrying every pending report that names `returnedMac`: delivered after
    // that peer re-announces, it would erase a live member.
    void retractReportFor(const uint8_t* returnedMac);
    void clearPendingReport();
    // Drop `mac` and every member whose upstream chain passes through it.
    void removeChainMemberSubtree(const uint8_t* mac);
    // One OUTPUT jack means one downstream: when `member` announces `upstream`,
    // any OTHER member still recorded on that upstream is stale — remove it
    // and its subtree before the new claim lands.
    void evictStaleUpstreamClaimant(const std::array<uint8_t, 6>& member,
                                    const std::array<uint8_t, 6>& upstream);
    // True when some member other than `member` already holds `upstream`. The
    // transfer path queries this to skip (not evict) a colliding insert.
    bool isUpstreamHeldByOther(const std::array<uint8_t, 6>& upstream,
                               const std::array<uint8_t, 6>& member) const;
    // Demotion handoff: unicast the roster to the successor head, then clear it.
    void transferRosterTo(const uint8_t* newHeadMac);
    void onConnectionAnnounce(const uint8_t* fromMac, const ConnectionAnnouncePayload& announce);
    void onDisconnectReport(const uint8_t* fromMac, const DisconnectReportPayload& report);
    void onHeadTransfer(const uint8_t* fromMac, const HeadTransferPayload& transfer);
};
