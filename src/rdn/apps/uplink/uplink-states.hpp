#pragma once

#include <cstdint>

#include "state/state.hpp"
#include "device/rdn.hpp"
#include "apps/uplink/uplink.hpp"

// State ids, distinct across every machine on the device (apps/rdn-app-ids.hpp).
namespace UplinkStateId {
constexpr int OFFLINE = 111;
constexpr int CONNECTING = 112;
constexpr int ONLINE = 113;
}  // namespace UplinkStateId

// Every state takes what it needs from the context, not from the device it is
// handed: the native tests drive these states over fake drivers with no RDN.

/** No session. Waits for the backhaul to have a route. */
class UplinkOfflineState : public TypedState<RDN> {
public:
    /** Borrows the uplink's context. */
    explicit UplinkOfflineState(UplinkContext* context);

    /** Closes whatever session the last state left open. */
    void onStateMounted(RDN* rdn) override;

private:
    UplinkContext* context;
};

/**
 * A session is open and the broker is not reached, at first or after a drop. The
 * driver keeps retrying.
 */
class UplinkConnectingState : public TypedState<RDN> {
public:
    /** Borrows the uplink's context. */
    explicit UplinkConnectingState(UplinkContext* context);

    /**
     * Opens a session on the current route, with `offline` as its Last Will. A
     * session that only lost the broker is left alone: the driver is already
     * retrying, and reopening it would throw away its unsent QoS 1 publishes.
     */
    void onStateMounted(RDN* rdn) override;

    /** True when the driver could not even open the session. */
    bool wasRefused() const;

private:
    UplinkContext* context;
    bool refused = false;
};

/** Broker reached: presence published, subscriptions made, status reports flowing. */
class UplinkOnlineState : public TypedState<RDN> {
public:
    /** Borrows the uplink's context. */
    explicit UplinkOnlineState(UplinkContext* context);

    /**
     * Announces presence and subscribes. Subscriptions do not survive a
     * reconnect, so this runs on every one.
     */
    void onStateMounted(RDN* rdn) override;

    /** Publishes a status report when one is due, and counts each the session takes. */
    void onStateLoop(RDN* rdn) override;

private:
    UplinkContext* context;
    uint32_t reportAtMs = 0;
    /** True until the first report of this connection has gone out. */
    bool firstReportDue = false;
};
