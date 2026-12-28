#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <utility>

#include "state/state-machine.hpp"
#include "device/serial-manager.hpp"
#include "device/serial-frame-parser.hpp"
#include "device/device-type.hpp"

// Per-jack HELLO link state machine. One instance per jack, driven by the
// RDC. Three states — Idle / Connecting / Connected — on the project's StateMachine
// framework.
//
// Liveness (lastHelloMs) is inherently cross-state: every HELLO refreshes the
// watchdog in Connecting and Connected alike, so it lives on this shared context,
// not on any one State. The per-transition triggers stay where the framework wants
// them — private flags on the state that owns the edge, set by the machine's event
// inputs and read by the transition predicates.

namespace HelloLinkStateId {
constexpr int HELLO_LINK_MACHINE = 89;
constexpr int HELLO_LINK_IDLE = 90;
constexpr int HELLO_LINK_CONNECTING = 91;
constexpr int HELLO_LINK_CONNECTED = 92;
}  // namespace HelloLinkStateId

struct HelloLinkContext {
    SerialIdentifier jack{};
    std::function<unsigned long()> nowMs;
    std::function<void(SerialIdentifier)> onContextRequest;    // every jack, on entering Connecting
    std::function<void(SerialIdentifier, bool)> onJackChange;  // connect / disconnect
    // Fired on every Idle mount — the initial one included, with an all-zero
    // peerMac — carrying the peer the link was tracking; both the Connected
    // silent-link edge and the Connecting timeout converge here. Parser reset
    // is folded into the owner's wiring, so there is no separate hook.
    std::function<void(SerialIdentifier, const std::array<uint8_t, 6>&)> onLinkDown;

    unsigned long silentLinkMs = 100;
    unsigned long contextTimeoutMs = 500;

    unsigned long lastHelloMs = 0;
    std::array<uint8_t, 6> peerMac{};  // source MAC last heard; the owner's per-jack peer identity
    DeviceType peerType = DeviceType::UNKNOWN;  // the kind that peer's arming HELLO declared

    /** Milliseconds elapsed since the last HELLO on this jack. */
    unsigned long sinceHello() const { return nowMs() - lastHelloMs; }
};

class HelloIdleState : public TypedState<Device> {
public:
    /** Binds the shared per-jack context; the machine owns the state. */
    explicit HelloIdleState(HelloLinkContext* context)
        : TypedState<Device>(HelloLinkStateId::HELLO_LINK_IDLE)
        , context(context) {}

    /**
     * Every teardown (silent link, context timeout, peer swap) converges on Idle,
     * so this is the one seam for link-death cleanup: the owner drops any
     * half-read frame, releases the tracked peer, and tears down chain state.
     * Fires on the initial mount too (all-zero peerMac), a no-op on zero state;
     * clearing peerMac keeps peer()'s all-zero-while-Idle contract true.
     */
    void onStateMounted(Device*) override {
        transitionToConnectingState = false;
        if (context->onLinkDown) context->onLinkDown(context->jack, context->peerMac);
        context->peerMac = {};
        context->peerType = DeviceType::UNKNOWN;
    }

    /**
     * The armed peer is published on the way out, not when it arrives: the
     * jack is down for as long as this state is current, and peer() promises
     * all-zero there. Dismount runs before Connecting mounts, so the peer is in
     * place for the context request that mount fires.
     */
    void onStateDismounted(Device*) override {
        context->peerMac = armedPeer;
        context->peerType = armedType;
    }

    /** Opens the link on the next tick, with `source` of kind `type` as its peer. */
    void arm(const uint8_t* source, DeviceType type) {
        memcpy(armedPeer.data(), source, 6);
        armedType = type;
        transitionToConnectingState = true;
    }
    /** Returns whether a HELLO has armed a peer for the next connection attempt. */
    bool transitionToConnecting() const { return transitionToConnectingState; }

private:
    HelloLinkContext* context = nullptr;
    std::array<uint8_t, 6> armedPeer{};
    DeviceType armedType = DeviceType::UNKNOWN;
    bool transitionToConnectingState = false;
};

class HelloConnectingState : public TypedState<Device> {
public:
    /** Binds the context exchange to the shared state of one jack. */
    explicit HelloConnectingState(HelloLinkContext* context)
        : TypedState<Device>(HelloLinkStateId::HELLO_LINK_CONNECTING)
        , context(context) {}

    /** Starts the exchange timeout and requests context from the peer. */
    void onStateMounted(Device*) override {
        connectingSinceMs = context->nowMs();
        transitionToConnectedState = false;
        // Every jack initiates its own context on connecting and completes when the
        // peer's arrives; there is no initiator/replier asymmetry, so two devices
        // whose jacks face each other (a 2-node ring) can't ping-pong.
        if (context->onContextRequest) context->onContextRequest(context->jack);
    }

    /** Marks the peer context as ready for the next transition. */
    void markContextComplete() { transitionToConnectedState = true; }
    /** Returns whether the peer context exchange has completed. */
    bool transitionToConnected() const { return transitionToConnectedState; }

    /** Returns whether HELLO silence or an overdue context exchange requires teardown. */
    bool transitionToIdle() {
        return context->sinceHello() > context->silentLinkMs ||
               context->nowMs() - connectingSinceMs > context->contextTimeoutMs;
    }

private:
    HelloLinkContext* context = nullptr;
    unsigned long connectingSinceMs = 0;
    bool transitionToConnectedState = false;
};

class HelloConnectedState : public TypedState<Device> {
public:
    /** Binds the established link to the shared state of one jack. */
    explicit HelloConnectedState(HelloLinkContext* context)
        : TypedState<Device>(HelloLinkStateId::HELLO_LINK_CONNECTED)
        , context(context) {}

    /** Notifies the jack observer that the link is up. */
    void onStateMounted(Device*) override {
        if (context->onJackChange) context->onJackChange(context->jack, true);
    }

    /** Notifies the jack observer of disconnection before Idle performs link cleanup. */
    void onStateDismounted(Device*) override {
        if (context->onJackChange) context->onJackChange(context->jack, false);
    }

    /** Returns whether the peer has been silent longer than the link watchdog allows. */
    bool transitionToIdle() { return context->sinceHello() > context->silentLinkMs; }

private:
    HelloLinkContext* context = nullptr;
};

class HelloLinkMachine : public StateMachine {
public:
    /** Creates a link machine with its own jack context and callbacks. */
    explicit HelloLinkMachine(HelloLinkContext context)
        : StateMachine(HelloLinkStateId::HELLO_LINK_MACHINE)
        , context(std::move(context)) {}

    /** Registers the three link states and their connection and timeout transitions. */
    void populateStateMap() override {
        auto* idle = new HelloIdleState(&context);
        auto* connecting = new HelloConnectingState(&context);
        auto* connected = new HelloConnectedState(&context);

        idle->addTransition(
        new StateTransition([idle] { return idle->transitionToConnecting(); }, connecting));
        connecting->addTransition(new StateTransition(
        [connecting] { return connecting->transitionToConnected(); }, connected));
        connecting->addTransition(
        new StateTransition([connecting] { return connecting->transitionToIdle(); }, idle));
        connected->addTransition(
        new StateTransition([connected] { return connected->transitionToIdle(); }, idle));

        stateMap.push_back(idle);  // index 0 = initial state
        stateMap.push_back(connecting);
        stateMap.push_back(connected);
    }

    /** Refreshes peer liveness and starts a new exchange when the peer changes or the jack is idle.
     */
    void onHelloReceived(const HelloPayload& hello) {
        // A live link hearing a different source MAC means the peer was swapped
        // before the silent-link watchdog fired. Tear down to Idle first — its
        // mount fires onLinkDown — so the old link's parser and chain state are
        // gone before this same HELLO opens the fresh link below.
        if (currentState && currentState->getStateId() != HelloLinkStateId::HELLO_LINK_IDLE &&
            memcmp(context.peerMac.data(), hello.source, 6) != 0) {
            skipToState(nullptr, 0);
        }
        context.lastHelloMs = context.nowMs();
        // A live link past the guard above already tracks this source, so the peer
        // identity only ever changes here: Idle takes it and publishes it as it
        // dismounts into Connecting.
        if (currentState && currentState->getStateId() == HelloLinkStateId::HELLO_LINK_IDLE) {
            static_cast<HelloIdleState*>(currentState)
            ->arm(hello.source, static_cast<DeviceType>(hello.deviceType));
        }
    }

    /** Marks the exchange complete only while this jack is connecting. */
    void onContextExchangeComplete() {
        if (currentState && currentState->getStateId() == HelloLinkStateId::HELLO_LINK_CONNECTING) {
            static_cast<HelloConnectingState*>(currentState)->markContextComplete();
        }
    }

    /** Returns the active state ID, or the Idle ID before the first mount. */
    int currentStateId() const {
        return currentState ? currentState->getStateId() : HelloLinkStateId::HELLO_LINK_IDLE;
    }

    /**
     * True in the window between the exchange completing and the Connecting ->
     * Connected commit (which lands at the end of the next tick); the jack still
     * reports Connecting there, so callers use this to spot the duplicate.
     */
    bool didMarkContextComplete() const {
        return currentState &&
               currentState->getStateId() == HelloLinkStateId::HELLO_LINK_CONNECTING &&
               static_cast<HelloConnectingState*>(currentState)->transitionToConnected();
    }

    /** The peer this link tracks (last HELLO source); all-zero while Idle. */
    const std::array<uint8_t, 6>& peer() const { return context.peerMac; }

    /** The kind the peer's arming HELLO declared over the cable; UNKNOWN while Idle. */
    DeviceType peerType() const { return context.peerType; }

    /** Whether a wireless context matches both fields of the cable identity. */
    bool matchesPeer(const uint8_t* mac, DeviceType type) const {
        return context.peerType == type && memcmp(context.peerMac.data(), mac, 6) == 0;
    }

private:
    HelloLinkContext context;
};
