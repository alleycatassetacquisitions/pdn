#pragma once

#include "wireless/pin-time-source.hpp"

/** Native simulator uses in-process HTTP fixtures, never a real PIN endpoint. */
class NativePinTime final : public PinTimeSource {
public:
    /** @copydoc PinTimeSource::start */
    Status start() override { return Status::READY; }
    /** @copydoc PinTimeSource::progress */
    Status progress() override { return Status::READY; }
    /** @copydoc PinTimeSource::isTrustedNow */
    bool isTrustedNow() override { return true; }
    /** @copydoc PinTimeSource::cancel */
    void cancel() override {}
};
