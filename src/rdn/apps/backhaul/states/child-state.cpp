#include "apps/backhaul/backhaul-states.hpp"

BackhaulChildState::BackhaulChildState(BackhaulContext* context)
    : TypedState<RDN>(BackhaulStateId::CHILD)
    , context(context) {}

void BackhaulChildState::onStateMounted(RDN*) {
    context->mesh->makeDefaultRoute();
    cause = LossCause::NONE;
    switchTo = 0;
    hadRoute = false;
    loopBeats = 0;
    const uint32_t now = context->nowMs();
    mountedAtMs = now;
    routeSeenAtMs = now;
    reconsideredAtMs = now;
    // From here only the radio this node is associated with speaks for the parent.
    uint8_t parentMac[6];
    if (context->mesh->getParentAddress(parentMac)) {
        context->neighbors.lockParent(context->parentId, parentMac, now);
    }
    const MeshNeighbor* parent = context->neighbors.find(context->parentId);
    lastParentBeat = parent != nullptr ? parent->beats : 0;
    refreshAdvert(now);
}

void BackhaulChildState::onStateLoop(RDN*) {
    const uint32_t now = context->nowMs();
    refreshAdvert(now);
    const MeshNeighbor* parent = context->neighbors.find(context->parentId);
    // A parent not yet heard from its own address has been silent since the join.
    const uint32_t silence = parent != nullptr ? now - parent->heardAtMs : now - mountedAtMs;
    if (silence > context->longestParentGapMs) context->longestParentGapMs = silence;
    countLoopBeats(parent);

    if (context->mesh->getLinkState() != MeshLinkState::UP) {
        cause = LossCause::LINK;
    } else if (silence > context->timing.parentSilenceMs) {
        cause = LossCause::SILENCE;
    } else if (loopBeats >= context->timing.loopBeats) {
        cause = LossCause::LOOP;
    } else if (now - routeSeenAtMs > context->timing.routeGraceMs) {
        cause = LossCause::ROUTE;
    }
    if (cause != LossCause::NONE) return;

    if (context->pinnedParent != 0 && context->pinnedParent != context->parentId &&
        context->pinIsUsable()) {
        switchTo = context->pinnedParent;
        return;
    }
    // A node holding its pinned parent does not shop for another. Each recent
    // failed join doubles how long a node waits before shopping again: leaving
    // a working parent for one that cannot be joined costs seconds of route.
    if (context->frozen || context->pinnedParent == context->parentId || parent == nullptr ||
        now - reconsideredAtMs < (context->timing.reconsiderMs << context->recentFailures())) {
        return;
    }
    reconsideredAtMs = now;
    const uint8_t best = context->selector.choose(context->neighbors, context->nodeId, now);
    const MeshNeighbor* candidate = context->neighbors.find(best);
    if (candidate != nullptr && context->selector.shouldSwitch(*parent, *candidate)) {
        switchTo = best;
    }
}

bool BackhaulChildState::hasLostParent() const { return cause != LossCause::NONE; }

bool BackhaulChildState::hasBetterParent() const { return switchTo != 0; }

void BackhaulChildState::onStateDismounted(RDN*) {
    context->advertiseNoRoute();
    context->neighbors.unlockParent(context->parentId);
    if (cause != LossCause::NONE) {
        ++context->parentLosses;
        ++context->lossesBy[static_cast<size_t>(cause)];
        if (cause != LossCause::LOOP) {
            context->neighbors.avoid(context->parentId, context->nowMs());
        }
    } else if (switchTo != 0) {
        context->parentId = switchTo;
    }
}

// One beat naming this node in the parent's path can be a stale beat sent as
// the tree re-formed. The loop has to show in consecutive beats.
void BackhaulChildState::countLoopBeats(const MeshNeighbor* parent) {
    if (parent == nullptr || parent->beats == lastParentBeat) return;
    lastParentBeat = parent->beats;
    loopBeats =
    parent->advert.pathContains(context->nodeId) ? static_cast<uint8_t>(loopBeats + 1) : 0;
}

// This node's route is its parent's, one hop deeper. A parent whose path is
// already full cannot be extended, so a child of it has no route to offer.
void BackhaulChildState::refreshAdvert(uint32_t now) {
    const MeshNeighbor* parent = context->neighbors.find(context->parentId);
    MeshAdvert next;
    next.nodeId = context->nodeId;
    next.frozen = context->frozen;
    next.pathLength = 1;
    next.path[0] = context->nodeId;
    // A parent naming this node in its path is not a route, whatever it claims.
    const bool routed = parent != nullptr && parent->advert.routeToRoot &&
                        !parent->advert.pathContains(context->nodeId) &&
                        parent->advert.pathLength < MeshAdvert::MAX_PATH;
    if (routed) {
        next.routeToRoot = true;
        next.depth = static_cast<uint8_t>(parent->advert.depth + 1);
        for (uint8_t index = 0; index < parent->advert.pathLength; ++index) {
            next.path[1 + index] = parent->advert.path[index];
        }
        next.pathLength = static_cast<uint8_t>(1 + parent->advert.pathLength);
        routeSeenAtMs = now;
        context->routedAtMs = now;
        // A different path is a different route even if a route never went away.
        if (!hadRoute || !next.samePathAs(context->advert)) ++context->routeEpoch;
    }
    hadRoute = routed;
    next.childCount = context->advert.childCount;
    context->advert = next;
}
