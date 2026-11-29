#pragma once

#include "state/state-machine.hpp"
#include "apps/data-pet/data-pet-config.hpp"
#include "apps/data-pet/data-pet-session.hpp"
#include "device/fdn.hpp"
#include "wireless/node-link.hpp"

/**
 * DataPet FDN app: a creature that lives on the DataPet server and visits this FDN when
 * its player cables in. The FDN simulates nothing (D1); it sends what the player does and
 * draws what the server answers. See docs/data-pet/FIRMWARE_PLAN.md for the flow.
 */
class DataPet : public StateMachine {
public:
    /** @p link answers the PDNs' node-link hellos; main.cpp routes kNodeLink packets to it. */
    DataPet(FDN* fdn, const DataPetServerConfig& serverConfig, NodeLinkHost* link);
    ~DataPet();

    void populateStateMap() override;

private:
    DataPetSession session;
    RemoteDeviceCoordinator* remoteDeviceCoordinator;
};
