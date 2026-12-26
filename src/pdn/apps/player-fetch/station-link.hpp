#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

#include "device/remote-device-coordinator.hpp"
#include "device/wireless-manager.hpp"
#include "game/player-provider.hpp"

/**
 * The PDN's side of a registration station (LDN): answers whether this PDN has a
 * player, and takes a player code as if it had been typed. Only the station on
 * this PDN's cable is heard. Everything runs on the main loop.
 */
class StationLink {
public:
    /** Takes a four-digit code; false when it cannot be taken now. */
    using CodeHandler = std::function<bool(const char* code)>;

    /** All three must outlive the link. */
    StationLink(WirelessManager* wirelessManager, RemoteDeviceCoordinator* coordinator,
                PlayerProvider* playerProvider);
    /** Stops hearing stations. */
    ~StationLink();
    /** The packet handler holds this object's address. */
    StationLink(const StationLink&) = delete;
    /** The packet handler holds this object's address. */
    StationLink& operator=(const StationLink&) = delete;

    /** Set while the Pairing Code screen is up, the only time a code is taken; null otherwise. */
    void setCodeHandler(CodeHandler handler) { codeHandler = std::move(handler); }

private:
    void onQuery(const uint8_t* fromMac, const uint8_t* data, size_t length);

    WirelessManager* wirelessManager;
    RemoteDeviceCoordinator* coordinator;
    PlayerProvider* playerProvider;
    CodeHandler codeHandler;
};
