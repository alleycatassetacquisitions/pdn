#pragma once

#include <cstdint>

/** One decision per prompt. A held button must not carry into the next prompt. */
class StorageRecovery {
public:
    enum class Action { WAIT, RESTART, CONFIRM, CANCEL, ERASE };

    /** A new prompt starts disarmed, including when buttons are down at power-on. */
    explicit StorageRecovery(bool confirming, uint32_t now)
        : confirming(confirming)
        , openedAt(now) {}

    /** Poll with the number of pressed recovery buttons and monotonic milliseconds. */
    Action sample(unsigned pressed, uint32_t now) {
        if (confirming && now - openedAt >= CONFIRM_WINDOW_MS) return Action::CANCEL;
        if (pressed != previous) {
            previous = pressed;
            changedAt = now;
        }
        const uint32_t elapsed = now - changedAt;
        if (pressed == 0 && elapsed >= RELEASE_MS) {
            if (gesture == Gesture::SINGLE) return confirming ? Action::CANCEL : Action::RESTART;
            gesture = Gesture::READY;
        }
        if (gesture == Gesture::LOCKED) return Action::WAIT;
        if (pressed == 1 && gesture == Gesture::READY && elapsed >= RELEASE_MS) {
            gesture = Gesture::SINGLE;
        }
        if (pressed == 2) {
            // Releasing an interrupted chord one button at a time is not a tap.
            gesture = Gesture::CHORD;
            if (elapsed >= (confirming ? CONFIRM_HOLD_MS : RESET_HOLD_MS)) {
                return confirming ? Action::ERASE : Action::CONFIRM;
            }
        }
        return Action::WAIT;
    }

private:
    enum class Gesture { LOCKED, READY, SINGLE, CHORD };
    static constexpr uint32_t RELEASE_MS = 60;
    static constexpr uint32_t RESET_HOLD_MS = 10000;
    static constexpr uint32_t CONFIRM_HOLD_MS = 2000;
    static constexpr uint32_t CONFIRM_WINDOW_MS = 20000;
    const bool confirming;
    const uint32_t openedAt;
    Gesture gesture = Gesture::LOCKED;
    unsigned previous = 0;
    uint32_t changedAt = openedAt;
};
