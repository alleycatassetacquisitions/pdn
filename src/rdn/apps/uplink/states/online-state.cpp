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
    mqtt->subscribe(RdnTopics::desiredConfig(context->nodeId), 1);
    mqtt->subscribe(RdnTopics::registryAll(), 1);
    // The first pass publishes, whatever the interval is or becomes.
    firstReportDue = true;
}

void UplinkOnlineState::onStateLoop(RDN*) {
    const uint32_t now = context->nowMs();
    if (!context->buildStatusReport) return;
    if (!firstReportDue && now - reportAtMs < context->reportIntervalMs) return;
    firstReportDue = false;
    reportAtMs = now;
    const std::string report = context->buildStatusReport();
    // An empty report is one that failed to encode, not a report of nothing.
    if (report.empty()) return;
    if (context->mqtt->publish(RdnTopics::statusReport(context->nodeId), report, 0, true) != 0) {
        ++context->statusReportsSent;
    }
}
