#pragma once

#include <cstdint>

/** @return The oldest sequence number the ring can still hold. */
constexpr uint32_t oldestRecordNumber(uint32_t newest, uint32_t capacity) {
    return newest > capacity ? newest - capacity + 1 : 1;
}

/**
 * Finds the first readable record above @p mark still in the ring. A gap does
 * not advance the mark. On failure, @p number is unchanged.
 */
template <class ReadRecord>
bool findLowestReadableRecord(uint32_t mark, uint32_t newest, uint32_t capacity,
                              uint32_t& number, ReadRecord&& readRecord) {
    if (mark >= newest) {
        return false;
    }
    const uint32_t oldest = oldestRecordNumber(newest, capacity);
    for (uint32_t candidate = mark + 1 < oldest ? oldest : mark + 1;
         candidate != 0 && candidate <= newest; ++candidate) {
        if (readRecord(candidate)) {
            number = candidate;
            return true;
        }
    }
    return false;
}
