#pragma once

#include <gtest/gtest.h>
#include <random>

#include "device/drivers/native/native-peer-comms-driver.hpp"
#include "device/drivers/native/native-prefs-driver.hpp"
#include "game/ndn-record-relay.hpp"
#include "utility-tests.hpp"

// Synthetic signer, native tests only. No private key is shipped or provisioned to a PDN.
class ReceiptTestSigner {
public:
    explicit ReceiptTestSigner(unsigned seed) : random(seed) {
        mbedtls_ecp_group_init(&group);
        mbedtls_ecp_point_init(&point);
        mbedtls_mpi_init(&secret);
        EXPECT_EQ(mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_SECP256R1), 0);
        EXPECT_EQ(mbedtls_ecp_gen_keypair(&group, &secret, &point, fill, &random), 0);
    }

    ~ReceiptTestSigner() {
        mbedtls_mpi_free(&secret);
        mbedtls_ecp_point_free(&point);
        mbedtls_ecp_group_free(&group);
    }

    std::string publicHex() {
        uint8_t bytes[65]{};
        size_t count = 0;
        EXPECT_EQ(mbedtls_ecp_point_write_binary(&group, &point, MBEDTLS_ECP_PF_UNCOMPRESSED,
                                                 &count, bytes, sizeof(bytes)), 0);
        EXPECT_EQ(count, sizeof(bytes));
        return hex(bytes, count);
    }

    static std::string hex(const uint8_t* bytes, size_t count) {
        std::string text;
        for (size_t i = 0; i < count; ++i) {
            constexpr char digits[] = "0123456789abcdef";
            text += digits[bytes[i] >> 4];
            text += digits[bytes[i] & 15];
        }
        return text;
    }

    template <class Frame>
    NdnSavedReceipt sign(const Frame& frame, const uint8_t* origin, const uint8_t* ndn) {
        std::string message = "PDN-NDN-SAVED-v1";
        message.append(reinterpret_cast<const char*>(origin), 6);
        message.append(reinterpret_cast<const char*>(ndn), 6);
        message.push_back(static_cast<char>(frame.kind));
        const uint32_t number = frame.recordNumber;
        for (unsigned byte = 0; byte < 4; ++byte) {
            message.push_back(static_cast<char>(number >> (8 * byte)));
        }
        uint8_t contentHash[32]{};
        EXPECT_EQ(mbedtls_sha256(frame.content, sizeof(frame.content), contentHash, 0), 0);
        message.append(reinterpret_cast<const char*>(contentHash), sizeof(contentHash));
        uint8_t digest[32]{};
        EXPECT_EQ(mbedtls_sha256(reinterpret_cast<const uint8_t*>(message.data()), message.size(),
                                 digest, 0), 0);
        mbedtls_mpi r;
        mbedtls_mpi s;
        mbedtls_mpi_init(&r);
        mbedtls_mpi_init(&s);
        EXPECT_EQ(mbedtls_ecdsa_sign(&group, &r, &s, &secret, digest, sizeof(digest), fill, &random), 0);
        NdnSavedReceipt receipt{};
        receipt.seqId = 1;
        receipt.kind = frame.kind;
        receipt.recordNumber = number;
        receipt.contentCrc = crc16(frame.content, sizeof(frame.content));
        EXPECT_EQ(mbedtls_mpi_write_binary(&r, receipt.signature, 32), 0);
        EXPECT_EQ(mbedtls_mpi_write_binary(&s, receipt.signature + 32, 32), 0);
        mbedtls_mpi_free(&s);
        mbedtls_mpi_free(&r);
        return receipt;
    }

private:
    static int fill(void* context, unsigned char* output, size_t size) {
        std::mt19937& generator = *static_cast<std::mt19937*>(context);
        for (size_t i = 0; i < size; ++i) output[i] = static_cast<uint8_t>(generator());
        return 0;
    }

    std::mt19937 random;
    mbedtls_ecp_group group;
    mbedtls_ecp_point point;
    mbedtls_mpi secret;
};

class NdnReceiptTests : public testing::Test {
protected:
    class MarkStorage : public NativePrefsDriver {
    public:
        MarkStorage() : NativePrefsDriver("receipt-storage", {NDN_MATCH_NAMESPACE, CRASH_LOG_NAMESPACE}) {}
        /** Models a flash failure at the local confirmation boundary. */
        size_t write(const std::string& area, const std::string& key,
                     const std::string& value) override {
            if (key == "saved") {
                ++markAttempts;
                if (rejectMark) return 0;
            }
            return NativePrefsDriver::write(area, key, value);
        }
        bool rejectMark = false;
        unsigned markAttempts = 0;
    } storage;

    void SetUp() override {
        SimpleTimer::setPlatformClock(&clock);
        clock.setTime(1000);
        pdn.initialize();
        ndn.initialize();
        pdn.enable();
        ndn.enable();
        ndn.setPacketHandler(PktType::kMatchRecord, collectMatch, this);
        ndn.setPacketHandler(PktType::kCrashRecord, collectCrash, this);
    }

    void TearDown() override {
        NativePeerBroker::getInstance().deliverPackets();
        SimpleTimer::setPlatformClock(nullptr);
    }

    static void collectMatch(const uint8_t*, const uint8_t* data, size_t size, void* self) {
        ASSERT_EQ(size, sizeof(NdnMatchFrame));
        NdnReceiptTests& tests = *static_cast<NdnReceiptTests*>(self);
        std::memcpy(&tests.matchFrame, data, size);
        ++tests.matchOffers;
    }

    static void collectCrash(const uint8_t*, const uint8_t* data, size_t size, void* self) {
        ASSERT_EQ(size, sizeof(NdnCrashFrame));
        std::memcpy(&static_cast<NdnReceiptTests*>(self)->crashFrame, data, size);
    }

    void deliver() {
        NativePeerBroker::getInstance().deliverPackets();
        ndn.exec();
        pdn.exec();
    }

    void receipt(const NdnSavedReceipt& message, size_t length = sizeof(NdnSavedReceipt)) {
        ASSERT_EQ(ndn.sendData(pdn.getMacAddress(), PktType::kRecordAck,
                               reinterpret_cast<const uint8_t*>(&message), length), 0);
        deliver();
    }

    template <class Frame>
    NdnSavedReceipt saveAndSign(const Frame& frame) {
        // A separate synthetic store models the signer's local commit, not a server ACK.
        const std::string bytes(reinterpret_cast<const char*>(frame.content), sizeof(frame.content));
        const std::string key = std::to_string(frame.kind) + "-" + std::to_string(frame.recordNumber);
        if (ndnStorage.write("custody", key, bytes) != bytes.size()) {
            ADD_FAILURE() << "Synthetic NDN save failed";
            return {};
        }
        return signer.sign(frame, pdn.getMacAddress(), ndn.getMacAddress());
    }

    static NdnMatchRecord matchRecord() {
        NdnMatchRecord record{};
        EXPECT_TRUE(UUIDBytes::parse("a0412ea1-e362-4247-9a7a-e2797b939200", record.matchId));
        EXPECT_TRUE(UUIDBytes::parse("a4412ea1-e362-4247-9a7a-e2797b939200", record.hunterId));
        EXPECT_TRUE(UUIDBytes::parse("ab412ea1-e362-4247-9a7a-e2797b939200", record.bountyId));
        record.hunterDrawTimeMs = 220;
        record.bountyDrawTimeMs = 340;
        record.winnerId = record.hunterId;
        return record;
    }

    FakePlatformClock clock;
    NativePeerCommsDriver pdn{"receipt-pdn"};
    NativePeerCommsDriver ndn{"receipt-ndn"};
    NativePrefsDriver ndnStorage{"synthetic-ndn-store", {"custody"}};
    WirelessManager radio{&pdn, nullptr};
    NdnMatchStore matches{storage};
    CrashRecordStore crashes{storage};
    ReceiptTestSigner signer{172};
    NdnMatchFrame matchFrame{};
    NdnCrashFrame crashFrame{};
    unsigned matchOffers = 0;
};

TEST_F(NdnReceiptTests, onlySignedExactReceiptFreesOneSlotAcrossRestart) {
    NdnMatchRecord record = matchRecord();
    for (uint32_t i = 0; i < NdnMatchStore::CAPACITY; ++i) {
        record.hunterDrawTimeMs = 220 + i;
        ASSERT_TRUE(matches.append(record));
    }
    ASSERT_FALSE(matches.append(record));
    const std::string mac = ReceiptTestSigner::hex(ndn.getMacAddress(), 6);
    {
        NdnRecordRelay disabled(radio, matches, crashes, mac, "");
        disabled.sync(false);
        deliver();
        EXPECT_EQ(matchOffers, 0u);
    }
    const std::string key = signer.publicHex();
    NdnSavedReceipt saved{};
    {
        NdnRecordRelay relay(radio, matches, crashes, mac, key);
        relay.sync(true);
        deliver();
        EXPECT_EQ(matchOffers, 0u);
        relay.sync(false);
        deliver();  // Includes radio SEND_SUCCESS; no server/backhaul exists in this fixture.
        ASSERT_EQ(matchFrame.recordNumber, 1u);
        NdnMatchRecord offered{};
        std::memcpy(&offered, matchFrame.content, sizeof(offered));
        EXPECT_EQ(offered.matchId, record.matchId);
        EXPECT_EQ(offered.hunterDrawTimeMs, 220u);
        EXPECT_FALSE(matches.append(record));
        saved = saveAndSign(matchFrame);
        receipt(saved, 8);
        ReceiptTestSigner wrongKey(173);
        receipt(wrongKey.sign(matchFrame, pdn.getMacAddress(), ndn.getMacAddress()));
        uint8_t otherPdn[6] = {2, 4, 5, 6, 7, 8};
        receipt(signer.sign(matchFrame, otherPdn, ndn.getMacAddress()));
        receipt(signer.sign(matchFrame, pdn.getMacAddress(), otherPdn));
        NdnMatchFrame other = matchFrame;
        other.content[17] ^= 1;
        NdnSavedReceipt otherReceipt = signer.sign(other, pdn.getMacAddress(), ndn.getMacAddress());
        otherReceipt.contentCrc = saved.contentCrc;
        receipt(otherReceipt);
        EXPECT_EQ(storage.markAttempts, 0u);
        clock.advance(1501);
        receipt(saved);
        EXPECT_EQ(storage.markAttempts, 0u);
        EXPECT_FALSE(matches.append(record));
        clock.advance(10500);
        relay.sync(false);
        deliver();
        ASSERT_EQ(matchOffers, 2u);
        storage.rejectMark = true;
        receipt(saved);
        EXPECT_EQ(storage.markAttempts, 1u);
        EXPECT_FALSE(matches.append(record));
    }
    NdnMatchStore reopened(storage);
    NdnRecordRelay afterBoot(radio, reopened, crashes, mac, key);
    afterBoot.sync(false);
    deliver();
    ASSERT_EQ(matchFrame.recordNumber, 1u);
    EXPECT_EQ(matchOffers, 3u);
    storage.rejectMark = false;
    receipt(saved);
    receipt(saved);
    EXPECT_EQ(storage.markAttempts, 2u);
    NdnMatchStore reopenedAfterCommit(storage);
    EXPECT_TRUE(reopenedAfterCommit.append(record));
    EXPECT_FALSE(reopenedAfterCommit.append(record));
    uint32_t head = 0;
    ASSERT_TRUE(reopenedAfterCommit.readPending(head, record));
    EXPECT_EQ(head, 2u);
    EXPECT_EQ(record.hunterDrawTimeMs, 221u);
    afterBoot.sync(false);
    deliver();
    EXPECT_EQ(matchFrame.recordNumber, 2u);
    receipt(saved);
    EXPECT_EQ(storage.markAttempts, 2u);
}

TEST_F(NdnReceiptTests, crashUsesRetainedCodecAndIndependentDurableMark) {
    CrashRecord crash{};
    crash.timestamp = 380;
    crash.resetReason = 4;
    std::strcpy(crash.commitHash, "12345678");
    ASSERT_TRUE(crashes.append(crash));
    ASSERT_EQ(storage.write(CRASH_LOG_NAMESPACE, "sentSeq", "1"), 1u);
    NdnRecordRelay relay(radio, matches, crashes, ReceiptTestSigner::hex(ndn.getMacAddress(), 6),
                         signer.publicHex());
    relay.sync(false);
    deliver();
    ASSERT_EQ(crashFrame.recordNumber, 1u);
    EXPECT_EQ(crashFrame.kind, static_cast<uint8_t>(SavedRecordKind::CRASH));
    NdnCrashRecord offered{};
    std::memcpy(&offered, crashFrame.content, sizeof(offered));
    EXPECT_EQ(offered.crashNumber, 1u);
    EXPECT_EQ(offered.timestamp, 380u);
    EXPECT_STREQ(offered.commitHash, "12345678");
    receipt(saveAndSign(crashFrame));
    const CrashRecordStore afterBoot(storage);
    uint32_t pending = 0;
    EXPECT_FALSE(afterBoot.readPending(pending, crash));
    EXPECT_EQ(afterBoot.getSentSequence(), 1u);
    EXPECT_TRUE(afterBoot.readRecord(1, crash));
}
