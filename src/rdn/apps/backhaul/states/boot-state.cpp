#include "apps/backhaul/backhaul-states.hpp"

BackhaulBootState::BackhaulBootState(BackhaulContext* context)
    : TypedState<RDN>(BackhaulStateId::BOOT)
    , context(context) {}

void BackhaulBootState::onStateMounted(RDN*) {
    context->advertiseNoRoute();
    mountedAtMs = context->nowMs();
    context->routedAtMs = mountedAtMs;
}

bool BackhaulBootState::hasListened() const {
    return context->nowMs() - mountedAtMs >= context->timing.bootListenMs;
}
