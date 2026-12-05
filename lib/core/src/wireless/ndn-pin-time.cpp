#include "wireless/ndn-pin-time.hpp"

#include <cstring>
#include <utility>

#include "device/drivers/logger.hpp"
#include "device/drivers/peer-comms-interface.hpp"
#include "device/drivers/platform-clock.hpp"
#include "utils/sha256.hpp"
#include "utils/utc-clock-range.hpp"

namespace {
constexpr char TAG[] = "NdnPinTime";
constexpr unsigned long WAIT_MS = 3000;
constexpr unsigned long RETRY_MS = 750;
constexpr unsigned long TRUST_MS = 60 * 60 * 1000;
constexpr int64_t MAX_CLOCK_STEP_MS = 2000;
}  // namespace

NdnPinTime::NdnPinTime(PeerCommsInterface& radio, PlatformClock& clock, FillChallenge random,
                       Verify verify)
    : radio(radio)
    , clock(clock)
    , random(std::move(random))
    , verify(std::move(verify)) {}

NdnPinTime::~NdnPinTime() { cancel(); }

PinTimeSource::Status NdnPinTime::start() {
    cancel();
    if (hasTrustedUtc(clock.milliseconds())) return Status::READY;
    if (!verify || radio.getPeerCommsState() != PeerCommsState::ENABLED) {
        LOG_E(TAG, "Time verifier or peer radio unavailable");
        return Status::UNAVAILABLE;
    }
    random(challenge);
    startedAt = clock.milliseconds();
    waiting = true;
    radio.setPacketHandler(
    PktType::kNdnTimeReply,
    [](const uint8_t*, const uint8_t* data, size_t length, void* context) {
        static_cast<NdnPinTime*>(context)->onReply(data, length);
    },
    this);
    sendChallenge();
    return Status::WAITING;
}

void NdnPinTime::sendChallenge() {
    lastSentAt = clock.milliseconds();
    radio.sendData(radio.getGlobalBroadcastAddress(), PktType::kNdnTimeRequest, challenge.data(),
                   challenge.size());
}

PinTimeSource::Status NdnPinTime::progress() {
    if (replyAccepted) {
        cancel();
        return hasTrustedUtc(clock.milliseconds()) ? Status::READY : Status::UNAVAILABLE;
    }
    if (!waiting) return Status::UNAVAILABLE;
    const unsigned long now = clock.milliseconds();
    if (now - startedAt >= WAIT_MS) {
        LOG_E(TAG, "No authenticated UTC reply before deadline");
        cancel();
        return Status::UNAVAILABLE;
    }
    if (now - lastSentAt >= RETRY_MS) sendChallenge();
    return Status::WAITING;
}

void NdnPinTime::cancel() {
    if (waiting) radio.clearPacketHandler(PktType::kNdnTimeReply);
    waiting = false;
    replyAccepted = false;
}

bool NdnPinTime::isTrustedNow() { return hasTrustedUtc(clock.milliseconds()); }

bool NdnPinTime::hasTrustedUtc(unsigned long now) {
    const unsigned long elapsed = now - acceptedAt;
    if (acceptedUtc == 0 || elapsed >= TRUST_MS) return false;
    const int64_t observed = clock.unixMilliseconds();
    const int64_t expected = acceptedUtc + static_cast<int64_t>(elapsed);
    if (observed < expected - MAX_CLOCK_STEP_MS || observed > expected + MAX_CLOCK_STEP_MS) {
        acceptedUtc = 0;
        return false;
    }
    return true;
}

void NdnPinTime::onReply(const uint8_t* data, size_t length) {
    if (!waiting || replyAccepted || length != REPLY_SIZE ||
        clock.milliseconds() - startedAt >= WAIT_MS ||
        std::memcmp(data, challenge.data(), challenge.size()) != 0) {
        return;
    }
    uint64_t unixMs = 0;
    for (size_t i = 0; i < UTC_SIZE; ++i) {
        unixMs = (unixMs << 8) | data[CHALLENGE_SIZE + i];
    }
    if (unixMs > MAX_VALID_UTC_UNIX_MS || unixMs < MIN_VALID_UTC_UNIX_MS) return;

    constexpr size_t SIGNED_SIZE = CHALLENGE_SIZE + UTC_SIZE;
    Sha256 hash;
    hash.update(reinterpret_cast<const uint8_t*>(SIGNING_DOMAIN), sizeof(SIGNING_DOMAIN));
    hash.update(data, SIGNED_SIZE);
    uint8_t digestBytes[SHA256_DIGEST_SIZE];
    hash.finish(digestBytes);
    Digest digest;
    std::memcpy(digest.data(), digestBytes, digest.size());
    if (!verify(digest, data + SIGNED_SIZE)) return;
    acceptedAt = clock.milliseconds();
    if (acceptedAt - startedAt >= WAIT_MS) return;
    acceptedUtc = static_cast<int64_t>(unixMs);
    clock.setUnixMilliseconds(acceptedUtc);
    replyAccepted = true;
}
