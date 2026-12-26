#include "apps/player-fetch/station-link.hpp"

#include <algorithm>
#include <cstring>

#include "device/drivers/logger.hpp"
#include "utils/http-date.hpp"
#include "utils/simple-timer.hpp"

static const char TAG[] = "StationLink";

StationLink::StationLink(WirelessManager* wirelessManager, RemoteDeviceCoordinator* coordinator,
                         PlayerProvider* playerProvider)
    : wirelessManager(wirelessManager)
    , coordinator(coordinator)
    , playerProvider(playerProvider) {
    wirelessManager->setEspNowPacketHandler(
    PktType::kStationQuery,
    [](const uint8_t* source, const uint8_t* data, const size_t length, void* self) {
        static_cast<StationLink*>(self)->onQuery(source, data, length);
    },
    this);
}

StationLink::~StationLink() { wirelessManager->clearEspNowPacketHandler(PktType::kStationQuery); }

void StationLink::onQuery(const uint8_t* fromMac, const uint8_t* data, size_t length) {
    StationQueryPayload query;
    if (length < sizeof(query) || length > sizeof(query) + STATION_PLAYER_MAX_BYTES) return;
    std::memcpy(&query, data, sizeof(query));
    if (query.version != STATION_PROTOCOL_VERSION) return;
    // Anyone in range can send one. The cable is what says it is meant for this PDN.
    if (!coordinator->isStationOnCable(fromMac)) return;

    if (query.code[0] != '\0' && playerHandler && !playerProvider->hasRegistrationPin()) {
        char code[PLAYER_CODE_LENGTH + 1] = {};
        std::memcpy(code, query.code, PLAYER_CODE_LENGTH);
        const bool isCode = std::all_of(code, code + PLAYER_CODE_LENGTH,
                                        [](char digit) { return digit >= '0' && digit <= '9'; });
        const std::string player(reinterpret_cast<const char*>(data) + sizeof(query),
                                 length - sizeof(query));
        if (isCode && playerHandler(code, player)) {
            LOG_I(TAG, "station gave this PDN player %s", code);
            // A PDN otherwise learns the time from the server it now has no need to reach.
            PlatformClock* clock = SimpleTimer::getPlatformClock();
            if (clock != nullptr && isValidUtcUnixMs(query.utcUnixMs)) {
                clock->setUnixMilliseconds(query.utcUnixMs);
            }
        } else {
            LOG_W(TAG, "station's player %s not taken", code);
        }
    }

    PdnPlayerStatePayload reply = {};
    reply.version = STATION_PROTOCOL_VERSION;
    // The code, not the player: a PDN starts up with a random player id, and
    // that one must never be reported. A typed code counts once its player is here.
    if (playerProvider->hasRegistrationPin() && playerProvider->hasPlayer()) {
        reply.state = PdnPlayerState::HAS_PLAYER;
        std::memcpy(reply.code, playerProvider->getRegistrationPin(), PLAYER_CODE_LENGTH);
    } else {
        const bool canTake = playerHandler && !playerProvider->hasRegistrationPin();
        reply.state = canTake ? PdnPlayerState::NO_PLAYER : PdnPlayerState::NOT_READY;
    }
    wirelessManager->sendEspNowData(fromMac, PktType::kPdnPlayerState,
                                    reinterpret_cast<const uint8_t*>(&reply), sizeof(reply));
}
