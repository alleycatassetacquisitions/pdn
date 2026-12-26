#pragma once

#include "state/state-machine.hpp"
#include "apps/player-fetch/player-fetch-states.hpp"
#include "apps/pdn-app-ids.hpp"
#include "device/wireless-manager.hpp"
#include "game/player-provider.hpp"

class FirmwareUpdateManager;
class StationLink;

/** Standalone registration app using the protobuf device player API. */
class PlayerFetchApp : public StateMachine {
public:
    /** @p firmwareUpdateManager may be null to skip the hold-to-update state, and @p stationLink
     * null to take codes from the buttons only. */
    PlayerFetchApp(WirelessManager* wirelessManager, FirmwareUpdateManager* firmwareUpdateManager,
                   PlayerProvider* playerProvider, StationLink* stationLink = nullptr);
    /** @copydoc StateMachine::~StateMachine */
    ~PlayerFetchApp() override;

    /** Registers PlayerFetch states and transitions. */
    void populateStateMap() override;

private:
    WirelessManager* wirelessManager = nullptr;
    FirmwareUpdateManager* firmwareUpdateManager = nullptr;
    PlayerProvider* playerProvider = nullptr;
    StationLink* stationLink = nullptr;
};
