#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>

#include "wireless/pin-time-source.hpp"

class PeerCommsInterface;
class PlatformClock;

/** PDN-only consumer of a proposed NDN time exchange. Owns the receive slot only while waiting. */
class NdnPinTime final : public PinTimeSource {
public:
    static constexpr size_t CHALLENGE_SIZE = 32;
    static constexpr size_t UTC_SIZE = 8;
    static constexpr size_t SIGNATURE_SIZE = 64;
    static constexpr size_t REPLY_SIZE = CHALLENGE_SIZE + UTC_SIZE + SIGNATURE_SIZE;
    static constexpr char SIGNING_DOMAIN[] = "PDN-NDN-TIME-v1";
    using Challenge = std::array<uint8_t, CHALLENGE_SIZE>;
    using Digest = std::array<uint8_t, 32>;
    using FillChallenge = std::function<void(Challenge&)>;
    using Verify = std::function<bool(const Digest&, const uint8_t* signature)>;

    /** An empty verifier refuses bootstrap before taking a radio slot. */
    NdnPinTime(PeerCommsInterface& radio, PlatformClock& clock, FillChallenge random,
               Verify verify);
    /** Releases an active radio subscription. */
    ~NdnPinTime() override;
    /** @copydoc PinTimeSource::start */
    Status start() override;
    /** @copydoc PinTimeSource::progress */
    Status progress() override;
    /** @copydoc PinTimeSource::isTrustedNow */
    bool isTrustedNow() override;
    /** @copydoc PinTimeSource::cancel */
    void cancel() override;

private:
    void sendChallenge();
    void onReply(const uint8_t* data, size_t length);
    bool hasTrustedUtc(unsigned long now);

    PeerCommsInterface& radio;
    PlatformClock& clock;
    FillChallenge random;
    Verify verify;
    Challenge challenge{};
    unsigned long startedAt = 0;
    unsigned long lastSentAt = 0;
    unsigned long acceptedAt = 0;
    int64_t acceptedUtc = 0;
    bool waiting = false;
    bool replyAccepted = false;
};
