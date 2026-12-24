#include "apps/backhaul/backhaul-states.hpp"

BackhaulJoinState::BackhaulJoinState(BackhaulContext* context)
    : TypedState<RDN>(BackhaulStateId::JOIN)
    , context(context) {}

void BackhaulJoinState::onStateMounted(RDN*) {
    context->advertiseNoRoute();
    mountedAtMs = context->nowMs();
    // The join is to the radio whose beats made this parent the choice, not
    // to whatever access point carries its name.
    const MeshNeighbor* parent = context->neighbors.find(context->parentId);
    refused = parent == nullptr || !context->mesh->join(context->parentId, parent->mac.data());
}

bool BackhaulJoinState::hasJoined() const {
    return !refused && context->mesh->getLinkState() == MeshLinkState::UP;
}

bool BackhaulJoinState::hasFailed() const {
    return refused || context->mesh->getLinkState() == MeshLinkState::DOWN ||
           context->nowMs() - mountedAtMs >= context->timing.joinTimeoutMs;
}

void BackhaulJoinState::onStateDismounted(RDN*) {
    if (hasJoined()) return;
    const uint32_t now = context->nowMs();
    ++context->joinFailures;
    context->neighbors.noteJoinFailed(context->parentId, now);
    if (context->recentFailures() < context->timing.maxRecentJoinFailures) {
        ++context->recentJoinFailures;
    }
    context->joinFailedAtMs = now;
}
