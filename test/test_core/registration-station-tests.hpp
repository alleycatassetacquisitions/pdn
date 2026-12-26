#pragma once

#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <map>
#include <string>

#include <pb_decode.h>
#include <pb_encode.h>

#include "rdn-backhaul-tests.hpp"
#include "rdn-config-tests.hpp"
#include "registration/registration-station.hpp"

// The registration station over a fake reader and broker session: what it tells
// Mission Control about a band, and what it does with the answer.

namespace RegistrationStationTest {

/** A reader whose band and faults the test sets. */
class FakeNfc : public NfcInterface {
public:
    /** Always answering. */
    bool isReady() override { return true; }
    /** As the test set it. */
    NfcTag getTag() override { return tag; }
    /** Not used by the station. */
    bool readPages(uint8_t, PageData&) override { return false; }
    /** Not used by the station. */
    bool writePage(uint8_t, const Page&) override { return false; }
    /** The block's contents, unless a fault is due. */
    bool readBlock(uint8_t block, PageData& data, const Key&) override {
        ++reads;
        // The driver ends a scan under way before it reads, which can find another band.
        if (take(swapOnRead)) place(9);
        if (tag.uidLength == 0 || take(failReads)) return false;
        data = blocks[block];
        return true;
    }
    /** Stores the block, unless a fault is due. */
    bool writeBlock(uint8_t block, const PageData& data, const Key&) override {
        ++writes;
        if (tag.uidLength == 0 || take(failWrites)) return false;
        blocks[block] = data;
        if (take(swapAfterWrite)) swapOnRead = 1;
        // The write lands but its answer is lost.
        return !take(loseWriteAnswers);
    }

    /** Puts a band on the reader, holding `record`. */
    void place(uint8_t id, const BandRecord& record = {}) {
        tag = {};
        tag.uid = {0x8B, 0x33, 0x54, id};
        tag.uidLength = 4;
        tag.sak = 0x18;
        blocks.clear();
        if (!record.code.empty()) blocks[BandRecord::BLOCK] = record.encode();
    }
    /** Takes the band away. */
    void lift() { tag = {}; }

    NfcTag tag;
    std::map<uint8_t, PageData> blocks;
    int failReads = 0;
    int failWrites = 0;
    int loseWriteAnswers = 0;
    int swapOnRead = 0;
    int swapAfterWrite = 0;
    int reads = 0;
    int writes = 0;

private:
    static bool take(int& count) {
        if (count == 0) return false;
        --count;
        return true;
    }
};

/** A station on node 7, online, in RdnConfigTest's event unless told otherwise. */
struct Rig {
    FakeNfc nfc;
    RdnFakeMqtt mqtt;
    RdnConfigTest::Rig node;
    RegistrationStation station;
    uint32_t now = 1000;

    /** Connects the broker session and sets the event. */
    explicit Rig(bool withEvent = true)
        : station(configOf()) {
        if (withEvent) node.keeper.receive(RdnConfigTest::encode(RdnConfigTest::fullMessage()));
        mqtt.start({});
        mqtt.connect();
        run();
        mqtt.published.clear();
    }

    /** What the station is built from. */
    RegistrationStation::Config configOf() {
        RegistrationStation::Config config;
        config.nfc = &nfc;
        config.mqtt = &mqtt;
        config.node = &node.keeper;
        config.nodeId = 7;
        config.bootCount = 3;
        return config;
    }

    /** Runs long enough for every retry. */
    void run() {
        for (int i = 0; i < 200; i++)
            station.loop(now += 10);
    }

    /** The newest message on `topic`, decoded; false when there is none. */
    template <typename MESSAGE>
    bool newest(const std::string& topic, const pb_msgdesc_t* fields, MESSAGE& message) {
        for (size_t i = mqtt.published.size(); i-- > 0;) {
            if (mqtt.published[i].topic != topic) continue;
            EXPECT_FALSE(mqtt.published[i].retain);
            const std::string& payload = mqtt.published[i].payload;
            message = {};
            pb_istream_t stream = pb_istream_from_buffer(
            reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
            return pb_decode(&stream, fields, &message);
        }
        return false;
    }
    /** Messages sent on the results topic. */
    size_t resultCount() {
        size_t count = 0;
        for (const auto& message : mqtt.published) {
            if (message.topic == "mc/ldn/registration/07/result") ++count;
        }
        return count;
    }
    /** The newest scan. */
    alleycat_rdn_BandScan scan() {
        alleycat_rdn_BandScan message = alleycat_rdn_BandScan_init_zero;
        EXPECT_TRUE(newest("mc/ldn/registration/07/scan", alleycat_rdn_BandScan_fields, message));
        return message;
    }
    /** The newest result. */
    alleycat_rdn_RegistrationResult result() {
        alleycat_rdn_RegistrationResult message = alleycat_rdn_RegistrationResult_init_zero;
        EXPECT_TRUE(
        newest("mc/ldn/registration/07/result", alleycat_rdn_RegistrationResult_fields, message));
        return message;
    }
    /** Delivers an apply, as Mission Control sends it. */
    bool apply(uint32_t scanId, const char* code, bool writePdn = false) {
        alleycat_rdn_RegistrationApply message = alleycat_rdn_RegistrationApply_init_zero;
        message.scan_id = scanId;
        std::strncpy(message.player_code, code, sizeof(message.player_code) - 1);
        message.write_pdn = writePdn;
        return send(message);
    }
    /** Delivers a request to make the band blank, as Mission Control sends it. */
    bool clear(uint32_t scanId) {
        alleycat_rdn_RegistrationApply message = alleycat_rdn_RegistrationApply_init_zero;
        message.scan_id = scanId;
        message.clear_band = true;
        return send(message);
    }
    /** Delivers any apply. */
    bool send(const alleycat_rdn_RegistrationApply& message) {
        std::array<uint8_t, alleycat_rdn_RegistrationApply_size> buffer{};
        pb_ostream_t stream = pb_ostream_from_buffer(buffer.data(), buffer.size());
        EXPECT_TRUE(pb_encode(&stream, alleycat_rdn_RegistrationApply_fields, &message));
        return station.receive(
        std::string(reinterpret_cast<const char*>(buffer.data()), stream.bytes_written));
    }
    /** What the band on the reader holds. */
    BandRecord held() { return BandRecord::decode(nfc.blocks[BandRecord::BLOCK]); }
};

/** `code` in RdnConfigTest's event. */
inline BandRecord current(const char* code) {
    return {code, BandRecord::tagOf(RdnConfigTest::EVENT)};
}

}  // namespace RegistrationStationTest

inline void bandRecordRoundTripsAndRejectsDamage() {
    using namespace RegistrationStationTest;
    const BandRecord record = current("0042");
    const NfcInterface::PageData block = record.encode();
    EXPECT_EQ(BandRecord::decode(block), record);
    for (size_t i = 0; i < block.size(); i++) {
        NfcInterface::PageData damaged = block;
        damaged[i] ^= 0x01;
        EXPECT_TRUE(BandRecord::decode(damaged).code.empty()) << "byte " << i;
    }
    EXPECT_TRUE(BandRecord::decode({}).code.empty()) << "a blank band";
    // The place and layout are shared with every other reader of bands, so they are pinned.
    EXPECT_EQ(static_cast<int>(BandRecord::BLOCK), 124) << "the first block of sector 31";
    const NfcInterface::PageData expected = {'A',  'C',  1,    '0',  '0',  '4',  '2',
                                             0x11, 0x11, 0x11, 0x11, 0x22, 0x22, 0x00};
    EXPECT_TRUE(std::equal(expected.begin(), expected.begin() + 14, block.begin()));
}

inline void registrationReportsABandAndItsRemoval() {
    using namespace RegistrationStationTest;
    Rig rig;
    rig.nfc.place(7, current("0042"));
    rig.run();
    const alleycat_rdn_BandScan placed = rig.scan();
    EXPECT_NE(placed.scan_id, 0u);
    ASSERT_EQ(placed.band_id.size, 4);
    EXPECT_EQ(placed.band_id.bytes[3], 7);
    EXPECT_STREQ(placed.band_code, "0042");
    EXPECT_EQ(placed.band_event_tag.size, 6);
    EXPECT_FALSE(placed.band_unreadable);
    EXPECT_EQ(rig.mqtt.published.size(), 1u) << "one message for one placement";

    rig.nfc.lift();
    rig.run();
    EXPECT_EQ(rig.scan().band_id.size, 0);
    EXPECT_NE(rig.scan().scan_id, placed.scan_id);
}

inline void registrationTellsAnUnreadableBandFromABlankOne() {
    using namespace RegistrationStationTest;
    Rig rig;
    rig.nfc.place(1);
    rig.run();
    EXPECT_STREQ(rig.scan().band_code, "");
    EXPECT_FALSE(rig.scan().band_unreadable);

    rig.nfc.place(2, current("0042"));
    rig.nfc.failReads = RegistrationStation::MAX_TRIES;
    rig.run();
    EXPECT_TRUE(rig.scan().band_unreadable);

    rig.nfc.place(3, current("0042"));
    rig.nfc.failReads = 1;
    rig.run();
    EXPECT_STREQ(rig.scan().band_code, "0042") << "one bad read is tried again";
}

inline void registrationWritesThePlayerAndReadsItBack() {
    using namespace RegistrationStationTest;
    Rig rig;
    BandRecord older = current("0042");
    older.eventTag[0] ^= 0xFF;
    rig.nfc.place(7, older);
    rig.run();
    const uint32_t scanId = rig.scan().scan_id;
    ASSERT_TRUE(rig.apply(scanId, "0042"));
    rig.run();
    EXPECT_EQ(rig.result().outcome, alleycat_rdn_RegistrationResult_Outcome_OUTCOME_DONE);
    EXPECT_EQ(rig.result().scan_id, scanId);
    EXPECT_STREQ(rig.result().player_code, "0042");
    EXPECT_EQ(rig.result().band_id.size, 4);
    EXPECT_EQ(rig.held(), current("0042")) << "the same code with this event's tag";

    ASSERT_TRUE(rig.apply(scanId, "0042"));
    rig.run();
    EXPECT_EQ(rig.result().outcome, alleycat_rdn_RegistrationResult_Outcome_OUTCOME_DONE);
    EXPECT_EQ(rig.nfc.writes, 1) << "a band that already holds it is not written again";
}

inline void registrationRetriesAWriteThenGivesUp() {
    using namespace RegistrationStationTest;
    Rig rig;
    rig.nfc.place(7);
    rig.run();
    rig.nfc.loseWriteAnswers = 1;
    ASSERT_TRUE(rig.apply(rig.scan().scan_id, "0042"));
    rig.run();
    EXPECT_EQ(rig.result().outcome, alleycat_rdn_RegistrationResult_Outcome_OUTCOME_DONE);
    EXPECT_EQ(rig.nfc.writes, 1) << "the retry finds the write that landed";

    rig.nfc.failWrites = RegistrationStation::MAX_TRIES;
    ASSERT_TRUE(rig.apply(rig.scan().scan_id, "0043"));
    rig.run();
    EXPECT_EQ(rig.result().outcome,
              alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAND_WRITE_FAILED);
    EXPECT_EQ(rig.held(), current("0042"));
}

inline void registrationNeverWritesToAnotherBand() {
    using namespace RegistrationStationTest;
    Rig rig;
    rig.nfc.place(1);
    rig.run();
    const uint32_t first = rig.scan().scan_id;
    rig.nfc.place(2);
    rig.run();
    ASSERT_TRUE(rig.apply(first, "0042"));
    rig.run();
    EXPECT_EQ(rig.result().outcome, alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAND_REMOVED);
    EXPECT_EQ(rig.result().band_id.size, 0) << "the band there now is not the one asked for";

    // Swapped between the apply and the write.
    ASSERT_TRUE(rig.apply(rig.scan().scan_id, "0042"));
    rig.nfc.place(3);
    rig.run();
    EXPECT_EQ(rig.result().outcome, alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAND_REMOVED);
    EXPECT_EQ(rig.nfc.writes, 0);
}

inline void registrationNoticesABandSwappedDuringARead() {
    using namespace RegistrationStationTest;
    Rig rig;
    rig.nfc.place(1, current("0042"));
    rig.nfc.swapOnRead = 1;
    rig.run();
    EXPECT_EQ(rig.scan().band_id.bytes[3], 9);
    EXPECT_EQ(rig.mqtt.published.size(), 1u) << "no scan pairs one band with another's contents";

    rig.nfc.place(2);
    rig.run();
    ASSERT_TRUE(rig.apply(rig.scan().scan_id, "0042"));
    rig.nfc.swapOnRead = 1;
    rig.run();
    EXPECT_EQ(rig.result().outcome, alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAND_REMOVED);
    EXPECT_EQ(rig.nfc.writes, 0);
}

inline void registrationKeepsWorkingThroughALateApply() {
    using namespace RegistrationStationTest;
    Rig rig;
    rig.nfc.place(1);
    rig.run();
    const uint32_t old = rig.scan().scan_id;

    // While the next band is still being read.
    rig.nfc.place(2, current("0042"));
    rig.nfc.failReads = 1;
    rig.station.loop(rig.now += 10);
    ASSERT_TRUE(rig.apply(old, "0050"));
    rig.run();
    EXPECT_STREQ(rig.scan().band_code, "0042") << "the read was not dropped";

    // While that band is being written.
    rig.nfc.failWrites = 1;
    ASSERT_TRUE(rig.apply(rig.scan().scan_id, "0043"));
    rig.station.loop(rig.now += 10);
    ASSERT_TRUE(rig.apply(old, "0050"));
    rig.run();
    EXPECT_EQ(rig.result().outcome, alleycat_rdn_RegistrationResult_Outcome_OUTCOME_DONE);
    EXPECT_STREQ(rig.result().player_code, "0043");
    EXPECT_EQ(rig.held(), current("0043"));

    // Two answers in one pass are both sent.
    rig.mqtt.published.clear();
    ASSERT_TRUE(rig.apply(old, "0050"));
    ASSERT_TRUE(rig.apply(old, "0051"));
    rig.run();
    EXPECT_EQ(rig.resultCount(), 2u);
}

inline void registrationRefusesWhatItCannotWrite() {
    using namespace RegistrationStationTest;
    Rig rig;
    rig.nfc.place(7);
    rig.run();
    ASSERT_TRUE(rig.apply(rig.scan().scan_id, "42"));
    rig.run();
    EXPECT_EQ(rig.result().outcome, alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAD_REQUEST);
    EXPECT_FALSE(rig.station.receive("\xFF\xFF\xFF"));

    Rig noEvent(false);
    noEvent.nfc.place(7);
    noEvent.run();
    ASSERT_TRUE(noEvent.apply(noEvent.scan().scan_id, "0042"));
    noEvent.run();
    EXPECT_EQ(noEvent.result().outcome, alleycat_rdn_RegistrationResult_Outcome_OUTCOME_NO_EVENT);
    EXPECT_EQ(rig.nfc.writes + noEvent.nfc.writes, 0);
}

inline void registrationCatchesUpAfterTheBrokerDrops() {
    using namespace RegistrationStationTest;
    Rig rig;
    rig.nfc.place(7);
    rig.run();
    const uint32_t scanId = rig.scan().scan_id;
    ASSERT_TRUE(rig.apply(scanId, "0042"));
    rig.mqtt.connected = false;
    rig.run();
    rig.mqtt.published.clear();
    rig.mqtt.connect();
    rig.run();
    EXPECT_EQ(rig.result().outcome, alleycat_rdn_RegistrationResult_Outcome_OUTCOME_DONE);
    EXPECT_EQ(rig.scan().scan_id, scanId) << "the same placement, told again";
    EXPECT_STREQ(rig.scan().band_code, "0042");
}

inline void registrationClearsABand() {
    using namespace RegistrationStationTest;
    Rig rig(false);
    rig.nfc.place(7, current("0042"));
    rig.nfc.blocks[BandRecord::BLOCK + 1].fill(0x5A);
    const auto before = rig.nfc.blocks;
    rig.run();
    const uint32_t scanId = rig.scan().scan_id;
    ASSERT_STREQ(rig.scan().band_code, "0042");

    ASSERT_TRUE(rig.clear(scanId));
    rig.run();
    EXPECT_EQ(rig.result().outcome, alleycat_rdn_RegistrationResult_Outcome_OUTCOME_DONE)
    << "it needs no event";
    EXPECT_EQ(rig.result().scan_id, scanId);
    EXPECT_STREQ(rig.result().player_code, "");
    auto expected = before;
    expected[BandRecord::BLOCK] = NfcInterface::PageData{};
    EXPECT_EQ(rig.nfc.blocks, expected) << "only the player's block changes";

    // The same placement, told again.
    rig.mqtt.published.clear();
    rig.mqtt.connected = false;
    rig.run();
    rig.mqtt.connect();
    rig.run();
    EXPECT_EQ(rig.scan().scan_id, scanId);
    EXPECT_STREQ(rig.scan().band_code, "");
    EXPECT_EQ(rig.scan().band_event_tag.size, 0);
}

inline void registrationWritesAPlayerToAClearedBand() {
    using namespace RegistrationStationTest;
    Rig rig;
    rig.nfc.place(7, current("0042"));
    rig.run();
    ASSERT_TRUE(rig.clear(rig.scan().scan_id));
    rig.run();
    const NfcTag cleared = rig.nfc.tag;
    rig.nfc.lift();
    rig.run();
    rig.nfc.tag = cleared;
    rig.run();
    EXPECT_EQ(rig.scan().band_id.size, 4);
    EXPECT_STREQ(rig.scan().band_code, "");
    EXPECT_FALSE(rig.scan().band_unreadable);

    ASSERT_TRUE(rig.apply(rig.scan().scan_id, "0043"));
    rig.run();
    EXPECT_EQ(rig.result().outcome, alleycat_rdn_RegistrationResult_Outcome_OUTCOME_DONE);
    EXPECT_EQ(rig.held(), current("0043"));
}

inline void registrationNeverClearsAnotherBand() {
    using namespace RegistrationStationTest;
    constexpr auto REMOVED = alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAND_REMOVED;
    Rig rig;
    rig.nfc.place(1, current("0042"));
    rig.run();
    const uint32_t first = rig.scan().scan_id;

    // Swapped between the clear and the write, then a clear for the band that left.
    ASSERT_TRUE(rig.clear(first));
    rig.nfc.place(2, current("0043"));
    rig.run();
    EXPECT_EQ(rig.result().outcome, REMOVED);
    ASSERT_TRUE(rig.clear(first));
    rig.run();
    EXPECT_EQ(rig.result().outcome, REMOVED);
    EXPECT_EQ(rig.resultCount(), 2u);
    EXPECT_EQ(rig.held(), current("0043"));

    // Lifted between the clear and the write, then a clear of the empty reader.
    ASSERT_TRUE(rig.clear(rig.scan().scan_id));
    rig.nfc.lift();
    rig.run();
    EXPECT_EQ(rig.result().outcome, REMOVED);
    ASSERT_TRUE(rig.clear(rig.scan().scan_id));
    rig.run();
    EXPECT_EQ(rig.result().outcome, REMOVED);
    EXPECT_EQ(rig.resultCount(), 4u);
    EXPECT_EQ(rig.nfc.writes, 0);
}

inline void registrationIsNotFooledByABlankBandDuringAClear() {
    using namespace RegistrationStationTest;
    // The blank band that takes its place before the write, or before the read-back.
    for (int FakeNfc::* swap : {&FakeNfc::swapOnRead, &FakeNfc::swapAfterWrite}) {
        Rig rig;
        rig.nfc.place(1, current("0042"));
        rig.run();
        const uint32_t scanId = rig.scan().scan_id;
        ASSERT_TRUE(rig.clear(scanId));
        rig.nfc.*swap = 1;
        rig.run();
        EXPECT_EQ(rig.nfc.tag.uid[3], 9) << "the swap happened";
        EXPECT_EQ(rig.resultCount(), 1u);
        EXPECT_EQ(rig.result().scan_id, scanId);
        EXPECT_EQ(rig.result().outcome,
                  alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAND_REMOVED);
        EXPECT_EQ(rig.nfc.writes, swap == &FakeNfc::swapAfterWrite ? 1 : 0);
    }
}

inline void registrationRetriesAClearThenGivesUp() {
    using namespace RegistrationStationTest;
    Rig rig;
    rig.nfc.place(7, current("0042"));
    rig.run();
    const uint32_t scanId = rig.scan().scan_id;
    rig.nfc.failWrites = RegistrationStation::MAX_TRIES;
    ASSERT_TRUE(rig.clear(scanId));
    rig.run();
    EXPECT_EQ(rig.result().outcome,
              alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAND_WRITE_FAILED);
    EXPECT_STREQ(rig.result().player_code, "");
    EXPECT_EQ(rig.nfc.writes, static_cast<int>(RegistrationStation::MAX_TRIES));
    EXPECT_EQ(rig.held(), current("0042"));

    // Delivered twice, before and during the write.
    rig.mqtt.published.clear();
    rig.nfc.failWrites = 1;
    ASSERT_TRUE(rig.clear(scanId));
    ASSERT_TRUE(rig.clear(scanId));
    rig.station.loop(rig.now += 10);
    ASSERT_TRUE(rig.clear(scanId));
    rig.run();
    EXPECT_EQ(rig.resultCount(), 1u);
    EXPECT_EQ(rig.result().outcome, alleycat_rdn_RegistrationResult_Outcome_OUTCOME_DONE);
    EXPECT_TRUE(rig.held().code.empty());
}

inline void registrationRefusesAClearWithAPlayer() {
    using namespace RegistrationStationTest;
    Rig rig;
    rig.nfc.place(7, current("0042"));
    rig.run();
    alleycat_rdn_RegistrationApply clear = alleycat_rdn_RegistrationApply_init_zero;
    clear.scan_id = rig.scan().scan_id;
    clear.clear_band = true;
    alleycat_rdn_RegistrationApply withCode = clear;
    std::strcpy(withCode.player_code, "0042");
    alleycat_rdn_RegistrationApply withPdn = clear;
    withPdn.write_pdn = true;
    alleycat_rdn_RegistrationApply withPlayer = clear;
    withPlayer.player.size = 1;
    size_t sent = 0;
    for (const auto& message : {withCode, withPdn, withPlayer}) {
        ASSERT_TRUE(rig.send(message));
        rig.run();
        EXPECT_EQ(rig.resultCount(), ++sent);
        EXPECT_EQ(rig.result().outcome,
                  alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAD_REQUEST);
    }
    EXPECT_EQ(rig.nfc.writes, 0);
    EXPECT_EQ(rig.held(), current("0042"));
}
