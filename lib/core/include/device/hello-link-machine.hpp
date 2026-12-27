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

enum HelloLinkStateId {
    HELLO_LINK_MACHINE = 89,
    HELLO_LINK_IDLE = 90,
    HELLO_LINK_CONNECTING = 91,
    HELLO_LINK_CONNECTED = 92,
};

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
        : TypedState<Device>(HELLO_LINK_IDLE)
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
    bool transitionToConnecting() { return transitionToConnectingState; }

private:
    HelloLinkContext* context = nullptr;
    std::array<uint8_t, 6> armedPeer{};
    DeviceType armedType = DeviceType::UNKNOWN;
    bool transitionToConnectingState = false;
};

class HelloConnectingState : public TypedState<Device> {
public:
    explicit HelloConnectingState(HelloLinkContext* context)
        : TypedState<Device>(HELLO_LINK_CONNECTING), context(context) {}

    void onStateMounted(Device*) override {
        connectingSinceMs = context->nowMs();
        transitionToConnectedState = false;
        // Every jack initiates its own context on connecting and completes when the
        // peer's arrives; there is no initiator/replier asymmetry, so two devices
        // whose jacks face each other (a 2-node ring) can't ping-pong.
        if (context->onContextRequest) context->onContextRequest(context->jack);
    }

    void markContextComplete() { transitionToConnectedState = true; }
    bool transitionToConnected() { return transitionToConnectedState; }

    // No HELLO within the silent-link window, or a context exchange that never
    // completes, drops the link back to Idle.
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
    explicit HelloConnectedState(HelloLinkContext* context)
        : TypedState<Device>(HELLO_LINK_CONNECTED), context(context) {}

    void onStateMounted(Device*) override {
        if (context->onJackChange) context->onJackChange(context->jack, true);
    }

    // Leaving Connected means the link died: fire the disconnect. Teardown itself
    // (onLinkDown) lives in HelloIdleState — every link-death path enters Idle.
    void onStateDismounted(Device*) override {
        if (context->onJackChange) context->onJackChange(context->jack, false);
    }

    bool transitionToIdle() { return context->sinceHello() > context->silentLinkMs; }

private:
    HelloLinkContext* context = nullptr;
};

class HelloLinkMachine : public StateMachine {
public:
    explicit HelloLinkMachine(HelloLinkContext context)
        : StateMachine(HELLO_LINK_MACHINE), context(std::move(context)) {}

    void populateStateMap() override {
        auto* idle = new HelloIdleState(&context);
        auto* connecting = new HelloConnectingState(&context);
        auto* connected = new HelloConnectedState(&context);

        idle->addTransition(new StateTransition(
            [idle] { return idle->transitionToConnecting(); }, connecting));
        connecting->addTransition(new StateTransition(
            [connecting] { return connecting->transitionToConnected(); }, connected));
        connecting->addTransition(new StateTransition(
            [connecting] { return connecting->transitionToIdle(); }, idle));
        connected->addTransition(new StateTransition(
            [connected] { return connected->transitionToIdle(); }, idle));

        stateMap.push_back(idle);  // index 0 = initial state
        stateMap.push_back(connecting);
        stateMap.push_back(connected);
    }

    // A HELLO stamps liveness on every state; it only opens a new link while Idle.
    // The self-echo / all-zero reject happens upstream in the RDC (it owns selfMac).
    void onHelloReceived(const HelloPayload& hello) {
        // A live link hearing a different source MAC means the peer was swapped
        // before the silent-link watchdog fired. Tear down to Idle first — its
        // mount fires onLinkDown — so the old link's parser and chain state are
        // gone before this same HELLO opens the fresh link below.
        if (currentState && currentState->getStateId() != HELLO_LINK_IDLE &&
            memcmp(context.peerMac.data(), hello.source, 6) != 0) {
            skipToState(nullptr, 0);
        }
        context.lastHelloMs = context.nowMs();
        // A live link past the guard above already tracks this source, so the peer
        // identity only ever changes here: Idle takes it and publishes it as it
        // dismounts into Connecting.
        if (currentState && currentState->getStateId() == HELLO_LINK_IDLE) {
            static_cast<HelloIdleState*>(currentState)
            ->arm(hello.source, static_cast<DeviceType>(hello.deviceType));
        }
    }

    // Driven when the context exchange completes; only meaningful while
    // Connecting (mirrors the enum's state guard).
    void onContextExchangeComplete() {
        if (currentState && currentState->getStateId() == HELLO_LINK_CONNECTING) {
            static_cast<HelloConnectingState*>(currentState)->markContextComplete();
        }
    }

    int currentStateId() const {
        return currentState ? currentState->getStateId() : HELLO_LINK_IDLE;
    }

    /**
     * True in the window between the exchange completing and the Connecting ->
     * Connected commit (which lands at the end of the next tick); the jack still
     * reports Connecting there, so callers use this to spot the duplicate.
     */
    bool didMarkContextComplete() const {
        return currentState && currentState->getStateId() == HELLO_LINK_CONNECTING &&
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
