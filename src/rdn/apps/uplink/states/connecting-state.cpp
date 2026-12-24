#include "apps/uplink/uplink-states.hpp"

#include "apps/uplink/rdn-topics.hpp"

UplinkConnectingState::UplinkConnectingState(UplinkContext* context)
    : TypedState<RDN>(UplinkStateId::CONNECTING)
    , context(context) {}

void UplinkConnectingState::onStateMounted(RDN*) {
    refused = false;
    if (context->sessionOpen) return;
    context->sessionEpoch = context->backhaul->routeEpoch;
    MqttSessionConfig config;
    config.brokerUri = context->brokerUri;
    config.clientId = "rdn-" + RdnTopics::idSegment(context->nodeId);
    config.willTopic = RdnTopics::status(context->nodeId);
    config.willPayload = "offline";
    refused = !context->mqtt->start(config);
    context->sessionOpen = !refused;
    if (!refused) ++context->sessionsOpened;
}

bool UplinkConnectingState::wasRefused() const { return refused; }
