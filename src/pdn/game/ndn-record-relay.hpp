#pragma once

#include <array>
#include <string_view>

#include <mbedtls/ecdsa.h>
#include <mbedtls/sha256.h>

#include "device/crash/crash-record-store.hpp"
#include "device/wireless-manager.hpp"
#include "game/ndn-match-store.hpp"
#include "game/ndn-origin-store.hpp"
#include "utils/simple-timer.hpp"
#include "wireless/crc16.hpp"
#include "wireless/reliable-channel.hpp"

/** Sends records to a provisioned NDN and admits only its signed saved receipts. */
class NdnRecordRelay {
public:
    /** The radio and local stores must outlive the relay. */
    NdnRecordRelay(WirelessManager& wirelessManager, NdnMatchStore& matches,
                   CrashRecordStore& crashes, NdnOriginStore& originStore, const char* eventId,
                   std::string_view macHex, std::string_view keyHex)
        : wirelessManager(wirelessManager)
        , matches(matches)
        , crashes(crashes)
        , originStore(originStore)
        , resender(&wirelessManager)
        , crashChannel(&wirelessManager, &resender, PktType::kCrashRecord, nullptr)
        , matchChannel(&wirelessManager, &resender, PktType::kMatchRecord, nullptr) {
        mbedtls_ecp_group_init(&group);
        mbedtls_ecp_point_init(&key);
        uint8_t point[65];
        configured = UUIDBytes::parse(eventId, event) && !event.isZero() &&
                     decodeHex(macHex, ndnMac.data(), ndnMac.size()) && (ndnMac[0] & 1) == 0 &&
                     ndnMac != std::array<uint8_t, 6>{} &&
                     decodeHex(keyHex, point, sizeof(point)) && point[0] == 4 &&
                     mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
                     mbedtls_ecp_point_read_binary(&group, &key, point, sizeof(point)) == 0 &&
                     mbedtls_ecp_check_pubkey(&group, &key) == 0;
        if (!configured) {
            if (!macHex.empty() || !keyHex.empty()) {
                LOG_E("NDN", "Invalid receipt route or verification key");
            }
            return;
        }
        // Authenticated binding below, not the unauthenticated seqId, decides duplicates.
        wirelessManager.setEspNowPacketHandler(
        PktType::kRecordAck,
        [](const uint8_t* from, const uint8_t* data, size_t size, void* context) {
            static_cast<NdnRecordRelay*>(context)->onReceipt(from, data, size);
        },
        this);
    }

    /** Releases the receive slot and the verifier's public-key context. */
    ~NdnRecordRelay() {
        if (configured) wirelessManager.clearEspNowPacketHandler(PktType::kRecordAck);
        mbedtls_ecp_point_free(&key);
        mbedtls_ecp_group_free(&group);
    }

    /** A single relay owns its radio callbacks. */
    NdnRecordRelay(const NdnRecordRelay&) = delete;
    /** Do not replace an active callback owner by assignment. */
    NdnRecordRelay& operator=(const NdnRecordRelay&) = delete;

    /** Retries only in an ESP-NOW gameplay-safe window. */
    void sync(bool gameplayActive) {
        if (!configured) return;
        if (gameplayActive || !wirelessManager.isEspNowReady()) {
            crashChannel.cancel(ndnMac.data());
            matchChannel.cancel(ndnMac.data());
            return;
        }
        resender.sync();
        if (canOffer(crash)) {
            crash.nextOffer.setTimer(IDLE_RETRY_MS);
            uint32_t number = 0;
            CrashRecord record{};
            if (crashes.readPending(number, record)) {
                offer(crash, crashChannel, SavedRecordKind::CRASH, number,
                      encodeNdnCrashRecord(record));
            }
        }
        if (canOffer(match)) {
            match.nextOffer.setTimer(IDLE_RETRY_MS);
            uint32_t number = 0;
            NdnMatchRecord record{};
            if (matches.readPending(number, record)) {
                offer(match, matchChannel, SavedRecordKind::MATCH, number, record);
            }
        }
    }

private:
    static constexpr unsigned long RECEIPT_WINDOW_MS = 1500;
    static constexpr unsigned long IDLE_RETRY_MS = 12000;

    struct Pending {
        uint32_t number = 0;
        uint16_t crc = 0;
        uint8_t digest[32]{};
        SimpleTimer window;
        SimpleTimer nextOffer;
    };

    static bool canOffer(Pending& pending) {
        pending.nextOffer.updateTime();
        return !pending.nextOffer.isRunning() || pending.nextOffer.expired();
    }

    template <class Frame, class Record>
    void offer(Pending& pending, ReliableChannel<Frame>& channel, SavedRecordKind kind,
               uint32_t number, const Record& record) {
        Frame frame{};
        uint8_t content[sizeof(record)];
        std::memcpy(content, &record, sizeof(record));
        const uint8_t* origin = wirelessManager.getMacAddress();
        if (std::memcmp(origin, ndnMac.data(), ndnMac.size()) == 0 ||
            !originStore.prepare(frame, kind, number, event, origin, content))
            return;
        uint8_t signedDigest[32];
        if (mbedtls_sha256(frame.canonicalBytes(), frame.SIGNED_SIZE, signedDigest, 0) != 0) {
            LOG_E("NDN", "Could not hash signed record");
            return;
        }
        const NdnOrigin::ReceiptPreimage message =
        NdnOrigin::receiptPreimage(ndnMac.data(), signedDigest);
        if (mbedtls_sha256(message.data(), message.size(), pending.digest, 0) != 0) {
            LOG_E("NDN", "Could not hash pending record");
            return;
        }
        pending.number = number;
        pending.crc = crc16(frame.content, sizeof(frame.content));
        pending.window.setTimer(RECEIPT_WINDOW_MS);
        channel.sendReliable(ndnMac.data(), frame);
    }

    void onReceipt(const uint8_t* from, const uint8_t* data, size_t size) {
        if (size != sizeof(NdnSavedReceipt) || std::memcmp(from, ndnMac.data(), 6) != 0) return;
        NdnSavedReceipt receipt;
        std::memcpy(&receipt, data, sizeof(receipt));
        const bool isMatch = receipt.kind == static_cast<uint8_t>(SavedRecordKind::MATCH);
        if (!isMatch && receipt.kind != static_cast<uint8_t>(SavedRecordKind::CRASH)) return;
        Pending& pending = isMatch ? match : crash;
        pending.window.updateTime();
        if (!pending.window.isRunning() || pending.window.expired() ||
            receipt.recordNumber != pending.number || receipt.contentCrc != pending.crc ||
            !verify(pending.digest, receipt.signature))
            return;

        pending.window.invalidate();
        if (isMatch)
            matchChannel.cancel(ndnMac.data());
        else
            crashChannel.cancel(ndnMac.data());
        if (isMatch ? matches.markSaved(pending.number) : crashes.markNdnSaved(pending.number)) {
            pending.nextOffer.invalidate();
        }
    }

    bool verify(const uint8_t (&digest)[32], const uint8_t (&signature)[64]) {
        mbedtls_mpi r;
        mbedtls_mpi s;
        mbedtls_mpi_init(&r);
        mbedtls_mpi_init(&s);
        const bool valid = mbedtls_mpi_read_binary(&r, signature, 32) == 0 &&
                           mbedtls_mpi_read_binary(&s, signature + 32, 32) == 0 &&
                           mbedtls_ecdsa_verify(&group, digest, sizeof(digest), &key, &r, &s) == 0;
        mbedtls_mpi_free(&s);
        mbedtls_mpi_free(&r);
        return valid;
    }

    static bool decodeHex(std::string_view text, uint8_t* bytes, size_t count) {
        if (text.size() != count * 2) return false;
        for (size_t i = 0; i < count; ++i) {
            const unsigned high = hexDigit(text[2 * i]);
            const unsigned low = hexDigit(text[2 * i + 1]);
            if (high > 15 || low > 15) return false;
            bytes[i] = static_cast<uint8_t>(high * 16 + low);
        }
        return true;
    }

    static unsigned hexDigit(char digit) {
        if (digit >= '0' && digit <= '9') return digit - '0';
        if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
        if (digit >= 'A' && digit <= 'F') return digit - 'A' + 10;
        return 16;
    }

    WirelessManager& wirelessManager;
    NdnMatchStore& matches;
    CrashRecordStore& crashes;
    NdnOriginStore& originStore;
    UUIDBytes event;
    Resender resender;
    ReliableChannel<NdnOrigin::CrashFrame> crashChannel;
    ReliableChannel<NdnOrigin::MatchFrame> matchChannel;
    mbedtls_ecp_group group;
    mbedtls_ecp_point key;
    std::array<uint8_t, 6> ndnMac{};
    Pending crash;
    Pending match;
    bool configured = false;
};
