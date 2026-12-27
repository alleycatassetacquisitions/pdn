#pragma once

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "apps/player-fetch/player-fetch-states.hpp"
#include "apps/player-fetch/station-link.hpp"
#include "rdc-hello-tests.hpp"
#include "registration-station-tests.hpp"
#include "registration/pdn-link.hpp"

// A registration station and a PDN, both real, over a simulated cable and radio:
// how the station learns what the PDN holds and gives it a player code.

namespace StationPdnTest {

/** One end of a two-radio air. Frames arrive as they are sent. */
class Radio : public PeerCommsInterface {
public:
    /** A radio with an address ending in `id`. */
    explicit Radio(uint8_t id)
        : mac({0x02, 0, 0, 0, 0, id}) {}
    /** Delivers to the other radio, when both are on and it is the one addressed. */
    int sendData(const uint8_t* dst, PktType type, const uint8_t* data,
                 const size_t length) override {
        if (type == PktType::kStationQuery && length > sizeof(StationQueryPayload)) {
            players.emplace_back(reinterpret_cast<const char*>(data) + sizeof(StationQueryPayload),
                                 length - sizeof(StationQueryPayload));
        }
        if (!isOn || isMuted || other == nullptr || !other->isOn) return -1;
        if (std::memcmp(dst, other->mac.data(), 6) == 0)
            other->hear(mac.data(), type, data, length);
        return 0;
    }
    /** Hands a frame to its handler, if there is one. */
    void hear(const uint8_t* source, PktType type, const uint8_t* data, size_t length) {
        const auto handler = handlers.find(type);
        if (handler == handlers.end()) return;
        handler->second.first(source, data, length, handler->second.second);
    }
    /** Keeps the handler for hear(). */
    void setPacketHandler(PktType type, PacketCallback callback, void* ctx) override {
        handlers[type] = {std::move(callback), ctx};
    }
    /** Forgets the handler. */
    void clearPacketHandler(PktType type) override { handlers.erase(type); }
    /** Not used here. */
    const uint8_t* getGlobalBroadcastAddress() override { return mac.data(); }
    /** This radio's address. */
    uint8_t* getMacAddress() override { return mac.data(); }
    /** Turns the radio on or off. */
    void setPeerCommsState(PeerCommsState state) override {
        isOn = state == PeerCommsState::ENABLED;
    }
    /** Whether it is on. */
    PeerCommsState getPeerCommsState() override {
        return isOn ? PeerCommsState::ENABLED : PeerCommsState::DISABLED;
    }
    /** Turns it on. */
    void enable() override { isOn = true; }
    /** Turns it off. */
    void disable() override { isOn = false; }

    std::array<uint8_t, 6> mac;
    Radio* other = nullptr;
    bool isOn = true;
    /** Loses everything it sends. */
    bool isMuted = false;
    /** Every player it was asked to send, as encoded. */
    std::vector<std::string> players;

private:
    std::map<PktType, std::pair<PacketCallback, void*>> handlers;
};

/** What the server answers for one player: Nova Static, on the Bounty side. */
inline std::string serverPlayer() {
    return std::string("\x0a\x10\x10\x00\x00\x00\x00\x00\x40\x00\x80\x00\x00\x00\x00\x00\x00\x05"
                       "\x22\x0bNova Static"
                       "\x32\x10\x30\x00\x00\x00\x00\x00\x40\x00\x80\x00\x00\x00\x00\x00\x00\x02"
                       "\x3a\x06"
                       "Bounty",
                       57);
}

/** A station's jack with four wirings, of which the cable makes one. */
class StationJack : public NativeSerialDriver {
public:
    StationJack()
        : NativeSerialDriver("station") {}
    /** Both jacks, both ways round. */
    size_t wiringCount() const override { return 4; }
    /** Listens on one wiring without sending. */
    void listenOn(size_t next) override {
        wiring = next;
        isSending = false;
    }
    /** Starts sending on it. */
    void startSending() override { isSending = true; }
    /** Notes a byte sent where no PDN has been heard. */
    void print(char msg) override {
        if (!isSending || wiring != cabled) ++strayBytes;
        NativeSerialDriver::print(msg);
    }
    /** True while the station is on the wiring the cable makes. */
    bool isOnCable() const { return wiring == cabled; }

    size_t cabled = 0;
    size_t wiring = 0;
    bool isSending = false;
    int strayBytes = 0;
};

/** A station with a band on it, and a PDN on its Pairing Code screen in its jack. */
struct Rig {
    FakePlatformClock clock;
    Radio stationRadio{0x51};
    Radio pdnRadio{0x99};
    StationJack stationJack;
    NativeSerialDriver pdnJack{"pdn"};
    bool isPlugged = true;

    testing::NiceMock<MockDevice> device;
    WirelessManager wireless{&pdnRadio, device.mockHttpClient};
    PlayerProvider provider;
    RemoteDeviceCoordinator coordinator;
    StationLink stationLink{&wireless, &coordinator, &provider};
    PinEntryState pinEntry{&provider, &stationLink};
    bool isPairing = true;

    RegistrationStationTest::FakeNfc nfc;
    RdnFakeMqtt mqtt;
    RdnConfigTest::Rig node;
    PdnLink link{&stationJack, &stationRadio};
    RegistrationStation station;

    /** Everything on, plugged together and settled. */
    Rig()
        : station(configOf()) {
        SimpleTimer::setPlatformClock(&clock);
        clock.setTime(1000);
        stationRadio.other = &pdnRadio;
        pdnRadio.other = &stationRadio;
        device.serialManager->setOutputJack(nullptr);
        device.serialManager->setInputJack(&pdnJack);
        ON_CALL(*device.mockDisplay, invalidateScreen()).WillByDefault(Return(device.mockDisplay));
        ON_CALL(*device.mockDisplay, drawText(_, _, _)).WillByDefault(Return(device.mockDisplay));
        ON_CALL(*device.mockDisplay, setGlyphMode(_)).WillByDefault(Return(device.mockDisplay));
        ON_CALL(*device.mockDisplay, renderGlyph(_, _, _))
        .WillByDefault(Return(device.mockDisplay));
        coordinator.setExternalConnectivityTask(true);
        coordinator.initialize(&wireless, device.serialManager, &device);
        pinEntry.onStateMounted(&device);

        node.keeper.receive(RdnConfigTest::encode(RdnConfigTest::fullMessage()));
        mqtt.start({});
        mqtt.connect();
        nfc.place(7);
        run(1000);
    }
    /** Gives the clock back. */
    ~Rig() { SimpleTimer::setPlatformClock(nullptr); }

    /** What the station is built from. */
    RegistrationStation::Config configOf() {
        RegistrationStation::Config config;
        config.nfc = &nfc;
        config.pdn = &link;
        config.mqtt = &mqtt;
        config.node = &node.keeper;
        config.nodeId = 7;
        config.bootCount = 3;
        return config;
    }

    /** Runs both devices, leaving the Pairing Code screen when the PDN would. */
    void run(uint32_t milliseconds) {
        for (uint32_t passed = 0; passed < milliseconds; passed += 10) {
            clock.advance(10);
            if (passed % 20 == 0) coordinator.emitHello();
            if (isPlugged && stationJack.isOnCable()) {
                pumpCable(stationJack, pdnJack);
                pumpCable(pdnJack, stationJack);
            } else {
                stationJack.clearOutput();
                pdnJack.clearOutput();
            }
            coordinator.sync(&device);
            if (isPairing) {
                pinEntry.onStateLoop(&device);
                EXPECT_FALSE(pinEntry.transitionToFetchUser())
                << "a station's player needs no fetch";
                if (pinEntry.transitionToWelcome()) leavePairing();
            }
            station.loop(static_cast<uint32_t>(clock.milliseconds()));
        }
    }
    /** Dismounts the Pairing Code screen, as the next one does. */
    void leavePairing() {
        isPairing = false;
        pinEntry.onStateDismounted(&device);
    }

    /** The newest message on `topic`; false when there is none. */
    template <typename MESSAGE>
    bool newest(const std::string& topic, const pb_msgdesc_t* fields, MESSAGE& message) {
        for (size_t i = mqtt.published.size(); i-- > 0;) {
            if (mqtt.published[i].topic != topic) continue;
            const std::string& payload = mqtt.published[i].payload;
            pb_istream_t stream = pb_istream_from_buffer(
            reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
            return pb_decode(&stream, fields, &message);
        }
        return false;
    }
    /** The newest scan. */
    alleycat_rdn_BandScan scan() {
        alleycat_rdn_BandScan message = alleycat_rdn_BandScan_init_zero;
        EXPECT_TRUE(newest("mc/ldn/registration/07/scan", alleycat_rdn_BandScan_fields, message));
        return message;
    }
    /** The newest result; all zero when none was sent. */
    alleycat_rdn_RegistrationResult result() {
        alleycat_rdn_RegistrationResult message = alleycat_rdn_RegistrationResult_init_zero;
        newest("mc/ldn/registration/07/result", alleycat_rdn_RegistrationResult_fields, message);
        return message;
    }
    /** The newest outcome; OUTCOME_UNKNOWN when none was sent. */
    alleycat_rdn_RegistrationResult_Outcome outcome() { return result().outcome; }
    /** The topics published since the test last cleared them, in order. */
    std::vector<std::string> topics() const {
        std::vector<std::string> names;
        for (const auto& message : mqtt.published)
            names.push_back(message.topic.substr(message.topic.rfind('/') + 1));
        return names;
    }
    /** Takes the band away and forgets what was said before. */
    void clearReader() {
        nfc.lift();
        run(1000);
        ASSERT_EQ(scan().band_id.size, 0);
        ASSERT_EQ(scan().pdn_state, alleycat_rdn_PdnState_PDN_STATE_NO_PLAYER);
        nfc.writes = 0;
        nfc.reads = 0;
    }
    /** Mission Control's answer to the newest scan: this player, on the band and the PDN. */
    void apply(const char* code, const std::string& player = serverPlayer()) {
        applyTo(scan().scan_id, code, player, true);
    }
    /** Any apply. */
    void applyTo(uint32_t scanId, const char* code, const std::string& player, bool writePdn) {
        alleycat_rdn_RegistrationApply message = alleycat_rdn_RegistrationApply_init_zero;
        message.scan_id = scanId;
        std::strncpy(message.player_code, code, sizeof(message.player_code) - 1);
        message.write_pdn = writePdn;
        message.player.size = static_cast<pb_size_t>(player.size());
        std::memcpy(message.player.bytes, player.data(), player.size());
        std::array<uint8_t, alleycat_rdn_RegistrationApply_size> buffer{};
        pb_ostream_t stream = pb_ostream_from_buffer(buffer.data(), buffer.size());
        EXPECT_TRUE(pb_encode(&stream, alleycat_rdn_RegistrationApply_fields, &message));
        EXPECT_TRUE(station.receive(
        std::string(reinterpret_cast<const char*>(buffer.data()), stream.bytes_written)));
    }
    /** The code on the band. */
    std::string bandCode() { return BandRecord::decode(nfc.blocks[BandRecord::BLOCK]).code; }
};

}  // namespace StationPdnTest

inline void stationGivesThePdnItsPlayer() {
    using namespace StationPdnTest;
    Rig rig;
    EXPECT_EQ(rig.scan().pdn_state, alleycat_rdn_PdnState_PDN_STATE_NO_PLAYER);
    ASSERT_EQ(rig.scan().pdn_mac.size, 6);
    EXPECT_EQ(rig.scan().pdn_mac.bytes[5], 0x99);
    const uint32_t scanId = rig.scan().scan_id;

    rig.apply("0042");
    rig.run(1000);
    EXPECT_EQ(rig.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_DONE);
    EXPECT_EQ(rig.bandCode(), "0042");
    EXPECT_STREQ(rig.provider.getRegistrationPin(), "0042");
    EXPECT_FALSE(rig.isPairing);
    ASSERT_TRUE(rig.provider.hasPlayer());
    EXPECT_STREQ(rig.provider.getPlayer()->getServerPlayerName(), "Nova Static");
    EXPECT_FALSE(rig.provider.getPlayer()->isHunter());
    EXPECT_EQ(rig.scan().pdn_state, alleycat_rdn_PdnState_PDN_STATE_HAS_PLAYER);
    EXPECT_STREQ(rig.scan().pdn_code, "0042");
    EXPECT_EQ(rig.scan().scan_id, scanId) << "the band has not moved";

    rig.isPlugged = false;
    rig.run(1000);
    EXPECT_EQ(rig.scan().pdn_state, alleycat_rdn_PdnState_PDN_STATE_ABSENT);
}

/** Another PDN takes the cable: its HELLO, from an address ending in `id`, until `milliseconds`. */
inline void plugInAnotherPdn(StationPdnTest::Rig& rig, uint8_t id, uint32_t milliseconds) {
    rig.isPlugged = false;
    HelloPayload hello = {};
    hello.source[0] = 0x02;
    hello.source[5] = id;
    hello.deviceType = static_cast<uint8_t>(DeviceType::PDN);
    const std::array<uint8_t, HELLO_FRAME_LEN> frame = encodeHelloFrame(hello);
    for (uint32_t passed = 0; passed < milliseconds; passed += 20) {
        deliverFrame(rig.stationJack, std::vector<uint8_t>(frame.begin(), frame.end()));
        rig.run(20);
    }
}

inline void stationGivesASwappedInPdnNothing() {
    using namespace StationPdnTest;
    // Swapped before the apply arrives: the apply names a scan of the PDN that left.
    Rig before;
    const uint32_t scanId = before.scan().scan_id;
    plugInAnotherPdn(before, 0x98, 1000);
    EXPECT_NE(before.scan().scan_id, scanId) << "a new scan for the new PDN";
    before.stationRadio.players.clear();
    before.applyTo(scanId, "0042", serverPlayer(), true);
    plugInAnotherPdn(before, 0x98, 1000);
    EXPECT_EQ(before.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_PDN_REMOVED);
    EXPECT_NE(before.bandCode(), "0042") << "nothing is written";
    EXPECT_TRUE(before.stationRadio.players.empty());

    // Swapped while the band is written: the band keeps its player, the new PDN gets none.
    Rig during;
    during.nfc.failWrites = 1;
    during.apply("0042");
    during.stationRadio.players.clear();
    plugInAnotherPdn(during, 0x98, 1000);
    EXPECT_EQ(during.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_PDN_REMOVED);
    EXPECT_EQ(during.bandCode(), "0042");
    EXPECT_TRUE(during.stationRadio.players.empty());
}

inline void stationFinishesAPdnWhoseAnswerWasLost() {
    using namespace StationPdnTest;
    Rig rig;
    rig.pdnRadio.isMuted = true;
    rig.apply("0042");
    rig.run(1000);
    EXPECT_STREQ(rig.provider.getRegistrationPin(), "0042");
    EXPECT_EQ(rig.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_UNKNOWN);

    // The band is taken away before the PDN is heard again.
    rig.nfc.lift();
    rig.run(1000);
    rig.pdnRadio.isMuted = false;
    rig.run(1000);
    EXPECT_EQ(rig.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_DONE);
    EXPECT_EQ(rig.scan().band_id.size, 0) << "the lifted band is told of afterwards";
}

inline void stationLeavesAPdnWithAPlayerAlone() {
    using namespace StationPdnTest;
    Rig rig;
    // A code typed by hand is not a player until the server has answered.
    rig.provider.setRegistrationPin("0007");
    rig.leavePairing();
    rig.run(2000);
    EXPECT_EQ(rig.scan().pdn_state, alleycat_rdn_PdnState_PDN_STATE_ABSENT);
    ASSERT_TRUE(DevicePlayerCodec::decode(serverPlayer(), *rig.provider.getPlayer()));
    rig.run(2000);
    EXPECT_EQ(rig.scan().pdn_state, alleycat_rdn_PdnState_PDN_STATE_HAS_PLAYER);
    EXPECT_STREQ(rig.scan().pdn_code, "0007");
    rig.apply("0042");
    rig.run(1000);
    EXPECT_EQ(rig.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_PDN_WRITE_FAILED);
    EXPECT_STREQ(rig.provider.getRegistrationPin(), "0007");
}

inline void stationNeedsAPlayerThePdnCanRead() {
    using namespace StationPdnTest;
    Rig rig;
    rig.apply("0042", "");
    rig.run(1000);
    EXPECT_EQ(rig.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAD_REQUEST);
    EXPECT_NE(rig.bandCode(), "0042") << "nothing is written";

    rig.apply("0042", serverPlayer().substr(0, 30));
    rig.run(RegistrationStation::PDN_WRITE_MS + 1000);
    EXPECT_EQ(rig.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_PDN_WRITE_FAILED);
    EXPECT_FALSE(rig.provider.hasRegistrationPin());
    EXPECT_FALSE(rig.provider.hasPlayer());
    EXPECT_TRUE(rig.isPairing) << "still there to take a good one";

    rig.apply("0042");
    rig.run(1000);
    EXPECT_EQ(rig.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_DONE);
}

inline void stationWritesAPdnWithNoBand() {
    using namespace StationPdnTest;
    Rig rig;
    rig.clearReader();
    const uint32_t scanId = rig.scan().scan_id;
    rig.apply("0505");
    rig.run(1000);
    EXPECT_EQ(rig.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_DONE);
    EXPECT_EQ(rig.result().scan_id, scanId);
    EXPECT_EQ(rig.result().band_id.size, 0);
    ASSERT_FALSE(rig.stationRadio.players.empty());
    EXPECT_EQ(rig.stationRadio.players.back(), serverPlayer()) << "passed on unchanged";
    EXPECT_STREQ(rig.provider.getRegistrationPin(), "0505");
    EXPECT_STREQ(rig.provider.getPlayer()->getServerPlayerName(), "Nova Static");
    EXPECT_EQ(rig.nfc.writes + rig.nfc.reads, 0) << "the reader is left alone";
    EXPECT_EQ(rig.scan().scan_id, scanId);
    EXPECT_STREQ(rig.scan().band_code, "") << "no band to have a code";
    EXPECT_STREQ(rig.scan().pdn_code, "0505");
}

inline void stationRefusesWhatItCannotDoWithNoBand() {
    using namespace StationPdnTest;
    Rig rig;
    const uint32_t staleId = rig.scan().scan_id;
    rig.clearReader();
    const uint32_t scanId = rig.scan().scan_id;
    const auto outcomeOf = [&rig](uint32_t id, const char* code, const std::string& player,
                                  bool writePdn) {
        rig.mqtt.published.clear();
        rig.applyTo(id, code, player, writePdn);
        rig.run(500);
        EXPECT_EQ(rig.result().band_id.size, 0);
        return rig.outcome();
    };
    EXPECT_EQ(outcomeOf(scanId, "0505", serverPlayer(), false),
              alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAND_REMOVED);
    EXPECT_EQ(outcomeOf(staleId, "0505", serverPlayer(), true),
              alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAND_REMOVED);
    EXPECT_EQ(outcomeOf(scanId, "0505", "", true),
              alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAD_REQUEST);
    EXPECT_EQ(outcomeOf(scanId, "505", serverPlayer(), true),
              alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAD_REQUEST);
    rig.isPlugged = false;
    rig.run(1000);
    EXPECT_EQ(outcomeOf(scanId, "0505", serverPlayer(), true),
              alleycat_rdn_RegistrationResult_Outcome_OUTCOME_PDN_REMOVED);
    rig.isPlugged = true;
    rig.run(1000);

    // A second station on the same reader and PDN, whose node has no event.
    RdnConfigTest::Rig noEvent;
    RegistrationStation::Config config = rig.configOf();
    config.node = &noEvent.keeper;
    RegistrationStation station(config);
    alleycat_rdn_RegistrationApply message = alleycat_rdn_RegistrationApply_init_zero;
    message.scan_id = (config.bootCount << 16) | 1;
    std::strcpy(message.player_code, "0505");
    message.write_pdn = true;
    message.player.size = 1;
    std::array<uint8_t, alleycat_rdn_RegistrationApply_size> buffer{};
    pb_ostream_t stream = pb_ostream_from_buffer(buffer.data(), buffer.size());
    ASSERT_TRUE(pb_encode(&stream, alleycat_rdn_RegistrationApply_fields, &message));
    rig.mqtt.published.clear();
    ASSERT_TRUE(station.receive(
    std::string(reinterpret_cast<const char*>(buffer.data()), stream.bytes_written)));
    station.loop(static_cast<uint32_t>(rig.clock.milliseconds()));
    EXPECT_EQ(rig.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_NO_EVENT);

    EXPECT_TRUE(rig.stationRadio.players.empty()) << "none of them offers the PDN anything";
    EXPECT_FALSE(rig.provider.hasRegistrationPin());
    EXPECT_EQ(rig.nfc.writes, 0);
}

inline void stationGivesUpOnAPdnWithNoBand() {
    using namespace StationPdnTest;
    Rig unplugged;
    unplugged.clearReader();
    unplugged.pdnRadio.isMuted = true;
    unplugged.apply("0505");
    unplugged.run(500);
    EXPECT_EQ(unplugged.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_UNKNOWN);
    unplugged.isPlugged = false;
    unplugged.run(1000);
    EXPECT_EQ(unplugged.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_PDN_REMOVED);

    Rig silent;
    silent.clearReader();
    silent.pdnRadio.isMuted = true;
    silent.apply("0505");
    silent.run(RegistrationStation::PDN_WRITE_MS - 100);
    EXPECT_EQ(silent.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_UNKNOWN);
    silent.run(200);
    EXPECT_EQ(silent.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_PDN_WRITE_FAILED);
    EXPECT_EQ(silent.nfc.writes + unplugged.nfc.writes, 0);
}

inline void stationAnswersARepeatedPdnApplyOnce() {
    using namespace StationPdnTest;
    Rig rig;
    rig.clearReader();
    rig.pdnRadio.isMuted = true;
    const uint32_t scanId = rig.scan().scan_id;
    rig.mqtt.published.clear();
    rig.applyTo(scanId, "0505", serverPlayer(), true);
    rig.run(300);
    rig.applyTo(scanId, "0505", serverPlayer(), true);
    rig.run(300);
    rig.pdnRadio.isMuted = false;
    rig.run(1000);
    EXPECT_EQ(rig.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_DONE);
    const std::vector<std::string> topics = rig.topics();
    EXPECT_EQ(std::count(topics.begin(), topics.end(), "result"), 1);
}

inline void stationFinishesThePdnBeforeANewBand() {
    using namespace StationPdnTest;
    Rig rig;
    rig.clearReader();
    const uint32_t scanId = rig.scan().scan_id;
    rig.pdnRadio.isMuted = true;
    rig.apply("0505");
    rig.run(300);
    rig.mqtt.published.clear();
    rig.nfc.place(9);
    rig.run(500);
    EXPECT_TRUE(rig.topics().empty()) << "the band waits";
    rig.pdnRadio.isMuted = false;
    rig.run(1000);
    EXPECT_EQ(rig.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_DONE);
    EXPECT_EQ(rig.result().scan_id, scanId);
    EXPECT_EQ(rig.result().band_id.size, 0);
    ASSERT_GE(rig.topics().size(), 2U);
    EXPECT_EQ(rig.topics().front(), "result");
    EXPECT_NE(rig.scan().scan_id, scanId);
    ASSERT_EQ(rig.scan().band_id.size, 4);
    EXPECT_EQ(rig.scan().band_id.bytes[3], 9);
    EXPECT_EQ(rig.nfc.writes, 0) << "the new band does not get the PDN's player";
}

inline void stationPassesOnTheLongestPlayer() {
    using namespace StationPdnTest;
    Rig rig;
    // An unknown field (15, bytes) fills it up, as one from a newer server would.
    std::string longest = serverPlayer();
    const size_t filler = STATION_PLAYER_MAX_BYTES - longest.size() - 3;
    longest += "\x7a";
    longest += static_cast<char>(0x80 | (filler & 0x7f));
    longest += static_cast<char>(filler >> 7);
    longest.append(filler, 'x');
    ASSERT_EQ(longest.size(), STATION_PLAYER_MAX_BYTES);
    rig.apply("0042", longest);
    rig.run(1000);
    EXPECT_EQ(rig.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_DONE);
    EXPECT_STREQ(rig.provider.getPlayer()->getServerPlayerName(), "Nova Static");
}

inline void pdnTakesTheTimeWithItsPlayer() {
    using namespace StationPdnTest;
    Rig rig;
    const auto give = [&rig](int64_t utcUnixMs) {
        StationQueryPayload query = {};
        query.version = STATION_PROTOCOL_VERSION;
        std::memcpy(query.code, "0042", PLAYER_CODE_LENGTH);
        query.utcUnixMs = utcUnixMs;
        const std::string frame =
        std::string(reinterpret_cast<const char*>(&query), sizeof(query)) + serverPlayer();
        rig.pdnRadio.hear(rig.stationRadio.mac.data(), PktType::kStationQuery,
                          reinterpret_cast<const uint8_t*>(frame.data()), frame.size());
        EXPECT_TRUE(rig.provider.hasPlayer());
    };
    constexpr int64_t NOW = MIN_VALID_UTC_UNIX_MS + 12345;
    give(NOW);
    EXPECT_EQ(rig.clock.unixMilliseconds(), NOW);
    rig.provider.clear();
    give(0);
    EXPECT_EQ(rig.clock.unixMilliseconds(), NOW) << "a station that does not know the time";
}

inline void stationReportsAPdnThatLeavesOrNeverAnswers() {
    using namespace StationPdnTest;
    Rig rig;
    // Updating its firmware, say: no player, and no screen to take one on.
    rig.leavePairing();
    rig.run(2000);
    EXPECT_EQ(rig.scan().pdn_state, alleycat_rdn_PdnState_PDN_STATE_ABSENT);
    rig.apply("0042");
    rig.run(1000);
    EXPECT_EQ(rig.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_UNKNOWN);
    rig.isPlugged = false;
    rig.run(1000);
    EXPECT_EQ(rig.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_PDN_REMOVED);
    EXPECT_EQ(rig.bandCode(), "0042") << "the band is written first";

    rig.isPlugged = true;
    rig.run(1000);
    rig.apply("0042");
    rig.run(RegistrationStation::PDN_WRITE_MS + 1000);
    EXPECT_EQ(rig.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_PDN_WRITE_FAILED);

    // The code is offered only while an apply is under way.
    rig.isPairing = true;
    rig.pinEntry.onStateMounted(&rig.device);
    rig.run(3000);
    EXPECT_FALSE(rig.provider.hasRegistrationPin());
}

inline void pdnTakesACodeOnlyFromTheStationOnItsCable() {
    using namespace StationPdnTest;
    Rig rig;
    StationQueryPayload query = {};
    query.version = STATION_PROTOCOL_VERSION;
    std::memcpy(query.code, "0042", PLAYER_CODE_LENGTH);
    const auto hearFrom = [&](const std::array<uint8_t, 6>& mac) {
        const std::string frame =
        std::string(reinterpret_cast<const char*>(&query), sizeof(query)) + serverPlayer();
        rig.pdnRadio.hear(mac.data(), PktType::kStationQuery,
                          reinterpret_cast<const uint8_t*>(frame.data()), frame.size());
        return rig.provider.hasRegistrationPin();
    };
    EXPECT_FALSE(hearFrom({0x02, 0, 0, 0, 0, 0x52})) << "a station somewhere else";
    query.version = STATION_PROTOCOL_VERSION + 1;
    EXPECT_FALSE(hearFrom(rig.stationRadio.mac));
    query.version = STATION_PROTOCOL_VERSION;
    query.code[3] = 'x';
    EXPECT_FALSE(hearFrom(rig.stationRadio.mac)) << "not four digits";
    query.code[3] = '2';
    rig.isPlugged = false;
    rig.run(1000);
    EXPECT_FALSE(hearFrom(rig.stationRadio.mac)) << "unplugged";
    rig.isPlugged = true;
    rig.run(600);
    EXPECT_TRUE(hearFrom(rig.stationRadio.mac));
}

inline void stationFindsAPdnOnAnyWiring() {
    using namespace StationPdnTest;
    Rig rig;
    for (const size_t cabled : {1, 2, 3, 0}) {
        rig.isPlugged = false;
        rig.run(1000);
        ASSERT_EQ(rig.scan().pdn_state, alleycat_rdn_PdnState_PDN_STATE_ABSENT);
        EXPECT_FALSE(rig.stationJack.isSending) << "nobody to send to";
        rig.stationJack.cabled = cabled;
        rig.isPlugged = true;
        rig.run(1000);
        EXPECT_EQ(rig.scan().pdn_state, alleycat_rdn_PdnState_PDN_STATE_NO_PLAYER) << cabled;
        rig.run(2000);
        EXPECT_EQ(rig.stationJack.wiring, cabled) << "it stays where the PDN is";
    }
    EXPECT_EQ(rig.stationJack.strayBytes, 0) << "it never drives a line before hearing a PDN there";
    rig.apply("0042");
    rig.run(1000);
    EXPECT_EQ(rig.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_DONE);
}

inline void pdnOpensNoLinkToAStation() {
    using namespace StationPdnTest;
    Rig rig;
    int changes = 0;
    rig.coordinator.setChainChangeCallback([&changes]() { ++changes; });
    for (int i = 0; i < 200; i++) {
        rig.run(10);
        ASSERT_EQ(rig.coordinator.getJackStatus(SerialIdentifier::INPUT_JACK),
                  JackStatus::DISCONNECTED);
    }
    EXPECT_EQ(changes, 0);
    EXPECT_EQ(rig.coordinator.getChainRole(), ChainRole::STANDALONE);
    EXPECT_TRUE(rig.coordinator.isStationOnCable(rig.stationRadio.mac.data()));
}

inline void stationLeavesThePdnAloneWhenItClearsABand() {
    using namespace StationPdnTest;
    Rig rig;
    rig.apply("0042");
    alleycat_rdn_RegistrationApply message = alleycat_rdn_RegistrationApply_init_zero;
    message.scan_id = rig.scan().scan_id;
    message.clear_band = true;
    std::array<uint8_t, 32> buffer{};
    pb_ostream_t stream = pb_ostream_from_buffer(buffer.data(), buffer.size());
    ASSERT_TRUE(pb_encode(&stream, alleycat_rdn_RegistrationApply_fields, &message));
    // It takes the place of the write that asked for the PDN, which has not begun.
    ASSERT_TRUE(rig.station.receive(
    std::string(reinterpret_cast<const char*>(buffer.data()), stream.bytes_written)));
    rig.run(3000);
    EXPECT_EQ(rig.outcome(), alleycat_rdn_RegistrationResult_Outcome_OUTCOME_DONE);
    EXPECT_STREQ(rig.result().player_code, "");
    EXPECT_TRUE(rig.isPairing) << "the PDN was given nothing";
    EXPECT_EQ(rig.scan().pdn_state, alleycat_rdn_PdnState_PDN_STATE_NO_PLAYER);
}
