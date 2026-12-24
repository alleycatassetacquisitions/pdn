#pragma once

#include <cstdint>
#include <string>

/**
 * A wall clock kept by asking a time server over the network (SNTP). The clock
 * is UTC. Nothing here handles a server whose time jumps: the server is taken
 * to be right for as long as the device runs.
 */
class TimeSyncInterface {
public:
    /** Lets a driver stop asking through this pointer. */
    virtual ~TimeSyncInterface() = default;

    /**
     * Starts asking `server`, an IPv4 address in text, in place of any server
     * asked before. Empty stops asking; a clock already set keeps running.
     * False when the client could not be started.
     */
    virtual bool setServer(const std::string& server) = 0;

    /** Asks again now instead of at the next interval, as after the route to the server changed. */
    virtual void syncNow() = 0;

    /** True once the server has set the clock since boot. */
    virtual bool isSynced() = 0;

    /** Milliseconds since the server last answered. 0 before the first answer. */
    virtual uint32_t millisSinceSync() = 0;

    /** UTC now, in milliseconds since 1970. 0 before the first answer. */
    virtual uint64_t utcMs() = 0;
};
