#include "apps/uplink/uplink.hpp"

#include "apps/rdn-app-ids.hpp"
#include "apps/uplink/uplink-states.hpp"

UplinkApp::UplinkApp(UplinkContext* context)
    : StateMachine(UPLINK_APP_ID)
    , context(context) {}

void UplinkApp::populateStateMap() {
    auto* offline = new UplinkOfflineState(context);
    auto* connecting = new UplinkConnectingState(context);
    auto* online = new UplinkOnlineState(context);
    const auto routeGone = [this]() { return !context->routeHolds(); };

    offline->addTransition([this]() { return context->backhaul->hasRoute(); }, connecting);

    connecting->addTransition(routeGone, offline);
    connecting->addTransition([connecting]() { return connecting->wasRefused(); }, offline);
    connecting->addTransition([this]() { return context->mqtt->isConnected(); }, online);

    online->addTransition(routeGone, offline);
    online->addTransition([this]() { return !context->mqtt->isConnected(); }, connecting);

    stateMap.push_back(offline);
    stateMap.push_back(connecting);
    stateMap.push_back(online);
}

bool UplinkApp::isOnline() {
    return getCurrentState() != nullptr && getCurrentState()->getStateId() == UplinkStateId::ONLINE;
}
