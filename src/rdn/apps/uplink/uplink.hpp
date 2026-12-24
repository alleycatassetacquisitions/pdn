#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "state/state-machine.hpp"
#include "device/drivers/mqtt-client-interface.hpp"
#include "apps/backhaul/backhaul-context.hpp"

// The RDN's MQTT session with Mission Control's broker. It follows the backhaul:
// with no route there is nothing to connect over, and when the route changes the
// old TCP connection is dead whatever its keep-alive says, so the session is
// reopened on the new path instead of waiting to find that out.
//
// Not mounted through the AppConfig. The RDN ticks it beside the backhaul app,
// the way the remote device coordinator ticks a HelloLinkMachine.

/** State shared by the uplink's states. The device owns it; the states borrow it. */
struct UplinkContext {
    MqttClientInterface* mqtt = nullptr;
    /** Read only: whether there is a route, and which one. */
    const BackhaulContext* backhaul = nullptr;
    uint8_t nodeId = 0;
    std::string brokerUri;
    std::function<uint32_t()> nowMs;
    /** Builds the status report published beside the presence topic: protobuf bytes, or empty
     * when there is nothing to send. */
    std::function<std::string()> buildStatusReport;

    /** How often a status report goes out. The node's config sets it. */
    uint32_t reportIntervalMs = 5000;

    /** True from the driver accepting a session until Offline closes it. */
    bool sessionOpen = false;
    /** The route the running session was opened on. */
    uint32_t sessionEpoch = 0;
    /** Sessions the driver accepted since boot, for telemetry. */
    uint32_t sessionsOpened = 0;
    /** Status reports the session took for publishing since boot. Taken, not delivered: they go
     * out at QoS 0, so the broker never confirms one. */
    uint32_t statusReportsSent = 0;

    /** True when the route the session was opened on is still the node's route. */
    bool routeHolds() const { return backhaul->hasRoute() && backhaul->routeEpoch == sessionEpoch; }
};

/** The broker session's three states and their edges. */
class UplinkApp : public StateMachine {
public:
    /** `context` must have its driver, backhaul, node id, broker and clock set and outlive the app.
     */
    explicit UplinkApp(UplinkContext* context);

    /** Builds the states. Losing the route outranks everything else in each state. */
    void populateStateMap() override;

    /** True while the broker session is up. */
    bool isOnline();

private:
    UplinkContext* context;
};
