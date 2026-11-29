#include "apps/data-pet/data-pet.hpp"
#include "apps/data-pet/states/data-pet-states.hpp"
#include "apps/fdn-app-ids.hpp"

#include <initializer_list>

DataPet::DataPet(FDN* fdn, const DataPetServerConfig& serverConfig, NodeLinkHost* link)
    : StateMachine(DATA_PET_APP_ID)
    , session(serverConfig, link)
    , remoteDeviceCoordinator(fdn->getRemoteDeviceCoordinator()) {
    session.client.attach(fdn->getHttpClient(), fdn->getDeviceId());
}

DataPet::~DataPet() {}

void DataPet::populateStateMap() {
    DataPetSession* s = &session;
    RemoteDeviceCoordinator* rdc = remoteDeviceCoordinator;

    // In DataPetStateId order, so stateMap[id] is the state with that id.
    DataPetState* states[DATA_PET_STATE_COUNT] = {
        new DataPetAttract(s, rdc),
        new DataPetLoading(s, rdc),
        new DataPetHatch(s, rdc),
        new DataPetHome(s, rdc),
        new DataPetMenu(s, rdc),
        new DataPetStats(s, rdc),
        new DataPetPlayGame(s, rdc),
        new DataPetReaction(s, rdc),
        new DataPetEvolve(s, rdc),
        new DataPetMessage(s, rdc, DATA_PET_NOT_REGISTERED, "NOT REGISTERED",
                           "VISIT THE REGISTRATION DESK TO GET YOUR PET!", false),
        new DataPetMessage(s, rdc, DATA_PET_SLEEPING, "ZZZ...", "BACK WHEN THE EVENT OPENS", true),
        new DataPetMessage(s, rdc, DATA_PET_NO_EVENT, "NO EVENT", "PETS WAKE UP WHEN THE EVENT STARTS",
                           false),
        new DataPetMessage(s, rdc, DATA_PET_OFFLINE, "SIGNAL LOST", "TRY AGAIN IN A MINUTE", false),
        new DataPetMessage(s, rdc, DATA_PET_NEEDS_UPDATE, "NO LINK",
                           "WAKE YOUR PDN, OR ASK STAFF FOR AN UPDATE", false),
        new DataPetGoodbye(s, rdc),
    };

    auto link = [&states](int from, std::initializer_list<int> targets) {
        DataPetState* source = states[from];
        for (int target : targets) {
            source->addTransition(new StateTransition(
                [source, target]() { return source->wants(target); }, states[target]));
        }
    };

    link(DATA_PET_ATTRACT, {DATA_PET_LOADING, DATA_PET_NOT_REGISTERED, DATA_PET_NEEDS_UPDATE});
    link(DATA_PET_LOADING, {DATA_PET_HATCH, DATA_PET_HOME, DATA_PET_REACTION, DATA_PET_NOT_REGISTERED,
                            DATA_PET_SLEEPING, DATA_PET_NO_EVENT, DATA_PET_OFFLINE, DATA_PET_GOODBYE});
    link(DATA_PET_HATCH, {DATA_PET_REACTION, DATA_PET_OFFLINE, DATA_PET_GOODBYE});
    link(DATA_PET_HOME, {DATA_PET_MENU, DATA_PET_GOODBYE});
    link(DATA_PET_MENU, {DATA_PET_HOME, DATA_PET_STATS, DATA_PET_PLAY_GAME, DATA_PET_REACTION,
                         DATA_PET_OFFLINE, DATA_PET_GOODBYE});
    link(DATA_PET_STATS, {DATA_PET_MENU, DATA_PET_GOODBYE});
    link(DATA_PET_PLAY_GAME, {DATA_PET_MENU, DATA_PET_REACTION, DATA_PET_OFFLINE, DATA_PET_GOODBYE});
    link(DATA_PET_REACTION, {DATA_PET_EVOLVE, DATA_PET_HOME, DATA_PET_GOODBYE});
    link(DATA_PET_EVOLVE, {DATA_PET_HOME, DATA_PET_GOODBYE});
    for (int message : {DATA_PET_NOT_REGISTERED, DATA_PET_SLEEPING, DATA_PET_NO_EVENT, DATA_PET_OFFLINE,
                        DATA_PET_NEEDS_UPDATE}) {
        link(message, {DATA_PET_GOODBYE});
    }
    link(DATA_PET_GOODBYE, {DATA_PET_ATTRACT});

    for (DataPetState* state : states) {
        stateMap.push_back(state);
    }
}
