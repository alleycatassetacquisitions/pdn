#include "apps/uplink/uplink-states.hpp"

UplinkOfflineState::UplinkOfflineState(UplinkContext* context)
    : TypedState<RDN>(UplinkStateId::OFFLINE)
    , context(context) {}

void UplinkOfflineState::onStateMounted(RDN*) {
    context->mqtt->stop();
    context->sessionOpen = false;
}
