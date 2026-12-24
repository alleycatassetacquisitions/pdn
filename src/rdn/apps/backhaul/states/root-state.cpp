#include "apps/backhaul/backhaul-states.hpp"

BackhaulRootState::BackhaulRootState(BackhaulContext* context)
    : TypedState<RDN>(BackhaulStateId::ROOT)
    , context(context) {}

void BackhaulRootState::onStateMounted(RDN*) {
    context->parentId = 0;
    context->mesh->leave();
    context->uplink->makeDefaultRoute();
    context->advertiseNoRoute();
    context->advert.depth = 0;
    context->advert.routeToRoot = true;
    ++context->routeEpoch;
}

void BackhaulRootState::onStateLoop(RDN*) { context->routedAtMs = context->nowMs(); }

void BackhaulRootState::onStateDismounted(RDN*) { context->advertiseNoRoute(); }
