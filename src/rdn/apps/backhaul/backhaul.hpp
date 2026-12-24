#pragma once

#include <cstddef>
#include <cstdint>

#include "state/state-machine.hpp"
#include "apps/backhaul/backhaul-context.hpp"

/** The RDN's mounted app: beats, hears beats, and runs the tree states. */
class BackhaulApp : public StateMachine {
public:
    /** `context` must have its drivers, node id and clock set and must outlive the app. */
    explicit BackhaulApp(BackhaulContext* context);

    /** Stops hearing beats before the context can go away. */
    ~BackhaulApp() override;

    /** Builds the five states and the edges between them. Edge order is priority. */
    void populateStateMap() override;

    /** Starts hearing beats, then enters the boot state. */
    void onStateMounted(Device* device) override;

    /** Runs the current state, then beats if one is due. */
    void onStateLoop(Device* device) override;

    /** Stops hearing beats and leaves the parent, so a dismounted app holds no link. */
    void onStateDismounted(Device* device) override;

private:
    void onBeat(const uint8_t* source, const uint8_t* data, size_t length);

    BackhaulContext* context;
    bool listening = false;
    uint32_t lastBeatAtMs = 0;
    bool loggedRoute = false;
};
