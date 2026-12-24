#include "apps/backhaul/backhaul.hpp"

#include "apps/backhaul/backhaul-states.hpp"
#include "apps/rdn-app-ids.hpp"
#include "device/drivers/logger.hpp"

#define TAG "BACKHAUL"

const char* backhaulStateName(int stateId) {
    switch (stateId) {
        case BackhaulStateId::ROOT: return "root";
        case BackhaulStateId::SEEK: return "seeking";
        case BackhaulStateId::JOIN: return "joining";
        case BackhaulStateId::CHILD: return "child";
        default: return "boot";
    }
}

BackhaulApp::BackhaulApp(BackhaulContext* context)
    : StateMachine(BACKHAUL_APP_ID)
    , context(context) {}

BackhaulApp::~BackhaulApp() {
    if (listening) context->peerComms->clearPacketHandler(PktType::kRdnBeat);
}

void BackhaulApp::populateStateMap() {
    auto* boot = new BackhaulBootState(context);
    auto* root = new BackhaulRootState(context);
    auto* seek = new BackhaulSeekState(context);
    auto* join = new BackhaulJoinState(context);
    auto* child = new BackhaulChildState(context);
    const auto wired = [this]() { return context->isWired(); };

    boot->addTransition(wired, root);
    boot->addTransition([boot]() { return boot->hasListened(); }, seek);

    root->addTransition([this]() { return !context->isWired(); }, seek);

    seek->addTransition(wired, root);
    seek->addTransition([seek]() { return seek->hasCandidate(); }, join);

    join->addTransition(wired, root);
    join->addTransition([join]() { return join->hasJoined(); }, child);
    join->addTransition([join]() { return join->hasFailed(); }, seek);

    child->addTransition(wired, root);
    child->addTransition([child]() { return child->hasLostParent(); }, seek);
    child->addTransition([child]() { return child->hasBetterParent(); }, join);

    stateMap.push_back(boot);
    stateMap.push_back(root);
    stateMap.push_back(seek);
    stateMap.push_back(join);
    stateMap.push_back(child);
}

void BackhaulApp::onStateMounted(Device* device) {
    context->peerComms->setPacketHandler(
    PktType::kRdnBeat,
    [](const uint8_t* source, const uint8_t* data, size_t length, void* self) {
        static_cast<BackhaulApp*>(self)->onBeat(source, data, length);
    },
    this);
    listening = true;
    // Far enough back that the first pass beats.
    lastBeatAtMs = context->nowMs() - context->timing.beatIntervalMs;
    StateMachine::onStateMounted(device);
    context->stateId = getCurrentState()->getStateId();
}

void BackhaulApp::onStateLoop(Device* device) {
    StateMachine::onStateLoop(device);
    // Set here, once, for whichever state is current: neither depends on the state.
    context->advert.childCount = context->mesh->getChildCount();
    context->advert.frozen = context->frozen;
    const int stateId = getCurrentState()->getStateId();
    if (stateId != context->stateId || context->hasRoute() != loggedRoute) {
        context->stateId = stateId;
        loggedRoute = context->hasRoute();
        LOG_I(TAG, "%s parent %u depth %u route %d", backhaulStateName(stateId), context->parentId,
              context->advert.depth, loggedRoute ? 1 : 0);
    }
    const uint32_t now = context->nowMs();
    if (now - lastBeatAtMs < context->timing.beatIntervalMs) return;
    lastBeatAtMs = now;
    uint8_t frame[MeshAdvert::MAX_ENCODED_SIZE];
    const size_t length = context->advert.encode(frame);
    if (context->peerComms->sendData(context->peerComms->getGlobalBroadcastAddress(),
                                     PktType::kRdnBeat, frame, length) == 0) {
        ++context->beatsSent;
    } else {
        ++context->beatsRefused;
    }
}

void BackhaulApp::onStateDismounted(Device* device) {
    context->peerComms->clearPacketHandler(PktType::kRdnBeat);
    listening = false;
    StateMachine::onStateDismounted(device);
    context->mesh->leave();
    context->advertiseNoRoute();
    context->stateId = BackhaulStateId::BOOT;
}

void BackhaulApp::onBeat(const uint8_t* source, const uint8_t* data, size_t length) {
    MeshAdvert advert;
    if (!MeshAdvert::decode(data, length, advert) || advert.nodeId == context->nodeId) return;
    context->neighbors.note(source, advert, context->peerComms->getRssiForPeer(source),
                            context->nowMs());
}
