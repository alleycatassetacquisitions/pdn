#pragma once

struct DrawTiming {
    unsigned long penaltyMs;
    unsigned long penalizedTimeMs;
};

constexpr DrawTiming calculateDrawTiming(unsigned long measuredTimeMs, int earlyPresses) {
    const unsigned long penaltyMs = 75UL * earlyPresses;
    return {penaltyMs, measuredTimeMs + penaltyMs};
}

enum class DrawStatus : unsigned char { VALID, TIMEOUT, MISSING };

struct DrawInput {
    DrawStatus status;
    long effectiveTimeMs;

    /** Apply the boost to an already penalized time. A valid draw can finish below zero. */
    constexpr DrawInput(DrawStatus drawStatus, unsigned long penalizedTimeMs, unsigned long boostMs)
        : status(drawStatus)
        , effectiveTimeMs(static_cast<long>(penalizedTimeMs) - static_cast<long>(boostMs)) {}
};

enum class DrawComparison {
    FIRST_FASTER,
    SECOND_FASTER,
    TIE,
    FIRST_TIMED_OUT,
    SECOND_TIMED_OUT,
    BOTH_TIMED_OUT,
    INCOMPLETE
};

constexpr DrawComparison compareDraws(DrawInput first, DrawInput second) {
    if (first.status == DrawStatus::MISSING || second.status == DrawStatus::MISSING)
        return DrawComparison::INCOMPLETE;
    if (first.status == DrawStatus::TIMEOUT)
        return second.status == DrawStatus::TIMEOUT ? DrawComparison::BOTH_TIMED_OUT
                                                    : DrawComparison::FIRST_TIMED_OUT;
    if (second.status == DrawStatus::TIMEOUT) return DrawComparison::SECOND_TIMED_OUT;
    if (first.effectiveTimeMs == second.effectiveTimeMs) return DrawComparison::TIE;
    return first.effectiveTimeMs < second.effectiveTimeMs ? DrawComparison::FIRST_FASTER
                                                          : DrawComparison::SECOND_FASTER;
}
