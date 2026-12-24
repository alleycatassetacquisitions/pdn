#include "apps/backhaul/backhaul-states.hpp"

BackhaulSeekState::BackhaulSeekState(BackhaulContext* context)
    : TypedState<RDN>(BackhaulStateId::SEEK)
    , context(context) {}

void BackhaulSeekState::onStateMounted(RDN*) {
    context->parentId = 0;
    context->mesh->leave();
    context->mesh->makeDefaultRoute();
    context->advertiseNoRoute();
}

void BackhaulSeekState::onStateLoop(RDN*) {
    if (context->pinIsUsable()) {
        context->parentId = context->pinnedParent;
    } else if (context->pinHolds()) {
        context->parentId = 0;
    } else {
        context->parentId =
        context->selector.choose(context->neighbors, context->nodeId, context->nowMs(),
                                 /*preferProven=*/context->recentFailures() > 0);
    }
}

bool BackhaulSeekState::hasCandidate() const { return context->parentId != 0; }
