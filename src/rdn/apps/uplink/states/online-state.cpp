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
    mqtt->publish(RdnTopics::status(context->nodeKind, context->nodeId), "online", 1, true);
    mqtt->subscribe(RdnTopics::commandsForNode(context->nodeKind, context->nodeId), 1);
    mqtt->subscribe(RdnTopics::commandsForAll(context->nodeKind), 1);
    mqtt->subscribe(RdnTopics::desiredConfig(context->nodeKind, context->nodeId), 1);
    mqtt->subscribe(RdnTopics::registryAll(context->nodeKind), 1);
    // Far enough back that the first pass publishes.
    reportAtMs = context->nowMs() - REPORT_INTERVAL_MS;
}

void UplinkOnlineState::onStateLoop(RDN*) {
    const uint32_t now = context->nowMs();
    if (now - reportAtMs < REPORT_INTERVAL_MS || !context->buildStatusReport) return;
    reportAtMs = now;
    const std::string report = context->buildStatusReport();
    // An empty report is one that failed to encode, not a report of nothing.
    if (report.empty()) return;
    if (context->mqtt->publish(RdnTopics::statusReport(context->nodeKind, context->nodeId), report,
                               0, true) != 0) {
        ++context->statusReportsSent;
    }
}
