#include "apps/backhaul/backhaul-context.hpp"

void BackhaulContext::advertiseNoRoute() {
    advert = MeshAdvert{};
    advert.nodeId = nodeId;
    advert.frozen = frozen;
    advert.pathLength = 1;
    advert.path[0] = nodeId;
}

uint8_t BackhaulContext::recentFailures() {
    if (recentJoinFailures > 0 && nowMs() - joinFailedAtMs >= timing.failureMemoryMs) {
        recentJoinFailures = 0;
    }
    return recentJoinFailures;
}

uint32_t BackhaulContext::takeParentGapMs() {
    const uint32_t gap = longestParentGapMs;
    longestParentGapMs = 0;
    return gap;
}

bool BackhaulContext::pinIsUsable() const {
    const MeshNeighbor* pinned = neighbors.find(pinnedParent);
    return pinnedParent != 0 && pinned != nullptr && selector.isEligible(*pinned, nodeId, nowMs());
}

bool BackhaulContext::pinHolds() const {
    const MeshNeighbor* pinned = neighbors.find(pinnedParent);
    const bool refused = pinned != nullptr && pinned->failedJoins > 0;
    return pinnedParent != 0 && !refused && nowMs() - routedAtMs < timing.pinFallbackMs;
}
