#pragma once

#include <atomic>

/** The accepted HELLO timestamp shared by one jack's watchdog and frame writer. */
class HelloLiveness {
public:
    /** Sets the jack's silent-link window in milliseconds. */
    explicit HelloLiveness(unsigned long silentLinkMs)
        : silentLinkMs(silentLinkMs) {}

    /** Records a single accepted receive timestamp. */
    void observe(unsigned long receivedAt) { lastHelloMs.store(receivedAt); }

    /** Matches the link rule: the last tick inside the window is still live. */
    bool isLiveAt(unsigned long now) const { return now - lastHelloMs.load() <= silentLinkMs; }

private:
    const unsigned long silentLinkMs;
    std::atomic<unsigned long> lastHelloMs{0};
};
