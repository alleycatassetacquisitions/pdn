#pragma once

#include <gtest/gtest.h>
#include <fstream>
#include <map>
#include "checkin/checkin-command.hpp"
#include <random>

#include "device/drivers/native/native-peer-comms-driver.hpp"
#include "device/drivers/native/native-prefs-driver.hpp"
#include "game/ndn-record-relay.hpp"
#include "utility-tests.hpp"

// Synthetic signer, native tests only. No private key is shipped or provisioned to a PDN.
class ReceiptTestSigner {
public:
    /** Deterministic, disposable key generation for the synthetic NDN. */
    explicit ReceiptTestSigner(unsigned seed)
        : random(seed) {
        mbedtls_ecp_group_init(&group);
        mbedtls_ecp_point_init(&point);
        mbedtls_mpi_init(&secret);
        EXPECT_EQ(mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_SECP256R1), 0);
        EXPECT_EQ(mbedtls_ecp_gen_keypair(&group, &secret, &point, fill, &random), 0);
    }

    /** Releases the fixture's mbedTLS signing contexts. */
    ~ReceiptTestSigner() {
        mbedtls_mpi_free(&secret);
        mbedtls_ecp_point_free(&point);
        mbedtls_ecp_group_free(&group);
    }

    /** Exports the public point in the PDN's receipt-key configuration format. */
    std::string publicHex() {
        uint8_t bytes[65]{};
        size_t count = 0;
        EXPECT_EQ(mbedtls_ecp_point_write_binary(&group, &point, MBEDTLS_ECP_PF_UNCOMPRESSED,
                                                 &count, bytes, sizeof(bytes)),
                  0);
        EXPECT_EQ(count, sizeof(bytes));
        return hex(bytes, count);
    }

    /** Encodes the fixture's public binary data for console and vector records. */
    static std::string hex(const uint8_t* bytes, size_t count) {
        std::string text;
        for (size_t i = 0; i < count; ++i) {
            constexpr char digits[] = "0123456789abcdef";
            text += digits[bytes[i] >> 4];
            text += digits[bytes[i] & 15];
        }
        return text;
    }

    /** Signs a saved receipt for the complete object rather than its CRC. */
    template <class Frame>
    NdnSavedReceipt sign(const Frame& frame, const uint8_t* ndn,
                         NdnOrigin::ReceiptPreimage* exported = nullptr) {
        const uint32_t number = frame.getNumber();
        uint8_t objectHash[32]{};
        EXPECT_EQ(mbedtls_sha256(frame.canonicalBytes(), frame.SIGNED_SIZE, objectHash, 0), 0);
        NdnOrigin::ReceiptPreimage message{};
        constexpr char domain[] = "PDN-NDN-SAVED-v2";
        std::memcpy(message.data(), domain, sizeof(domain) - 1);
        std::memcpy(message.data() + sizeof(domain) - 1, ndn, 6);
        std::memcpy(message.data() + sizeof(domain) - 1 + 6, objectHash, 32);
        if (exported) *exported = message;
        uint8_t digest[32]{};
        EXPECT_EQ(mbedtls_sha256(message.data(), message.size(), digest, 0), 0);
        mbedtls_mpi r;
        mbedtls_mpi s;
        mbedtls_mpi_init(&r);
        mbedtls_mpi_init(&s);
        EXPECT_EQ(
        mbedtls_ecdsa_sign(&group, &r, &s, &secret, digest, sizeof(digest), fill, &random), 0);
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
        for (size_t i = 0; i < size; ++i)
            output[i] = static_cast<uint8_t>(generator());
        return 0;
    }

    std::mt19937 random;
    mbedtls_ecp_group group;
    mbedtls_ecp_point point;
    mbedtls_mpi secret;
};

class NdnReceiptTests : public testing::Test {
protected:
    static constexpr char EVENT_ID[] = "ac362961-d2ce-4f6e-a158-bc45ac962930";
    static constexpr char INVENTORY_HEX[] = "af362961d2ce4f6ea158bc45ac962930";

    class TestKeyStore : public OriginCheckin::KeyStore {
    public:
        /** Models missing and corrupt stored origin-key material separately. */
        Read read(const char* name, uint8_t* bytes, size_t length) override {
            const auto entry = values.find(name);
            if (entry == values.end()) return Read::ABSENT;
            if (entry->second.size() != length) return Read::ERROR;
            std::memcpy(bytes, entry->second.data(), length);
            return Read::PRESENT;
        }
        /** Commits one origin-key item to disposable native storage. */
        bool write(const char* name, const uint8_t* bytes, size_t length) override {
            values[name] = std::vector<uint8_t>(bytes, bytes + length);
            return true;
        }

    private:
        std::map<std::string, std::vector<uint8_t>> values;
    };

    void checkIn() {
        OriginCheckin::Response response{};
        const std::string challenge(64, 'a');
        const std::string command =
        std::string("ORIGIN-CHECKIN ") + INVENTORY_HEX + " 41 " + challenge + " new";
        ASSERT_TRUE(OriginCheckin::handleCommand(originKey, command, response));
        constexpr std::string_view PREFIX = "\nORIGIN-PROOF ";
        std::string_view fields(response.data());
        ASSERT_EQ(fields.substr(0, PREFIX.size()), PREFIX);
        fields.remove_prefix(PREFIX.size());
        ASSERT_TRUE(OriginCheckin::Detail::decodeHex(fields.substr(0, 182), authorizedPublic));
        ASSERT_GT(fields.size(), 183u);
        ASSERT_EQ(fields[182], ' ');
        fields.remove_prefix(183);
        ASSERT_EQ(fields.back(), '\n');
        fields.remove_suffix(1);
        ASSERT_EQ(fields.size() % 2, 0u);
        std::vector<uint8_t> proof(fields.size() / 2);
        for (size_t i = 0; i < proof.size(); ++i) {
            const int high = OriginCheckin::Detail::nibble(fields[2 * i]);
            const int low = OriginCheckin::Detail::nibble(fields[2 * i + 1]);
            ASSERT_GE(high, 0);
            ASSERT_GE(low, 0);
            proof[i] = static_cast<uint8_t>(high * 16 + low);
        }
        std::array<uint8_t, 16> inventory{};
        ASSERT_TRUE(OriginCheckin::Detail::decodeHex(INVENTORY_HEX, inventory));
        std::string proofBytes(OriginCheckin::PROOF_DOMAIN, sizeof(OriginCheckin::PROOF_DOMAIN));
        proofBytes.append(reinterpret_cast<const char*>(inventory.data()), inventory.size());
        proofBytes.append("\0\x29", 2);
        proofBytes.append(32, static_cast<char>(0xaa));
        ASSERT_TRUE(verifyPublic(proofBytes, proof.data(), proof.size()));
        ASSERT_TRUE(UUIDBytes::parse(EVENT_ID, event));
        authorized = true;
    }

    template <class Frame>
    bool verifyOrigin(const Frame& frame, uint8_t authorizedRole = NdnOrigin::RECORD_ROLE) {
        std::array<uint8_t, 16> inventory{};
        OriginCheckin::Detail::decodeHex(INVENTORY_HEX, inventory);
        if (!authorized || frame.context.role != authorizedRole ||
            authorizedRole != NdnOrigin::RECORD_ROLE ||
            std::memcmp(frame.context.event, event.bytes, 16) != 0 ||
            std::memcmp(frame.context.inventory, inventory.data(), 16) != 0 ||
            frame.context.labelBigEndian[0] != 0 || frame.context.labelBigEndian[1] != 41 ||
            std::memcmp(frame.context.originMac, pdn.getMacAddress(), 6) != 0 ||
            frame.signatureLength == 0 || frame.signatureLength > sizeof(frame.signature))
            return false;
        return verifyPublic(originPreimage(frame), frame.signature, frame.signatureLength);
    }

    bool verifyPublic(const std::string& preimage, const uint8_t* signature, size_t length) {
        uint8_t digest[32]{};
        mbedtls_pk_context key;
        mbedtls_pk_init(&key);
        const bool valid =
        mbedtls_sha256(reinterpret_cast<const uint8_t*>(preimage.data()), preimage.size(), digest,
                       0) == 0 &&
        mbedtls_pk_parse_public_key(&key, authorizedPublic.data(), authorizedPublic.size()) == 0 &&
        mbedtls_pk_verify(&key, MBEDTLS_MD_SHA256, digest, sizeof(digest), signature, length) == 0;
        mbedtls_pk_free(&key);
        return valid;
    }

    template <class Frame> static std::string originPreimage(const Frame& frame) {
        std::string preimage(OriginCheckin::RECORD_DOMAIN, sizeof(OriginCheckin::RECORD_DOMAIN));
        preimage.append(reinterpret_cast<const char*>(frame.canonicalBytes()),
                        frame.CANONICAL_SIZE);
        return preimage;
    }

    static void vectorFile(const std::string& directory, const char* name, const void* data,
                           size_t size) {
        std::ofstream file(directory + "/" + name, std::ios::binary);
        file.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
        EXPECT_TRUE(file.good());
    }

    void exportVector(const NdnOrigin::MatchFrame& frame, const NdnSavedReceipt& receipt,
                      const NdnOrigin::ReceiptPreimage& receiptBytes) {
        const char* directory = std::getenv("PDN_NDN_VECTOR_DIR");
        if (!directory) return;
        const std::string preimage = originPreimage(frame);
        const std::string ndnPublic = signer.publicHex();
        vectorFile(directory, "pdn-public.der", authorizedPublic.data(), authorizedPublic.size());
        vectorFile(directory, "ndn-public.sec1.hex", ndnPublic.data(), ndnPublic.size());
        vectorFile(directory, "record-preimage.bin", preimage.data(), preimage.size());
        vectorFile(directory, "record.sig", frame.signature, frame.signatureLength);
        vectorFile(directory, "record-wire.bin", &frame, sizeof(frame));
        vectorFile(directory, "receipt-preimage.bin", receiptBytes.data(), receiptBytes.size());
        vectorFile(directory, "receipt-wire.bin", &receipt, sizeof(receipt));
    }

    TestKeyStore keyStore;
    OriginCheckin::OriginKey originKey{keyStore};
    std::array<uint8_t, 91> authorizedPublic{};
    UUIDBytes event;
    bool authorized = false;
    class MarkStorage : public NativePrefsDriver {
    public:
        /** Keeps match and crash marks in separate in-memory namespaces. */
        MarkStorage()
            : NativePrefsDriver("receipt-storage", {NDN_MATCH_NAMESPACE, CRASH_LOG_NAMESPACE}) {}
        /** Can model the IDF read that reports CRC failure and erases the affected key. */
        StorageReadResult readString(const std::string& area, const std::string& key,
                                     std::string& value) override {
            if (key == eraseOnRead) {
                eraseOnRead.clear();
                if (!remove(area, key)) ADD_FAILURE() << "Expected corrupt key to exist";
                return StorageReadResult::ERROR;
            }
            if (key == failNextRead) {
                failNextRead.clear();
                return StorageReadResult::ERROR;
            }
            return NativePrefsDriver::readString(area, key, value);
        }

        /** Models a full shared partition and independent custody write failures. */
        size_t write(const std::string& area, const std::string& key,
                     const std::string& value) override {
            ++writeAttempts;
            if (area == CRASH_LOG_NAMESPACE && sharedFull) return 0;
            if (area == NDN_MATCH_NAMESPACE && key == "seq" && rejectIndex) return 0;
            if (area == NDN_MATCH_NAMESPACE && key == rejectWrite) return 0;
            if (area == NDN_MATCH_NAMESPACE && (key == "saved" || key == "ndnSaved")) {
                ++markAttempts;
                if (rejectMark) return 0;
            }
            return NativePrefsDriver::write(area, key, value);
        }
        bool rejectMark = false;
        bool rejectIndex = false;
        bool sharedFull = false;
        std::string eraseOnRead;
        std::string failNextRead;
        std::string rejectWrite;
        unsigned markAttempts = 0;
        unsigned writeAttempts = 0;
    } storage;

    void SetUp() override {
        NdnOriginStore origin(storage, originKey);
        ASSERT_TRUE(origin.initializeLane(SavedRecordKind::MATCH, 0));
        ASSERT_TRUE(origin.initializeLane(SavedRecordKind::CRASH, 0));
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

    void pinRoute(StorageInterface& storage) {
        const std::string route =
        std::string(EVENT_ID) + ReceiptTestSigner::hex(ndn.getMacAddress(), 6) + signer.publicHex();
        ASSERT_TRUE(NdnCustodyGuard::write(storage, "route_a", route));
        ASSERT_TRUE(NdnCustodyGuard::write(storage, "route_b", route));
    }

    static void collectMatch(const uint8_t*, const uint8_t* data, size_t size, void* self) {
        ASSERT_EQ(size, sizeof(NdnOrigin::MatchFrame));
        NdnReceiptTests& tests = *static_cast<NdnReceiptTests*>(self);
        std::memcpy(&tests.matchFrame, data, size);
        ++tests.matchOffers;
    }

    static void collectCrash(const uint8_t*, const uint8_t* data, size_t size, void* self) {
        ASSERT_EQ(size, sizeof(NdnOrigin::CrashFrame));
        NdnReceiptTests& tests = *static_cast<NdnReceiptTests*>(self);
        std::memcpy(&tests.crashFrame, data, size);
        ++tests.crashOffers;
    }

    void deliver() {
        NativePeerBroker::getInstance().deliverPackets();
        ndn.exec();
        pdn.exec();
    }

    void enqueueReceipt(const NdnSavedReceipt& message, size_t length = sizeof(NdnSavedReceipt)) {
        ASSERT_EQ(ndn.sendData(pdn.getMacAddress(), PktType::kRecordAck,
                               reinterpret_cast<const uint8_t*>(&message), length),
                  0);
    }

    void receipt(NdnRecordRelay& relay, const NdnSavedReceipt& message,
                 size_t length = sizeof(NdnSavedReceipt)) {
        enqueueReceipt(message, length);
        deliver();
        relay.sync(false);
    }

    template <class Frame>
    NdnSavedReceipt saveAndSign(const Frame& frame,
                                NdnOrigin::ReceiptPreimage* exported = nullptr) {
        // This test double models commit-before-sign without claiming real NDN flash durability.
        if (!verifyOrigin(frame)) return {};
        const std::string bytes(reinterpret_cast<const char*>(frame.canonicalBytes()),
                                frame.SIGNED_SIZE);
        const std::string key =
        std::to_string(frame.kind) + "-" + std::to_string(frame.getNumber());
        if (ndnStorage.write("custody", key, bytes) != bytes.size()) {
            ADD_FAILURE() << "Synthetic NDN save failed";
            return {};
        }
        return signer.sign(frame, ndn.getMacAddress(), exported);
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
    CrashRecordStore crashes{storage, NDN_MATCH_NAMESPACE};
    ReceiptTestSigner signer{172};
    NdnOrigin::MatchFrame matchFrame{};
    NdnOrigin::CrashFrame crashFrame{};
    unsigned matchOffers = 0;
    unsigned crashOffers = 0;
};

TEST_F(NdnReceiptTests, onlySignedExactReceiptFreesOneSlotAcrossRestart) {
    NdnMatchRecord record = matchRecord();
    for (uint32_t i = 0; i < NdnMatchStore::CAPACITY; ++i) {
        record.hunterDrawTimeMs = 220 + i;
        ASSERT_TRUE(matches.append(record));
    }
    ASSERT_FALSE(matches.append(record));
    storage.sharedFull = true;
    const std::string mac = ReceiptTestSigner::hex(ndn.getMacAddress(), 6);
    NdnOriginStore origin(storage, originKey);
    {
        NdnRecordRelay disabled(radio, matches, crashes, origin, EVENT_ID, mac, "", storage, true);
        disabled.sync(false);
        deliver();
        EXPECT_EQ(matchOffers, 0u);
    }
    ASSERT_NO_FATAL_FAILURE(pinRoute(storage));
    const std::string key = signer.publicHex();
    NdnSavedReceipt saved{};
    NdnOrigin::MatchFrame original{};
    {
        NdnRecordRelay relay(radio, matches, crashes, origin, EVENT_ID, mac, key, storage, true);
        relay.sync(false);
        deliver();
        EXPECT_EQ(matchOffers, 0u);
        ASSERT_NO_FATAL_FAILURE(checkIn());
        clock.advance(12001);
        relay.sync(true);
        deliver();
        EXPECT_EQ(matchOffers, 0u);
        relay.sync(false);
        deliver();  // Includes radio SEND_SUCCESS; no server/backhaul exists in this fixture.
        ASSERT_EQ(matchFrame.getNumber(), 1u);
        original = matchFrame;
        NdnMatchRecord offered{};
        std::memcpy(&offered, matchFrame.content, sizeof(offered));
        EXPECT_EQ(offered.matchId, record.matchId);
        EXPECT_EQ(offered.hunterDrawTimeMs, 220u);
        EXPECT_FALSE(matches.append(record));
        ASSERT_TRUE(verifyOrigin(matchFrame));
        EXPECT_FALSE(verifyOrigin(matchFrame, 2));
        NdnOrigin::MatchFrame wrongRole = matchFrame;
        wrongRole.context.role = 2;
        OriginCheckin::Signature unrelated{};
        ASSERT_TRUE(
        originKey.signRecord(wrongRole.canonicalBytes(), wrongRole.CANONICAL_SIZE, unrelated));
        wrongRole.signatureLength = static_cast<uint8_t>(unrelated.length);
        std::memset(wrongRole.signature, 0, sizeof(wrongRole.signature));
        std::memcpy(wrongRole.signature, unrelated.der.data(), unrelated.length);
        EXPECT_EQ(saveAndSign(wrongRole).kind, 0u);
        TestKeyStore unlistedStorage;
        OriginCheckin::OriginKey unlistedKey(unlistedStorage);
        OriginCheckin::Identity identity;
        ASSERT_TRUE(originKey.getIdentity(identity));
        OriginCheckin::PublicProof unlistedProof;
        ASSERT_TRUE(unlistedKey.checkIn(identity, {}, true, unlistedProof));
        NdnOrigin::MatchFrame wrongOriginKey = matchFrame;
        ASSERT_TRUE(unlistedKey.signRecord(wrongOriginKey.canonicalBytes(),
                                           wrongOriginKey.CANONICAL_SIZE, unrelated));
        wrongOriginKey.signatureLength = static_cast<uint8_t>(unrelated.length);
        std::memset(wrongOriginKey.signature, 0, sizeof(wrongOriginKey.signature));
        std::memcpy(wrongOriginKey.signature, unrelated.der.data(), unrelated.length);
        EXPECT_EQ(saveAndSign(wrongOriginKey).kind, 0u);
        NdnOrigin::ReceiptPreimage receiptBytes{};
        saved = saveAndSign(matchFrame, &receiptBytes);
        ASSERT_EQ(saved.kind, static_cast<uint8_t>(SavedRecordKind::MATCH));
        exportVector(matchFrame, saved, receiptBytes);
        receipt(relay, saved, 8);
        ReceiptTestSigner wrongKey(173);
        receipt(relay, wrongKey.sign(matchFrame, ndn.getMacAddress()));
        uint8_t otherMac[6] = {2, 4, 5, 6, 7, 8};
        receipt(relay, signer.sign(matchFrame, otherMac));
        NdnOrigin::MatchFrame other = matchFrame;
        other.context.originMac[5] ^= 1;
        EXPECT_FALSE(verifyOrigin(other));
        receipt(relay, signer.sign(other, ndn.getMacAddress()));
        other = matchFrame;
        other.context.event[0] ^= 1;
        EXPECT_FALSE(verifyOrigin(other));
        other = matchFrame;
        other.signature[10] ^= 1;
        EXPECT_FALSE(verifyOrigin(other));
        NdnSavedReceipt otherReceipt = signer.sign(other, ndn.getMacAddress());
        receipt(relay, otherReceipt);
        other = matchFrame;
        other.content[17] ^= 1;
        EXPECT_FALSE(verifyOrigin(other));
        otherReceipt = signer.sign(other, ndn.getMacAddress());
        otherReceipt.contentCrc = saved.contentCrc;
        receipt(relay, otherReceipt);
        EXPECT_EQ(storage.markAttempts, 0u);
        clock.advance(1501);
        receipt(relay, saved);
        EXPECT_EQ(storage.markAttempts, 0u);
        EXPECT_FALSE(matches.append(record));
        clock.advance(10500);
        relay.sync(false);
        deliver();
        ASSERT_EQ(matchOffers, 2u);
        EXPECT_EQ(
        std::memcmp(original.canonicalBytes(), matchFrame.canonicalBytes(), original.SIGNED_SIZE),
        0);
        storage.rejectMark = true;
        receipt(relay, saved);
        EXPECT_EQ(storage.markAttempts, 1u);
        EXPECT_FALSE(matches.append(record));
    }
    NdnMatchStore reopened(storage);
    OriginCheckin::OriginKey reopenedKey(keyStore);
    NdnOriginStore reopenedOrigin(storage, reopenedKey);
    NdnRecordRelay afterBoot(radio, reopened, crashes, reopenedOrigin, "", "", "", storage);
    afterBoot.sync(false);
    deliver();
    ASSERT_EQ(matchFrame.getNumber(), 1u);
    EXPECT_EQ(
    std::memcmp(original.canonicalBytes(), matchFrame.canonicalBytes(), original.SIGNED_SIZE), 0);
    EXPECT_EQ(matchOffers, 3u);
    storage.rejectMark = false;
    receipt(afterBoot, saved);
    receipt(afterBoot, saved);
    EXPECT_EQ(storage.markAttempts, 2u);
    NdnMatchStore reopenedAfterCommit(storage);
    EXPECT_TRUE(reopenedAfterCommit.append(record));
    EXPECT_FALSE(reopenedAfterCommit.append(record));
    uint32_t head = 0;
    ASSERT_TRUE(reopenedAfterCommit.readPending(head, record));
    EXPECT_EQ(head, 2u);
    EXPECT_EQ(record.hunterDrawTimeMs, 221u);
    const std::string committed = ndnStorage.read("custody", "2-1", "");
    ASSERT_EQ(committed.size(), original.SIGNED_SIZE);
    EXPECT_EQ(std::memcmp(committed.data(), original.canonicalBytes(), original.SIGNED_SIZE), 0);
    afterBoot.sync(false);
    deliver();
    EXPECT_EQ(matchFrame.getNumber(), 2u);
    receipt(afterBoot, saved);
    EXPECT_EQ(storage.markAttempts, 2u);
}

TEST_F(NdnReceiptTests, sameNumberAndPayloadWithFreshObjectCannotConsumeOldReceipt) {
    ASSERT_NO_FATAL_FAILURE(checkIn());
    const NdnMatchRecord record = matchRecord();
    ASSERT_NO_FATAL_FAILURE(pinRoute(storage));
    const std::string mac = ReceiptTestSigner::hex(ndn.getMacAddress(), 6);
    NdnSavedReceipt stale{};
    NdnOrigin::MatchFrame original{};
    {
        ASSERT_TRUE(matches.append(record));
        NdnOriginStore origin(storage, originKey);
        NdnRecordRelay relay(radio, matches, crashes, origin, EVENT_ID, mac, signer.publicHex(),
                             storage, true);
        relay.sync(false);
        deliver();
        original = matchFrame;
        stale = saveAndSign(matchFrame);
        ASSERT_EQ(stale.kind, static_cast<uint8_t>(SavedRecordKind::MATCH));
    }
    MarkStorage fresh;
    ASSERT_NO_FATAL_FAILURE(pinRoute(fresh));
    NdnMatchStore resetQueue(fresh);
    NdnOriginStore origin(fresh, originKey);
    ASSERT_TRUE(origin.initializeLane(SavedRecordKind::MATCH, 0));
    ASSERT_TRUE(resetQueue.append(record));
    NdnRecordRelay relay(radio, resetQueue, crashes, origin, EVENT_ID, mac, signer.publicHex(),
                         fresh, true);
    relay.sync(false);
    deliver();
    ASSERT_EQ(matchFrame.getNumber(), original.getNumber());
    ASSERT_EQ(std::memcmp(matchFrame.content, original.content, sizeof(matchFrame.content)), 0);
    EXPECT_NE(std::memcmp(matchFrame.context.nonce, original.context.nonce, 16), 0);
    receipt(relay, stale);
    EXPECT_EQ(fresh.markAttempts, 0u);
}

TEST_F(NdnReceiptTests, crashUsesRetainedCodecAndIndependentDurableMark) {
    ASSERT_NO_FATAL_FAILURE(checkIn());
    ASSERT_NO_FATAL_FAILURE(pinRoute(storage));
    CrashRecord crash{};
    crash.timestamp = 380;
    crash.resetReason = 4;
    std::strcpy(crash.commitHash, "12345678");
    ASSERT_TRUE(crashes.append(crash));
    ASSERT_EQ(storage.write(CRASH_LOG_NAMESPACE, "sentSeq", "1"), 1u);
    ASSERT_EQ(storage.write(CRASH_LOG_NAMESPACE, "ndnSaved", "99"), 2u);
    storage.sharedFull = true;
    NdnOriginStore origin(storage, originKey);
    NdnRecordRelay relay(radio, matches, crashes, origin, EVENT_ID,
                         ReceiptTestSigner::hex(ndn.getMacAddress(), 6), signer.publicHex(),
                         storage, true);
    relay.sync(false);
    deliver();
    ASSERT_EQ(crashFrame.getNumber(), 1u);
    EXPECT_EQ(crashFrame.kind, static_cast<uint8_t>(SavedRecordKind::CRASH));
    NdnCrashRecord offered{};
    std::memcpy(&offered, crashFrame.content, sizeof(offered));
    EXPECT_EQ(offered.crashNumber, 1u);
    EXPECT_EQ(offered.timestamp, 380u);
    EXPECT_STREQ(offered.commitHash, "12345678");
    receipt(relay, saveAndSign(crashFrame));
    const CrashRecordStore afterBoot(storage, NDN_MATCH_NAMESPACE);
    uint32_t pending = 0;
    EXPECT_FALSE(afterBoot.readPending(pending, crash));
    EXPECT_EQ(afterBoot.getSentSequence(), 1u);
    EXPECT_TRUE(afterBoot.readRecord(1, crash));
    EXPECT_EQ(storage.read(CRASH_LOG_NAMESPACE, "ndnSaved", ""), "99");
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "ndnSaved", ""), "1");
}

TEST_F(NdnReceiptTests, transientIndexAndSlotErrorsDoNotOverwritePendingMatches) {
    NdnMatchRecord record = matchRecord();
    ASSERT_TRUE(matches.append(record));
    record.hunterDrawTimeMs = 221;
    ASSERT_TRUE(matches.append(record));
    record.hunterDrawTimeMs = 222;
    for (const char* key : {"seq", "saved", "m_1", "m_2"}) {
        SCOPED_TRACE(key);
        storage.failNextRead = key;
        EXPECT_FALSE(matches.append(record));
        storage.failNextRead = key;
        EXPECT_FALSE(matches.markSaved(1));
    }

    // A missing index does not make a populated queue empty.
    ASSERT_TRUE(storage.remove(NDN_MATCH_NAMESPACE, "seq"));
    EXPECT_FALSE(matches.append(record));
    ASSERT_EQ(storage.write(NDN_MATCH_NAMESPACE, "seq", "2trailing"), 9u);
    EXPECT_FALSE(matches.append(record));
    ASSERT_EQ(storage.write(NDN_MATCH_NAMESPACE, "seq", "3"), 1u);
    EXPECT_FALSE(matches.append(record));
    ASSERT_EQ(storage.write(NDN_MATCH_NAMESPACE, "seq", "2"), 1u);
    ASSERT_TRUE(matches.append(record));

    uint32_t number = 0;
    NdnMatchStore reopened(storage);
    for (uint32_t expected = 1; expected <= 3; ++expected) {
        ASSERT_TRUE(reopened.readPending(number, record));
        EXPECT_EQ(number, expected);
        EXPECT_EQ(record.hunterDrawTimeMs, 219u + expected);
        ASSERT_TRUE(reopened.markSaved(number));
    }
    EXPECT_FALSE(reopened.readPending(number, record));
}

TEST_F(NdnReceiptTests, unreadableOrphanDoesNotGetReplacedAfterReboot) {
    NdnMatchRecord record = matchRecord();
    ASSERT_TRUE(matches.append(record));
    record.hunterDrawTimeMs = 221;
    ASSERT_TRUE(matches.append(record));
    record.hunterDrawTimeMs = 222;
    storage.rejectIndex = true;
    ASSERT_TRUE(matches.append(record));
    storage.rejectIndex = false;
    NdnMatchStore reopened(storage);
    storage.failNextRead = "m_2";
    record.hunterDrawTimeMs = 223;
    EXPECT_FALSE(reopened.append(record));
    ASSERT_TRUE(reopened.append(record));
    uint32_t number = 0;
    for (uint32_t expected = 1; expected <= 4; ++expected) {
        ASSERT_TRUE(reopened.readPending(number, record));
        EXPECT_EQ(number, expected);
        EXPECT_EQ(record.hunterDrawTimeMs, 219u + expected);
        ASSERT_TRUE(reopened.markSaved(number));
    }
}

TEST_F(NdnReceiptTests, crcErasureCannotTurnAReservedOrphanIntoAFreeMatchSlot) {
    const NdnMatchRecord record = matchRecord();
    storage.rejectIndex = true;
    ASSERT_TRUE(matches.append(record));
    storage.rejectIndex = false;
    ASSERT_EQ(storage.read(NDN_MATCH_NAMESPACE, "seq", ""), "");

    const unsigned writes = storage.writeAttempts;
    storage.eraseOnRead = "m_0";
    EXPECT_FALSE(matches.append(record));
    NdnMatchStore afterBoot(storage);
    uint32_t newest = 0;
    NdnMatchRecord pending{};
    EXPECT_FALSE(afterBoot.readNewest(newest));
    EXPECT_FALSE(afterBoot.readPending(newest, pending));
    EXPECT_FALSE(afterBoot.append(record));
    EXPECT_FALSE(afterBoot.markSaved(1));
    EXPECT_EQ(storage.writeAttempts, writes);
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "m_0", ""), "");
}

TEST_F(NdnReceiptTests, onePageLossBeforeFirstOfferCannotEmptyTheMatchQueue) {
    const NdnMatchRecord record = matchRecord();
    ASSERT_TRUE(matches.append(record));
    // The payload and compatibility index could share a page with one
    // reservation, but the page-majority reservation copies cannot share it.
    for (const char* key : {"m_0", "seq", "queue_b"}) {
        ASSERT_TRUE(storage.remove(NDN_MATCH_NAMESPACE, key));
    }
    std::string surviving;
    ASSERT_EQ(NdnCustodyGuard::read(storage, "queue_a", surviving), StorageReadResult::FOUND);
    ASSERT_EQ(surviving, "1");
    ASSERT_EQ(storage.read(NDN_MATCH_NAMESPACE, "offer_match", ""), "");

    const unsigned writes = storage.writeAttempts;
    NdnMatchStore afterBoot(storage);
    uint32_t newest = 0;
    EXPECT_FALSE(afterBoot.readNewest(newest));
    EXPECT_FALSE(afterBoot.append(record));
    EXPECT_EQ(storage.writeAttempts, writes);
}

TEST_F(NdnReceiptTests, interruptedMatchReservationCannotDisplaceThePreviousHead) {
    const NdnMatchRecord record = matchRecord();
    ASSERT_TRUE(matches.append(record));
    const std::string first = storage.read(NDN_MATCH_NAMESPACE, "m_0", "");
    storage.rejectWrite = "queue_b";
    EXPECT_FALSE(matches.append(record));
    storage.rejectWrite.clear();
    std::string reservation;
    ASSERT_EQ(NdnCustodyGuard::read(storage, "queue_a", reservation), StorageReadResult::FOUND);
    EXPECT_EQ(reservation, "2");
    ASSERT_EQ(NdnCustodyGuard::read(storage, "queue_b", reservation), StorageReadResult::FOUND);
    EXPECT_EQ(reservation, "1");
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "m_1", ""), "");
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "seq", ""), "1");

    const unsigned writes = storage.writeAttempts;
    NdnMatchStore afterBoot(storage);
    uint32_t pending = 0;
    NdnMatchRecord head{};
    EXPECT_FALSE(afterBoot.readPending(pending, head));
    EXPECT_FALSE(afterBoot.append(record));
    EXPECT_FALSE(afterBoot.markSaved(1));
    EXPECT_EQ(storage.writeAttempts, writes);
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "m_0", ""), first);
}

TEST_F(NdnReceiptTests, reservationWithoutACommittedPayloadBlocksTheQueueAcrossRestart) {
    const NdnMatchRecord record = matchRecord();
    storage.rejectWrite = "m_0";
    EXPECT_FALSE(matches.append(record));
    storage.rejectWrite.clear();
    std::string reservation;
    for (const char* key : {"queue_a", "queue_b"}) {
        ASSERT_EQ(NdnCustodyGuard::read(storage, key, reservation), StorageReadResult::FOUND);
        EXPECT_EQ(reservation, "1");
    }
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "seq", ""), "");

    const unsigned writes = storage.writeAttempts;
    NdnMatchStore afterBoot(storage);
    uint32_t newest = 0;
    EXPECT_FALSE(afterBoot.readNewest(newest));
    EXPECT_FALSE(afterBoot.append(record));
    EXPECT_EQ(storage.writeAttempts, writes);
}

TEST_F(NdnReceiptTests, unreadableSignedOfferIsReopenedExactlyWithPinnedRoute) {
    ASSERT_NO_FATAL_FAILURE(checkIn());
    ASSERT_NO_FATAL_FAILURE(pinRoute(storage));
    const NdnMatchRecord record = matchRecord();
    ASSERT_TRUE(matches.append(record));
    ASSERT_TRUE(matches.append(record));
    const std::string mac = ReceiptTestSigner::hex(ndn.getMacAddress(), 6);
    NdnOrigin::MatchFrame original{};
    NdnSavedReceipt saved{};
    {
        NdnOriginStore origin(storage, originKey);
        NdnRecordRelay relay(radio, matches, crashes, origin, EVENT_ID, mac, signer.publicHex(),
                             storage, true);
        relay.sync(false);
        deliver();
        ASSERT_EQ(matchOffers, 1u);
        original = matchFrame;
        saved = saveAndSign(matchFrame);
        ASSERT_EQ(saved.kind, static_cast<uint8_t>(SavedRecordKind::MATCH));
    }

    NdnMatchStore reopened(storage);
    OriginCheckin::OriginKey reopenedKey(keyStore);
    NdnOriginStore reopenedOrigin(storage, reopenedKey);
    ReceiptTestSigner wrongSigner(173);
    NdnRecordRelay afterBoot(radio, reopened, crashes, reopenedOrigin,
                             "bc362961-d2ce-4f6e-a158-bc45ac962930", "024060800102",
                             wrongSigner.publicHex(), storage);
    storage.failNextRead = "offer_match";
    afterBoot.sync(false);
    deliver();
    EXPECT_EQ(matchOffers, 1u);
    clock.advance(12001);
    afterBoot.sync(false);
    deliver();
    ASSERT_EQ(matchOffers, 2u);
    EXPECT_EQ(
    std::memcmp(original.canonicalBytes(), matchFrame.canonicalBytes(), original.SIGNED_SIZE), 0);

    enqueueReceipt(wrongSigner.sign(matchFrame, ndn.getMacAddress()));
    enqueueReceipt(saved);
    deliver();
    afterBoot.sync(false);
    EXPECT_EQ(storage.markAttempts, 0u);
    receipt(afterBoot, saved);
    EXPECT_EQ(storage.markAttempts, 1u);
    uint32_t pending = 0;
    NdnMatchRecord head{};
    ASSERT_TRUE(reopened.readPending(pending, head));
    EXPECT_EQ(pending, 2u);
}

TEST_F(NdnReceiptTests, missingWitnessedOfferIsNotRecreated) {
    ASSERT_NO_FATAL_FAILURE(checkIn());
    const NdnMatchRecord record = matchRecord();
    NdnOrigin::MatchFrame original{};
    uint8_t content[sizeof(record)];
    std::memcpy(content, &record, sizeof(record));
    {
        NdnOriginStore origin(storage, originKey);
        ASSERT_TRUE(
        origin.prepare(original, SavedRecordKind::MATCH, 1, event, pdn.getMacAddress(), content));
    }
    ASSERT_TRUE(storage.remove(NDN_MATCH_NAMESPACE, "offer_match"));
    OriginCheckin::OriginKey reopenedKey(keyStore);
    NdnOriginStore reopenedOrigin(storage, reopenedKey);
    NdnOrigin::MatchFrame reopened{};
    EXPECT_FALSE(reopenedOrigin.prepare(reopened, SavedRecordKind::MATCH, 1, event,
                                        pdn.getMacAddress(), content));
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "offer_match", ""), "");
}

TEST_F(NdnReceiptTests, survivingRouteCopyKeepsOriginalPinAfterSectorLoss) {
    ASSERT_NO_FATAL_FAILURE(checkIn());
    ASSERT_NO_FATAL_FAILURE(pinRoute(storage));
    ASSERT_TRUE(matches.append(matchRecord()));
    const std::string mac = ReceiptTestSigner::hex(ndn.getMacAddress(), 6);
    NdnSavedReceipt saved{};
    {
        NdnOriginStore origin(storage, originKey);
        NdnRecordRelay relay(radio, matches, crashes, origin, EVENT_ID, mac, signer.publicHex(),
                             storage, true);
        relay.sync(false);
        deliver();
        ASSERT_EQ(matchOffers, 1u);
        saved = saveAndSign(matchFrame);
        ASSERT_EQ(saved.kind, static_cast<uint8_t>(SavedRecordKind::MATCH));
    }

    ASSERT_TRUE(storage.remove(NDN_MATCH_NAMESPACE, "route_a"));
    NdnOriginStore reopened(storage, originKey);
    ReceiptTestSigner replacementSigner(173);
    NdnRecordRelay afterBoot(radio, matches, crashes, reopened, EVENT_ID, mac,
                             replacementSigner.publicHex(), storage, true);
    afterBoot.sync(false);
    deliver();
    ASSERT_EQ(matchOffers, 2u);
    receipt(afterBoot, replacementSigner.sign(matchFrame, ndn.getMacAddress()));
    EXPECT_EQ(storage.markAttempts, 0u);
    receipt(afterBoot, saved);
    EXPECT_EQ(storage.markAttempts, 1u);
}

TEST_F(NdnReceiptTests, losingOfferSectorCannotRecreateOrReleaseEitherLane) {
    ASSERT_NO_FATAL_FAILURE(checkIn());
    ASSERT_NO_FATAL_FAILURE(pinRoute(storage));
    ASSERT_TRUE(matches.append(matchRecord()));
    CrashRecord crash{};
    ASSERT_TRUE(crashes.append(crash));
    ASSERT_TRUE(crashes.append(crash));
    NdnOriginStore origin(storage, originKey);
    const std::string mac = ReceiptTestSigner::hex(ndn.getMacAddress(), 6);
    {
        NdnRecordRelay relay(radio, matches, crashes, origin, EVENT_ID, mac, signer.publicHex(),
                             storage, true);
        relay.sync(false);
        deliver();
        ASSERT_EQ(matchOffers, 1u);
        ASSERT_EQ(crashOffers, 1u);
        const NdnSavedReceipt matchSaved = saveAndSign(matchFrame);
        const NdnSavedReceipt crashSaved = saveAndSign(crashFrame);
        ASSERT_EQ(matchSaved.kind, static_cast<uint8_t>(SavedRecordKind::MATCH));
        ASSERT_EQ(crashSaved.kind, static_cast<uint8_t>(SavedRecordKind::CRASH));

        // Both small artifacts, their old indexes and at most one wide
        // guard fit on a page. The loss occurs after RF, before the receipts.
        for (const char* key :
             {"offer_match", "offer_m_seq", "offer_crash", "offer_c_seq", "guard_match_a"}) {
            ASSERT_TRUE(storage.remove(NDN_MATCH_NAMESPACE, key));
        }
        enqueueReceipt(matchSaved);
        enqueueReceipt(crashSaved);
        deliver();
        relay.sync(false);
        EXPECT_EQ(storage.markAttempts, 0u);
    }

    NdnOriginStore reopened(storage, originKey);
    uint32_t newest = 0;
    uint32_t saved = 0;
    ASSERT_TRUE(matches.readNewest(newest, &saved));
    const unsigned writes = storage.writeAttempts;
    EXPECT_FALSE(reopened.canResumeMatch(matches, event, pdn.getMacAddress()));
    EXPECT_FALSE(reopened.initializeLane(SavedRecordKind::MATCH, newest, saved));
    EXPECT_EQ(storage.writeAttempts, writes);
    NdnRecordRelay afterBoot(radio, matches, crashes, reopened, "", "", "", storage);
    afterBoot.sync(false);
    deliver();
    EXPECT_EQ(matchOffers, 1u);
    EXPECT_EQ(crashOffers, 1u);
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "offer_match", ""), "");
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "offer_crash", ""), "");
    uint32_t number = 0;
    NdnMatchRecord record{};
    ASSERT_TRUE(matches.readPending(number, record));
    EXPECT_EQ(number, 1u);
    ASSERT_TRUE(crashes.readPending(number, crash));
    EXPECT_EQ(number, 1u);
}

TEST_F(NdnReceiptTests, survivingIntentPreventsQueueHeadNumberReuseAfterSectorLoss) {
    ASSERT_NO_FATAL_FAILURE(checkIn());
    const NdnMatchRecord record = matchRecord();
    ASSERT_TRUE(matches.append(record));
    NdnOriginStore origin(storage, originKey);
    uint8_t content[sizeof(record)];
    std::memcpy(content, &record, sizeof(record));
    NdnOrigin::MatchFrame frame{};
    ASSERT_TRUE(
    origin.prepare(frame, SavedRecordKind::MATCH, 1, event, pdn.getMacAddress(), content));
    for (const char* key : {"m_0", "seq", "offer_match", "offer_m_seq", "guard_match_b"}) {
        ASSERT_TRUE(storage.remove(NDN_MATCH_NAMESPACE, key));
    }
    NdnMatchStore reopened(storage);
    EXPECT_FALSE(reopened.append(record));
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "m_0", ""), "");
}

TEST_F(NdnReceiptTests, interruptedIntentCommitReopensOnlyTheExactArtifact) {
    ASSERT_NO_FATAL_FAILURE(checkIn());
    ASSERT_NO_FATAL_FAILURE(pinRoute(storage));
    ASSERT_TRUE(matches.append(matchRecord()));
    storage.rejectWrite = "guard_match_b";
    NdnOriginStore origin(storage, originKey);
    std::string persisted;
    {
        NdnRecordRelay relay(radio, matches, crashes, origin, EVENT_ID,
                             ReceiptTestSigner::hex(ndn.getMacAddress(), 6), signer.publicHex(),
                             storage, true);
        relay.sync(false);
        deliver();
        EXPECT_EQ(matchOffers, 0u);
        ASSERT_EQ(storage.readString(NDN_MATCH_NAMESPACE, "offer_match", persisted),
                  StorageReadResult::FOUND);
    }
    storage.rejectWrite.clear();
    NdnOriginStore reopened(storage, originKey);
    NdnRecordRelay afterBoot(radio, matches, crashes, reopened, "", "", "", storage);
    afterBoot.sync(false);
    deliver();
    ASSERT_EQ(matchOffers, 1u);
    EXPECT_EQ(ReceiptTestSigner::hex(matchFrame.canonicalBytes(), matchFrame.SIGNED_SIZE),
              persisted);
    receipt(afterBoot, saveAndSign(matchFrame));
    EXPECT_EQ(storage.markAttempts, 1u);
}

TEST_F(NdnReceiptTests, aReceiptedOfferDoesNotBlockExactRecoveryOfTheNextCurrentArtifact) {
    ASSERT_NO_FATAL_FAILURE(checkIn());
    const NdnMatchRecord record = matchRecord();
    ASSERT_TRUE(matches.append(record));
    ASSERT_TRUE(matches.append(record));
    uint8_t content[sizeof(record)];
    std::memcpy(content, &record, sizeof(record));
    NdnOriginStore origin(storage, originKey);
    NdnOrigin::MatchFrame first{};
    ASSERT_TRUE(
    origin.prepare(first, SavedRecordKind::MATCH, 1, event, pdn.getMacAddress(), content));
    ASSERT_TRUE(matches.markSaved(1));

    NdnOrigin::MatchFrame interrupted{};
    storage.rejectWrite = "offer_m_seq";
    EXPECT_FALSE(
    origin.prepare(interrupted, SavedRecordKind::MATCH, 2, event, pdn.getMacAddress(), content));
    storage.rejectWrite.clear();
    const std::string artifact = storage.read(NDN_MATCH_NAMESPACE, "offer_match", "");
    ASSERT_EQ(artifact,
              ReceiptTestSigner::hex(interrupted.canonicalBytes(), interrupted.SIGNED_SIZE));

    NdnMatchStore afterBoot(storage);
    NdnOriginStore reopened(storage, originKey);
    uint32_t newest = 0;
    uint32_t saved = 0;
    ASSERT_TRUE(afterBoot.readNewest(newest, &saved));
    const unsigned writes = storage.writeAttempts;
    ASSERT_TRUE(reopened.canResumeMatch(afterBoot, event, pdn.getMacAddress()));
    ASSERT_TRUE(reopened.initializeLane(SavedRecordKind::MATCH, newest, saved));
    EXPECT_EQ(storage.writeAttempts, writes);
    NdnOrigin::MatchFrame exact{};
    ASSERT_TRUE(
    reopened.prepare(exact, SavedRecordKind::MATCH, 2, event, pdn.getMacAddress(), content));
    EXPECT_EQ(ReceiptTestSigner::hex(exact.canonicalBytes(), exact.SIGNED_SIZE), artifact);
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "offer_match", ""), artifact);
}

TEST_F(NdnReceiptTests, receiptCannotRetireAnOfferWhosePersistedBytesChangedAfterSend) {
    ASSERT_NO_FATAL_FAILURE(checkIn());
    ASSERT_NO_FATAL_FAILURE(pinRoute(storage));
    ASSERT_TRUE(matches.append(matchRecord()));
    NdnOriginStore origin(storage, originKey);
    NdnRecordRelay relay(radio, matches, crashes, origin, EVENT_ID,
                         ReceiptTestSigner::hex(ndn.getMacAddress(), 6), signer.publicHex(),
                         storage, true);
    relay.sync(false);
    deliver();
    ASSERT_EQ(matchOffers, 1u);
    const NdnSavedReceipt saved = saveAndSign(matchFrame);
    ASSERT_EQ(saved.kind, static_cast<uint8_t>(SavedRecordKind::MATCH));
    std::string changed;
    ASSERT_EQ(storage.readString(NDN_MATCH_NAMESPACE, "offer_match", changed),
              StorageReadResult::FOUND);
    constexpr size_t NONCE_OFFSET =
    offsetof(NdnOrigin::MatchFrame, context) + offsetof(NdnOrigin::Context, nonce) - 1;
    changed[2 * NONCE_OFFSET] = changed[2 * NONCE_OFFSET] == '0' ? '1' : '0';
    ASSERT_EQ(storage.write(NDN_MATCH_NAMESPACE, "offer_match", changed), changed.size());
    receipt(relay, saved);
    EXPECT_EQ(storage.markAttempts, 0u);
    uint32_t number = 0;
    NdnMatchRecord record{};
    ASSERT_TRUE(matches.readPending(number, record));
    EXPECT_EQ(number, 1u);
}

TEST_F(NdnReceiptTests, migrationDoesNotAdoptUnguardedOffersOrRecreateAmbiguousHeads) {
    ASSERT_NO_FATAL_FAILURE(checkIn());
    const NdnMatchRecord record = matchRecord();
    ASSERT_TRUE(matches.append(record));
    CrashRecord crash{};
    ASSERT_TRUE(crashes.append(crash));
    NdnOriginStore source(storage, originKey);
    uint8_t content[sizeof(record)];
    std::memcpy(content, &record, sizeof(record));
    NdnOrigin::MatchFrame original{};
    ASSERT_TRUE(
    source.prepare(original, SavedRecordKind::MATCH, 1, event, pdn.getMacAddress(), content));
    const NdnCrashRecord crashWire = encodeNdnCrashRecord(crash);
    uint8_t crashContent[sizeof(crashWire)];
    std::memcpy(crashContent, &crashWire, sizeof(crashWire));
    NdnOrigin::CrashFrame lost{};
    ASSERT_TRUE(
    source.prepare(lost, SavedRecordKind::CRASH, 1, event, pdn.getMacAddress(), crashContent));
    for (const char* key : {"guard_match_a", "guard_match_b", "guard_crash_a", "guard_crash_b",
                            "offer_crash", "offer_c_seq", "queue_a", "queue_b"}) {
        ASSERT_TRUE(storage.remove(NDN_MATCH_NAMESPACE, key));
    }

    // In the old format, a never-offered crash and one whose offer and
    // witness disappeared have exactly the same observable keys.
    uint32_t newest = 0;
    NdnOriginStore migrated(storage, originKey);
    ASSERT_TRUE(matches.readNewest(newest));
    const unsigned writes = storage.writeAttempts;
    EXPECT_FALSE(migrated.initializeLane(SavedRecordKind::MATCH, newest));
    EXPECT_EQ(storage.writeAttempts, writes);
    ASSERT_TRUE(crashes.readNewest(newest));
    ASSERT_TRUE(migrated.initializeLane(SavedRecordKind::CRASH, newest));
    ASSERT_NO_FATAL_FAILURE(pinRoute(storage));
    NdnRecordRelay relay(radio, matches, crashes, migrated, "", "", "", storage);
    relay.sync(false);
    deliver();
    EXPECT_EQ(matchOffers, 0u);
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "offer_match", ""),
              ReceiptTestSigner::hex(original.canonicalBytes(), original.SIGNED_SIZE));
    EXPECT_EQ(crashOffers, 0u);
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "offer_crash", ""), "");
}

TEST_F(NdnReceiptTests, legacyWitnessMismatchRequiresSupervisedExactRecovery) {
    ASSERT_NO_FATAL_FAILURE(checkIn());
    const NdnMatchRecord record = matchRecord();
    ASSERT_TRUE(matches.append(record));
    ASSERT_TRUE(matches.append(record));
    ASSERT_TRUE(matches.markSaved(1));
    uint8_t content[sizeof(record)];
    std::memcpy(content, &record, sizeof(record));
    NdnOriginStore source(storage, originKey);
    NdnOrigin::MatchFrame original{};
    ASSERT_TRUE(
    source.prepare(original, SavedRecordKind::MATCH, 2, event, pdn.getMacAddress(), content));
    const std::string artifact = storage.read(NDN_MATCH_NAMESPACE, "offer_match", "");
    for (const char* key : {"guard_match_a", "guard_match_b", "offer_m_seq"}) {
        ASSERT_TRUE(storage.remove(NDN_MATCH_NAMESPACE, key));
    }

    NdnOriginStore reopened(storage, originKey);
    NdnOrigin::MatchFrame exact{};
    const unsigned missingWitnessWrites = storage.writeAttempts;
    storage.failNextRead = "offer_match";
    EXPECT_FALSE(reopened.initializeLane(SavedRecordKind::MATCH, 2));
    EXPECT_FALSE(reopened.initializeLane(SavedRecordKind::MATCH, 2));
    EXPECT_FALSE(
    reopened.prepare(exact, SavedRecordKind::MATCH, 2, event, pdn.getMacAddress(), content));
    EXPECT_EQ(storage.writeAttempts, missingWitnessWrites);

    ASSERT_EQ(storage.write(NDN_MATCH_NAMESPACE, "offer_m_seq", "1"), 1u);
    const unsigned staleWitnessWrites = storage.writeAttempts;
    EXPECT_FALSE(reopened.initializeLane(SavedRecordKind::MATCH, 2));
    EXPECT_EQ(storage.writeAttempts, staleWitnessWrites);
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "offer_match", ""), artifact);

    // A witness number alone still cannot prove the exact legacy artifact.
    ASSERT_TRUE(verifyOrigin(original));
    ASSERT_EQ(storage.write(NDN_MATCH_NAMESPACE, "offer_m_seq", "2"), 1u);
    const unsigned matchingWitnessWrites = storage.writeAttempts;
    EXPECT_FALSE(reopened.initializeLane(SavedRecordKind::MATCH, 2));
    EXPECT_EQ(storage.writeAttempts, matchingWitnessWrites);
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "offer_match", ""), artifact);

    // Model the result of supervised reconciliation: the verified original's
    // digest and previously staffed route are both restored out of band.
    NdnCustodyGuard::Intent recovered;
    recovered.legacyNewest = 2;
    recovered.number = 2;
    ASSERT_EQ(
    mbedtls_sha256(original.canonicalBytes(), original.SIGNED_SIZE, recovered.digest.data(), 0), 0);
    ASSERT_TRUE(NdnCustodyGuard::writeOffer(storage, SavedRecordKind::MATCH, {}, recovered));
    ASSERT_NO_FATAL_FAILURE(pinRoute(storage));
    NdnRecordRelay relay(radio, matches, crashes, reopened, "", "", "", storage);
    relay.sync(false);
    deliver();
    ASSERT_EQ(matchOffers, 1u);
    EXPECT_EQ(ReceiptTestSigner::hex(matchFrame.canonicalBytes(), matchFrame.SIGNED_SIZE),
              artifact);
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "offer_match", ""), artifact);
}

TEST_F(NdnReceiptTests, crashSkipsOnlyAnExactUnprotectedGapInsideTheSealedLegacyExtent) {
    ASSERT_TRUE(storage.remove(NDN_MATCH_NAMESPACE, "guard_crash_a"));
    ASSERT_TRUE(storage.remove(NDN_MATCH_NAMESPACE, "guard_crash_b"));
    CrashRecord crash{};
    for (int i = 0; i < 22; ++i) {
        ASSERT_TRUE(crashes.append(crash));
    }
    NdnOriginStore origin(storage, originKey);
    ASSERT_TRUE(origin.initializeLane(SavedRecordKind::CRASH, 22));
    uint32_t protectedOffer = 0;
    uint32_t legacyNewest = 0;
    ASSERT_TRUE(origin.readCrashPendingBounds(protectedOffer, legacyNewest));

    uint32_t number = 0;
    ASSERT_TRUE(storage.remove(CRASH_LOG_NAMESPACE, "rec_3"));
    EXPECT_FALSE(crashes.readPending(number, crash, protectedOffer, legacyNewest));
    EXPECT_FALSE(crashes.markNdnSaved(14, legacyNewest));

    const std::string previous = R"({"id":3})";
    ASSERT_EQ(storage.write(CRASH_LOG_NAMESPACE, "rec_3", previous), previous.size());
    EXPECT_FALSE(crashes.readPending(number, crash, 13, legacyNewest));
    EXPECT_FALSE(crashes.readPending(number, crash, protectedOffer));
    ASSERT_TRUE(crashes.readPending(number, crash, protectedOffer, legacyNewest));
    EXPECT_EQ(number, 14u);
    storage.failNextRead = "rec_3";
    EXPECT_FALSE(crashes.markNdnSaved(14, legacyNewest));
    EXPECT_FALSE(crashes.markNdnSaved(15, legacyNewest));
    EXPECT_TRUE(crashes.markNdnSaved(14, legacyNewest));
    ASSERT_TRUE(crashes.readPending(number, crash));
    EXPECT_EQ(number, 15u);
}

TEST_F(NdnReceiptTests, crashCutoffCannotExpandAfterCrcErasureAndReset) {
    ASSERT_TRUE(storage.remove(NDN_MATCH_NAMESPACE, "guard_crash_a"));
    ASSERT_TRUE(storage.remove(NDN_MATCH_NAMESPACE, "guard_crash_b"));
    CrashRecord crash{};
    for (int i = 0; i < 12; ++i) {
        ASSERT_TRUE(crashes.append(crash));
    }
    NdnOriginStore origin(storage, originKey);
    ASSERT_TRUE(origin.initializeLane(SavedRecordKind::CRASH, 12));
    for (int i = 0; i < 10; ++i) {
        ASSERT_TRUE(crashes.append(crash));
    }
    storage.eraseOnRead = "rec_3";
    EXPECT_FALSE(crashes.markNdnSaved(14, 12));

    CrashRecordStore afterBoot(storage, NDN_MATCH_NAMESPACE);
    NdnOriginStore reopened(storage, originKey);
    uint32_t newest = 0;
    ASSERT_TRUE(afterBoot.readNewest(newest));
    ASSERT_EQ(newest, 22u);
    ASSERT_TRUE(reopened.initializeLane(SavedRecordKind::CRASH, newest));
    uint32_t protectedOffer = 0;
    uint32_t legacyNewest = 0;
    ASSERT_TRUE(reopened.readCrashPendingBounds(protectedOffer, legacyNewest));
    EXPECT_FALSE(afterBoot.markNdnSaved(14, legacyNewest));

    const std::string previous = R"({"id":3})";
    ASSERT_EQ(storage.write(CRASH_LOG_NAMESPACE, "rec_3", previous), previous.size());
    uint32_t number = 0;
    EXPECT_FALSE(afterBoot.readPending(number, crash, protectedOffer, legacyNewest));
    EXPECT_FALSE(afterBoot.markNdnSaved(14, legacyNewest));
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "ndnSaved", ""), "");
}

TEST_F(NdnReceiptTests, allowedBootstrapCannotReplaceLostRouteWithSurvivingOfferHistory) {
    ASSERT_NO_FATAL_FAILURE(checkIn());
    ASSERT_NO_FATAL_FAILURE(pinRoute(storage));
    ASSERT_TRUE(matches.append(matchRecord()));
    const std::string mac = ReceiptTestSigner::hex(ndn.getMacAddress(), 6);
    NdnOriginStore origin(storage, originKey);
    {
        NdnRecordRelay relay(radio, matches, crashes, origin, EVENT_ID, mac, signer.publicHex(),
                             storage, true);
        relay.sync(false);
        deliver();
        ASSERT_EQ(matchOffers, 1u);
    }
    for (const char* key : {"route_a", "route_b", "offer_match", "offer_m_seq"}) {
        ASSERT_TRUE(storage.remove(NDN_MATCH_NAMESPACE, key));
    }
    ReceiptTestSigner replacementSigner(173);
    NdnRecordRelay reopened(radio, matches, crashes, origin, EVENT_ID, mac,
                            replacementSigner.publicHex(), storage, true);
    reopened.sync(false);
    deliver();
    EXPECT_EQ(matchOffers, 1u);
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "route_a", ""), "");
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "route_b", ""), "");
}

TEST_F(NdnReceiptTests, survivingLegacyRouteDoesNotProveAnEmptyLaneNeverHadANumber) {
    ASSERT_NO_FATAL_FAILURE(checkIn());
    const NdnMatchRecord record = matchRecord();
    ASSERT_TRUE(matches.append(record));
    NdnOriginStore origin(storage, originKey);
    uint8_t content[sizeof(record)];
    std::memcpy(content, &record, sizeof(record));
    NdnOrigin::MatchFrame original{};
    ASSERT_TRUE(
    origin.prepare(original, SavedRecordKind::MATCH, 1, event, pdn.getMacAddress(), content));
    const std::string route =
    std::string(EVENT_ID) + ReceiptTestSigner::hex(ndn.getMacAddress(), 6) + signer.publicHex();
    ASSERT_EQ(storage.write(NDN_MATCH_NAMESPACE, "route_v1", route), route.size());
    ASSERT_EQ(storage.write(NDN_MATCH_NAMESPACE, "route_set", "1"), 1u);
    for (const char* key : {"guard_match_a", "guard_match_b", "queue_a", "queue_b", "m_0", "seq",
                            "offer_match", "offer_m_seq"}) {
        ASSERT_TRUE(storage.remove(NDN_MATCH_NAMESPACE, key));
    }

    uint32_t newest = 0;
    ASSERT_TRUE(matches.readNewest(newest));
    ASSERT_EQ(newest, 0u);
    NdnOriginStore reopened(storage, originKey);
    EXPECT_FALSE(reopened.initializeLane(SavedRecordKind::MATCH, newest));
    NdnOrigin::MatchFrame replacement{};
    EXPECT_FALSE(
    reopened.prepare(replacement, SavedRecordKind::MATCH, 1, event, pdn.getMacAddress(), content));
}
