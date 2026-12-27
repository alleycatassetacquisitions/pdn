#include "registration/pdn-link.hpp"

#include <cstring>

#include "device/device-type.hpp"
#include "device/drivers/logger.hpp"
#include "utils/http-date.hpp"
#include "utils/simple-timer.hpp"

#define TAG "PDN_LINK"

PdnLink::PdnLink(HWSerialWrapper* jack, PeerCommsInterface* peerComms)
    : jack(jack)
    , peerComms(peerComms) {
    parser.setHelloFrameHandler([this](const HelloPayload& hello) { onHello(hello); });
    jack->setByteCallback([this](uint8_t byte) { parser.feed(&byte, 1); });
    peerComms->setPacketHandler(
    PktType::kPdnPlayerState,
    [](const uint8_t* source, const uint8_t* data, const size_t length, void* self) {
        static_cast<PdnLink*>(self)->onReply(source, data, length);
    },
    this);
    jack->listenOn(wiring);
}

PdnLink::~PdnLink() {
    jack->setByteCallback(nullptr);
    peerComms->clearPacketHandler(PktType::kPdnPlayerState);
}

void PdnLink::loop(uint32_t nowMs) {
    if (heardHello) {
        heardHello = false;
        heardAtMs = nowMs;
    } else if (present && nowMs - heardAtMs > PDN_SILENCE_MS) {
        LOG_I(TAG, "PDN unplugged");
        present = false;
        pdn = {};
        // It most likely comes back the same way.
        listenOn(wiring, nowMs);
    }
    if (!present) {
        if (nowMs - listeningSinceMs >= LISTEN_MS && jack->wiringCount() > 1) {
            listenOn((wiring + 1) % jack->wiringCount(), nowMs);
        }
        return;
    }
    if (nowMs - helloAtMs >= HELLO_MS) {
        helloAtMs = nowMs;
        sayHello();
    }
    const uint32_t interval = offered.empty() && pdn.isKnown ? WATCH_MS : ASK_MS;
    if (askNow || nowMs - askedAtMs >= interval) {
        askNow = false;
        askedAtMs = nowMs;
        ask();
    }
}

void PdnLink::offer(const std::string& code, const std::string& player) {
    if (offered == code && offeredPlayer == player) return;
    offered = code;
    offeredPlayer = player;
    askNow = true;
}

void PdnLink::onHello(const HelloPayload& hello) {
    // The jack can loop this station's own frames back.
    if (hello.deviceType != static_cast<uint8_t>(DeviceType::PDN)) return;
    heardHello = true;
    if (present && std::memcmp(pdn.mac.data(), hello.source, pdn.mac.size()) == 0) return;
    pdn = {};
    std::memcpy(pdn.mac.data(), hello.source, pdn.mac.size());
    present = true;
    askNow = true;
    jack->startSending();
    LOG_I(TAG, "PDN %02x:%02x:%02x:%02x:%02x:%02x plugged in, wiring %u", pdn.mac[0], pdn.mac[1],
          pdn.mac[2], pdn.mac[3], pdn.mac[4], pdn.mac[5], static_cast<unsigned>(wiring));
}

void PdnLink::onReply(const uint8_t* fromMac, const uint8_t* data, size_t length) {
    PdnPlayerStatePayload reply;
    if (length != sizeof(reply)) return;
    std::memcpy(&reply, data, sizeof(reply));
    if (reply.version != STATION_PROTOCOL_VERSION) return;
    if (!present || std::memcmp(pdn.mac.data(), fromMac, pdn.mac.size()) != 0) return;
    switch (reply.state) {
        case PdnPlayerState::NO_PLAYER:
            pdn.isKnown = true;
            pdn.code.clear();
            break;
        case PdnPlayerState::HAS_PLAYER:
            pdn.code.assign(reply.code, PLAYER_CODE_LENGTH);
            pdn.isKnown = isPlayerCode(pdn.code.c_str());
            if (!pdn.isKnown) pdn.code.clear();
            break;
        // Neither: it cannot take a player now, on another screen or waiting on a typed code's
        // player. Ask again.
        case PdnPlayerState::NOT_READY:
        default:
            pdn.isKnown = false;
            pdn.code.clear();
            break;
    }
}

void PdnLink::listenOn(size_t nextWiring, uint32_t nowMs) {
    wiring = nextWiring;
    listeningSinceMs = nowMs;
    parser.requestReset();
    jack->listenOn(wiring);
}

void PdnLink::sayHello() {
    HelloPayload hello = {};
    std::memcpy(hello.source, peerComms->getMacAddress(), sizeof(hello.source));
    hello.deviceType = static_cast<uint8_t>(DeviceType::LDN);
    for (const uint8_t byte : encodeHelloFrame(hello))
        jack->print(static_cast<char>(byte));
}

void PdnLink::ask() {
    StationQueryPayload query = {};
    query.version = STATION_PROTOCOL_VERSION;
    const bool isGiving = offered.size() == PLAYER_CODE_LENGTH;
    if (isGiving) {
        std::memcpy(query.code, offered.data(), PLAYER_CODE_LENGTH);
        PlatformClock* clock = SimpleTimer::getPlatformClock();
        const int64_t now = clock != nullptr ? clock->unixMilliseconds() : 0;
        if (isValidUtcUnixMs(now)) query.utcUnixMs = now;
    }
    std::string frame(reinterpret_cast<const char*>(&query), sizeof(query));
    if (isGiving) frame += offeredPlayer;
    peerComms->sendData(pdn.mac.data(), PktType::kStationQuery,
                        reinterpret_cast<const uint8_t*>(frame.data()), frame.size());
}
