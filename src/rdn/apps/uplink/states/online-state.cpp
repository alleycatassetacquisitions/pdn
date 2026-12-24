#include "apps/uplink/uplink-states.hpp"

#include "apps/uplink/rdn-topics.hpp"
#include "device/drivers/logger.hpp"

#define TAG "UPLINK"

UplinkOnlineState::UplinkOnlineState(UplinkContext* context)
    : TypedState<RDN>(UplinkStateId::ONLINE)
    , context(context) {}

void UplinkOnlineState::onStateMounted(RDN*) {
    MqttClientInterface* mqtt = context->mqtt;
    LOG_I(TAG, "broker session up on route %lu", static_cast<unsigned long>(context->sessionEpoch));
    mqtt->publish(RdnTopics::status(context->nodeId), "online", 1, true);
    mqtt->subscribe(RdnTopics::commandsForNode(context->nodeId), 1);
    mqtt->subscribe(RdnTopics::commandsForAll(), 1);
    mqtt->subscribe(RdnTopics::desiredEvent(), 1);
    mqtt->subscribe(RdnTopics::registryAll(), 1);
    // Far enough back that the first pass publishes.
    telemetryAtMs = context->nowMs() - TELEMETRY_INTERVAL_MS;
}

void UplinkOnlineState::onStateLoop(RDN*) {
    const uint32_t now = context->nowMs();
    if (now - telemetryAtMs < TELEMETRY_INTERVAL_MS || !context->buildTelemetry) return;
    telemetryAtMs = now;
    context->mqtt->publish(RdnTopics::statusJson(context->nodeId), context->buildTelemetry(), 0,
                           true);
}
