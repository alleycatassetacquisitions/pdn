#pragma once

#include "device/drivers/platform-clock.hpp"
#include "device/drivers/logger.hpp"

class SimpleTimer {
public:
    SimpleTimer() = default;

    static void setPlatformClock(PlatformClock* platformClock) {
        clock = platformClock;
    }

    static PlatformClock* getPlatformClock() {
        return clock;
    }

    void updateTime(){
        if (clock == nullptr) {
            now = 0;
            return;
        }
        now = clock->milliseconds();
    }
    
    unsigned long getElapsedTime()
    {
        updateTime();
        return now - start;
    }
    
    bool expired()
    {
        if(running) {
            return duration < getElapsedTime();
        }
    
        return false;
    }
    
    bool isRunning() {
        return running;
    }
    
    void invalidate()
    {
        duration = 0;
        running = false;
    }
    
    void setTimer(unsigned long timerDelay)
    {
        running = true;
        duration = timerDelay;
        updateTime();
        start = now;
    }

    /** Absolute monotonic deadline of a running timer, for an asynchronous writer. */
    unsigned long getDeadline() const { return start + duration; }

    /** Inclusive boundary check for a deadline shared with an asynchronous writer. */
    bool hasReachedDeadline() { return running && getElapsedTime() >= duration; }

    unsigned long now = 0;

private:

    bool running = false;
    unsigned long start = 0;
    unsigned long duration = 0;
    static PlatformClock* clock;
};
