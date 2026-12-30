#pragma once

/** Only a missing spare page or incompatible format justifies losing stored records. */
template <typename Initialize, typename Erase>
[[nodiscard]] int initializeStorage(Initialize initialize, Erase erase, int noFreePages,
                                    int newVersionFound) {
    const int status = initialize();
    if (status != noFreePages && status != newVersionFound) return status;

    const int eraseStatus = erase();
    return eraseStatus == 0 ? initialize() : eraseStatus;
}
