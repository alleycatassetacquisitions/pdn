#pragma once

/** A per-PDN UTC gate, used before handing a PIN to the HTTP client. */
class PinTimeSource {
public:
    enum class Status { WAITING, READY, UNAVAILABLE };
    /** Releases the consumer and its receive slot. */
    virtual ~PinTimeSource() = default;

    /** Reuse a trusted clock or start a bounded attempt while ESP-NOW is available. */
    virtual Status start() = 0;
    /** Advances the attempt's retry/deadline timers. */
    virtual Status progress() = 0;
    /** Rechecks current authorization without starting another radio exchange. */
    virtual bool isTrustedNow() = 0;
    /** Ends the outstanding challenge without discarding an established clock. */
    virtual void cancel() = 0;
};
