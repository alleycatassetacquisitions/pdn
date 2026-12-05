#include "apps/player-fetch/band-registration.hpp"

#include "alleycat-server/player-provision-codec.hpp"
#include "device/drivers/logger.hpp"

BandRegistration::BandRegistration(RemoteDeviceCoordinator* remoteDeviceCoordinator,
                                   PlayerProvider* playerProvider)
    : remoteDeviceCoordinator(remoteDeviceCoordinator)
    , playerProvider(playerProvider) {
    remoteDeviceCoordinator->setOnApplicationFrame(
    ApplicationFrameKind::DESK_TRANSACTION,
    [this](SerialIdentifier source, const uint8_t* bytes, size_t length) {
        onMessage(source, bytes, length);
    });
}

BandRegistration::~BandRegistration() {
    remoteDeviceCoordinator->setOnApplicationFrame(ApplicationFrameKind::DESK_TRANSACTION, nullptr);
    secureWipe(delivery.data(), delivery.size());
}

void BandRegistration::open() {
    close();
    phase = Phase::JOINING;
}

void BandRegistration::close() {
    if (isCurrent() && phase != Phase::CLOSED && phase != Phase::JOINING &&
        phase != Phase::APPLIED) {
        const DeskTransaction::Header withdrawal{Message::LEAVE, join, 0, 0};
        remoteDeviceCoordinator->deferDeskExit(jack, reinterpret_cast<const uint8_t*>(&withdrawal),
                                               sizeof(withdrawal));
    }
    secureWipe(delivery.data(), delivery.size());
    received = 0;
    session = 0;
    transaction = 0;
    deadline.invalidate();
    joinRetryTimer.invalidate();
    phase = Phase::CLOSED;
}

bool BandRegistration::isCurrent() const {
    return session != 0 && remoteDeviceCoordinator->getJackSession(jack) == session;
}

bool BandRegistration::send(Message message, uint16_t offset) {
    return isCurrent() && DeskTransaction::send(*remoteDeviceCoordinator, jack,
                                                {message, join, transaction, offset});
}

void BandRegistration::fail() {
    close();
    phase = Phase::FAILED;
}

void BandRegistration::sync() {
    if (phase == Phase::CLOSED || phase == Phase::FAILED || phase == Phase::APPLIED) return;
    if (phase != Phase::JOINING && !isCurrent()) {
        if (phase != Phase::WAITING) {
            fail();
            return;
        }
        phase = Phase::JOINING;
        session = 0;
    }
    if (deadline.expired()) {
        fail();
        return;
    }
    if (phase == Phase::JOINING) {
        for (SerialIdentifier candidate : RemoteDeviceCoordinator::HELLO_JACKS) {
            if (remoteDeviceCoordinator->getPeerDeviceType(candidate) != DeviceType::FDN) continue;
            const uint32_t live = remoteDeviceCoordinator->getJackSession(candidate);
            if (live == 0) continue;
            session = live;
            jack = candidate;
            if (++join == 0) ++join;
            if (send(Message::JOIN)) {
                phase = Phase::WAITING;
                joinRetryTimer.setTimer(JOIN_RETRY_MS);
            }
            return;
        }
    } else if (phase == Phase::WAITING && joinRetryTimer.expired()) {
        // The FDN can finish HELLO after this PDN. A retry names the same opt-in.
        if (send(Message::JOIN)) joinRetryTimer.setTimer(JOIN_RETRY_MS);
    } else if (phase == Phase::OFFERED && send(Message::ACCEPT)) {
        phase = Phase::WAITING_FOR_LOOKUP;
    } else if (phase == Phase::CHUNK_NEEDED &&
               send(Message::PULL, static_cast<uint16_t>(received))) {
        phase = Phase::CHUNK_IN_FLIGHT;
    }
}

bool BandRegistration::hasAttempt() const {
    return phase != Phase::CLOSED && phase != Phase::JOINING && phase != Phase::WAITING;
}

bool BandRegistration::hasFailed() const { return phase == Phase::FAILED; }

void BandRegistration::onMessage(SerialIdentifier source, const uint8_t* bytes, size_t length) {
    DeskTransaction::Header header{};
    if (phase == Phase::CLOSED || phase == Phase::FAILED || phase == Phase::APPLIED ||
        source != jack || !isCurrent() || deadline.expired() ||
        !DeskTransaction::read(bytes, length, header) || header.join != join ||
        header.transaction == 0)
        return;
    const size_t count = length - sizeof(header);
    if (phase == Phase::WAITING && header.message == Message::OFFER && count == 0 &&
        header.offset == 0) {
        transaction = header.transaction;
        phase = Phase::OFFERED;
        deadline.setTimer(18000);
        return;
    }
    if (header.transaction != transaction) return;
    if (header.message == Message::FAILED && count == 0) {
        fail();
    } else if (phase == Phase::WAITING_FOR_LOOKUP && header.message == Message::READY &&
               count == 0 && header.offset == 0) {
        phase = Phase::CHUNK_NEEDED;
        deadline.setTimer(DeskTransaction::DELIVERY_TIMEOUT_MS);
    } else if (phase == Phase::CHUNK_IN_FLIGHT && header.message == Message::DATA &&
               header.offset == received && count == DeskTransaction::chunkLength(received)) {
        memcpy(delivery.data() + received, bytes + sizeof(header), count);
        received += count;
        phase = received == delivery.size() ? Phase::COMPLETE : Phase::CHUNK_NEEDED;
    }
}

bool BandRegistration::apply() {
    if (phase != Phase::COMPLETE || !isCurrent() || deadline.expired()) return false;
    PlayerProvisionPacket profile{};
    memcpy(&profile, delivery.data() + RECORD_KEY_SIZE, sizeof(profile));
    Player decoded;
    if (!PlayerProvisionCodec::decode(profile, decoded)) {
        LOG_E("BandRegistration", "Invalid profile in desk delivery");
        fail();
        return false;
    }
    playerProvider->getRecordKey()->set(delivery.data());
    Player* player = playerProvider->getPlayer();
    player->applyRegistrationProfile(decoded.getServerPlayerId(), decoded.getServerPlayerName(),
                                     decoded.getRegistrationTeam(),
                                     decoded.getRegistrationAffiliations());
    player->applyRngSeedFromServerPlayerId();
    secureWipe(delivery.data(), delivery.size());
    phase = Phase::APPLIED;
    send(Message::CONFIRM, static_cast<uint16_t>(received));
    return true;
}
