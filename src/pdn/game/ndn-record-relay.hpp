#pragma once

#include <array>
#include <optional>
#include <string_view>

#include <mbedtls/ecdsa.h>
#include <mbedtls/sha256.h>

#include "device/crash/crash-record-store.hpp"
#include "device/wireless-manager.hpp"
#include "game/ndn-custody-guard.hpp"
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
                   std::string_view macHex, std::string_view keyHex, StorageInterface& storage,
                   bool allowBootstrap = false, bool matchQueueReady = true,
                   bool crashQueueReady = true)
        : wirelessManager(wirelessManager)
        , matches(matches)
        , crashes(crashes)
        , originStore(originStore)
        , resender(&wirelessManager)
        , crashChannel(&wirelessManager, &resender, PktType::kCrashRecord, nullptr)
        , matchChannel(&wirelessManager, &resender, PktType::kMatchRecord, nullptr)
        , matchQueueReady(matchQueueReady)
        , crashQueueReady(crashQueueReady) {
        mbedtls_ecp_group_init(&group);
        mbedtls_ecp_point_init(&key);
        configured = configureRoute(storage, eventId, macHex, keyHex, allowBootstrap);
        if (!configured) return;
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
            crash.candidate.reset();
            match.candidate.reset();
            crash.window.invalidate();
            match.window.invalidate();
            return;
        }
        const bool crashReceived =
        processReceipt(crash, crashChannel, SavedRecordKind::CRASH,
                       [this](uint32_t number) { return crashes.markNdnSaved(number); });
        const bool matchReceived =
        processReceipt(match, matchChannel, SavedRecordKind::MATCH,
                       [this](uint32_t number) { return matches.markSaved(number); });
        resender.sync();
        if (crashQueueReady && !crashReceived && canOffer(crash)) {
            crash.nextOffer.setTimer(IDLE_RETRY_MS);
            uint32_t number = 0;
            CrashRecord record{};
            uint32_t protectedOffer = 0;
            if (originStore.readLatestOfferNumber(SavedRecordKind::CRASH, protectedOffer) &&
                crashes.readPending(number, record, protectedOffer)) {
                offer(crash, crashChannel, SavedRecordKind::CRASH, number,
                      encodeNdnCrashRecord(record));
            }
        }
        if (matchQueueReady && !matchReceived && canOffer(match)) {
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

    static bool hasNoOfferHistory(StorageInterface& storage) {
        for (SavedRecordKind kind : {SavedRecordKind::MATCH, SavedRecordKind::CRASH}) {
            NdnCustodyGuard::OfferReplicas replicas;
            const StorageReadResult result = NdnCustodyGuard::readOffer(storage, kind, replicas);
            if (result == StorageReadResult::ERROR || replicas.latest.number != 0) return false;
        }
        std::string legacy;
        for (const char* name : {"offer_match", "offer_m_seq", "offer_crash", "offer_c_seq"}) {
            if (storage.readString(NDN_MATCH_NAMESPACE, name, legacy) !=
                StorageReadResult::NOT_FOUND)
                return false;
        }
        return true;
    }

    bool configureRoute(StorageInterface& storage, std::string_view imageEvent,
                        std::string_view imageMac, std::string_view imageKey, bool allowBootstrap) {
        constexpr char ROUTE_KEY[] = "route_v1";
        constexpr char ROUTE_WITNESS[] = "route_set";
        constexpr char ROUTE_FIRST[] = "route_a";
        constexpr char ROUTE_SECOND[] = "route_b";
        constexpr size_t EVENT_LENGTH = 36;
        constexpr size_t MAC_LENGTH = 12;
        constexpr size_t KEY_LENGTH = 130;
        std::string first;
        std::string second;
        const StorageReadResult firstResult = NdnCustodyGuard::read(storage, ROUTE_FIRST, first);
        const StorageReadResult secondResult = NdnCustodyGuard::read(storage, ROUTE_SECOND, second);
        if (firstResult == StorageReadResult::ERROR || secondResult == StorageReadResult::ERROR ||
            (firstResult == StorageReadResult::FOUND && secondResult == StorageReadResult::FOUND &&
             first != second)) {
            LOG_E("NDN", "Custody route replicas disagree or are unreadable");
            return false;
        }
        std::string route;
        if (firstResult == StorageReadResult::FOUND || secondResult == StorageReadResult::FOUND) {
            route.swap(firstResult == StorageReadResult::FOUND ? first : second);
        } else {
            std::string witness;
            const StorageReadResult witnessResult =
            storage.readString(NDN_MATCH_NAMESPACE, ROUTE_WITNESS, witness);
            const StorageReadResult routeResult =
            storage.readString(NDN_MATCH_NAMESPACE, ROUTE_KEY, route);
            if (witnessResult == StorageReadResult::ERROR ||
                routeResult == StorageReadResult::ERROR ||
                (witnessResult == StorageReadResult::FOUND &&
                 (witness != "1" || routeResult != StorageReadResult::FOUND))) {
                LOG_E("NDN", "Uncertain legacy custody route");
                return false;
            }
            if (routeResult == StorageReadResult::NOT_FOUND) {
                if (!allowBootstrap) return false;
                if (!hasNoOfferHistory(storage)) {
                    LOG_E("NDN", "Cannot bootstrap a lost route over prior custody state");
                    return false;
                }
                if (imageEvent.size() != EVENT_LENGTH || imageMac.size() != MAC_LENGTH ||
                    imageKey.size() != KEY_LENGTH) {
                    LOG_E("NDN", "Incomplete or invalid custody route");
                    return false;
                }
                route.append(imageEvent).append(imageMac).append(imageKey);
            }
        }

        if (route.size() != EVENT_LENGTH + MAC_LENGTH + KEY_LENGTH) {
            LOG_E("NDN", "Invalid custody route length");
            return false;
        }
        const std::string_view routeView(route);
        const std::string_view mac = routeView.substr(EVENT_LENGTH, MAC_LENGTH);
        const std::string_view receiptKey = routeView.substr(EVENT_LENGTH + MAC_LENGTH);
        uint8_t point[65];
        if (!UUIDBytes::parse(route.substr(0, EVENT_LENGTH).c_str(), event) || event.isZero() ||
            !decodeHex(mac, ndnMac.data(), ndnMac.size()) || (ndnMac[0] & 1) != 0 ||
            ndnMac == std::array<uint8_t, 6>{} || !decodeHex(receiptKey, point, sizeof(point)) ||
            point[0] != 4 || mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_SECP256R1) != 0 ||
            mbedtls_ecp_point_read_binary(&group, &key, point, sizeof(point)) != 0 ||
            mbedtls_ecp_check_pubkey(&group, &key) != 0) {
            LOG_E("NDN", "Invalid custody route or verification key");
            return false;
        }
        if ((firstResult == StorageReadResult::NOT_FOUND &&
             !NdnCustodyGuard::write(storage, ROUTE_FIRST, route)) ||
            (secondResult == StorageReadResult::NOT_FOUND &&
             !NdnCustodyGuard::write(storage, ROUTE_SECOND, route))) {
            LOG_E("NDN", "Could not commit both custody route replicas");
            return false;
        }
        if ((!imageEvent.empty() && imageEvent != routeView.substr(0, EVENT_LENGTH)) ||
            (!imageMac.empty() && imageMac != mac) ||
            (!imageKey.empty() && imageKey != receiptKey)) {
            LOG_W("NDN", "Ignoring image custody route changes; keeping the persisted route");
        }
        return true;
    }

    struct Pending {
        uint32_t number = 0;
        uint16_t crc = 0;
        uint8_t digest[32]{};
        uint8_t signedDigest[32]{};
        SimpleTimer window;
        SimpleTimer nextOffer;
        std::optional<NdnSavedReceipt> candidate;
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
        if (mbedtls_sha256(frame.canonicalBytes(), frame.SIGNED_SIZE, pending.signedDigest, 0) !=
            0) {
            LOG_E("NDN", "Could not hash signed record");
            return;
        }
        const NdnOrigin::ReceiptPreimage message =
        NdnOrigin::receiptPreimage(ndnMac.data(), pending.signedDigest);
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
        // A receive drain may contain many public precheck matches; keep one per lane.
        if (pending.candidate) return;
        pending.window.updateTime();
        if (!pending.window.isRunning() || pending.window.expired() ||
            receipt.recordNumber != pending.number || receipt.contentCrc != pending.crc)
            return;
        pending.candidate = receipt;
    }

    template <class Frame, class MarkSaved>
    bool processReceipt(Pending& pending, ReliableChannel<Frame>& channel, SavedRecordKind kind,
                        MarkSaved markSaved) {
        if (!pending.candidate) return false;
        pending.window.updateTime();
        if (pending.window.expired()) {
            pending.candidate.reset();
            return false;
        }
        const bool valid = verify(pending.digest, pending.candidate->signature);
        pending.candidate.reset();
        if (!valid) return false;
        pending.window.invalidate();
        channel.cancel(ndnMac.data());
        if (originStore.hasCommittedOffer(kind, pending.number, pending.signedDigest) &&
            markSaved(pending.number)) {
            pending.nextOffer.invalidate();
        }
        return true;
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
    const bool matchQueueReady;
    const bool crashQueueReady;
    bool configured = false;
};
