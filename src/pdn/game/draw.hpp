#pragma once

constexpr unsigned long earlyPressPenaltyMs(int presses) { return 75UL * presses; }

enum class DrawStatus { VALID, TIMEOUT, MISSING };

struct DrawInput {
    DrawStatus status;
    long effectiveTimeMs;

    /** Apply the boost to an already penalized time. A valid draw can finish below zero. */
    constexpr DrawInput(DrawStatus drawStatus, unsigned long penalizedTimeMs, unsigned long boostMs)
        : status(drawStatus)
        , effectiveTimeMs(static_cast<long>(penalizedTimeMs) - static_cast<long>(boostMs)) {}
};

enum class DrawComparison { FIRST, SECOND, TIE, BOTH_TIMED_OUT, INCOMPLETE };

constexpr DrawComparison compareDraws(DrawInput first, DrawInput second) {
    if (first.status == DrawStatus::MISSING || second.status == DrawStatus::MISSING)
        return DrawComparison::INCOMPLETE;
    if (first.status == DrawStatus::TIMEOUT)
        return second.status == DrawStatus::TIMEOUT ? DrawComparison::BOTH_TIMED_OUT
                                                    : DrawComparison::SECOND;
    if (second.status == DrawStatus::TIMEOUT) return DrawComparison::FIRST;
    if (first.effectiveTimeMs == second.effectiveTimeMs) return DrawComparison::TIE;
    return first.effectiveTimeMs < second.effectiveTimeMs ? DrawComparison::FIRST
                                                          : DrawComparison::SECOND;
}
