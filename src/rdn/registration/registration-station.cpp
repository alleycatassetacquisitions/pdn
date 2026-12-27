#include "registration/registration-station.hpp"

#include <array>
#include <cstring>

#include <pb_decode.h>
#include <pb_encode.h>

#include "apps/uplink/rdn-topics.hpp"
#include "device/drivers/logger.hpp"

#define TAG "REG"

namespace {

template <size_t SIZE> std::string encodeMessage(const pb_msgdesc_t* fields, const void* message) {
    std::array<uint8_t, SIZE> buffer{};
    pb_ostream_t stream = pb_ostream_from_buffer(buffer.data(), buffer.size());
    if (!pb_encode(&stream, fields, message)) {
        LOG_E(TAG, "message did not encode: %s", PB_GET_ERROR(&stream));
        return {};
    }
    return std::string(reinterpret_cast<const char*>(buffer.data()), stream.bytes_written);
}

template <typename BYTES> void copyBytes(BYTES& to, const uint8_t* from, size_t size) {
    to.size = static_cast<pb_size_t>(size);
    std::memcpy(to.bytes, from, size);
}

void copyText(char (&to)[PLAYER_CODE_LENGTH + 1], const std::string& from) {
    to[from.copy(to, PLAYER_CODE_LENGTH)] = '\0';
}

}  // namespace

RegistrationStation::RegistrationStation(const Config& config)
    : config(config)
    , scanId((config.bootCount << 16) | 1)
    , placementScanId(scanId) {}

void RegistrationStation::loop(uint32_t nowMs) {
    if (config.pdn != nullptr) config.pdn->loop(nowMs);
    if (work == Work::WRITE_PDN) {
        writePdn(nowMs);
    } else {
        followBand();
    }
    if ((work == Work::READ || work == Work::WRITE) && retryIsDue(nowMs)) {
        if (work == Work::READ) {
            readBand(nowMs);
        } else {
            writeBand(nowMs);
        }
    }
    if (work == Work::NONE && !(answeredPdn() == announcedPdn)) {
        announce();
    }
    sendPending();
}

void RegistrationStation::followBand() {
    const NfcTag seen = config.nfc->getTag();
    if (seen == band) return;
    if (work == Work::WRITE) finish(alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAND_REMOVED);
    band = seen;
    record = {};
    unreadable = false;
    placementScanId = ++scanId;
    tries = 0;
    if (band.uidLength != 0) {
        work = Work::READ;
    } else {
        work = Work::NONE;
        announce();
    }
}

void RegistrationStation::readBand(uint32_t nowMs) {
    NfcInterface::BlockData block;
    const bool isRead = config.nfc->readBlock(BandRecord::BLOCK, block);
    // Reading can turn up another band; followBand starts again with that one.
    if (!(config.nfc->getTag() == band)) return;
    if (isRead) {
        record = BandRecord::decode(block);
    } else {
        triedAtMs = nowMs;
        // Lifted, more likely than broken: followBand settles which.
        if (++tries < MAX_TRIES) return;
        unreadable = true;
        LOG_W(TAG, "the band on the reader does not read");
    }
    work = Work::NONE;
    tries = 0;
    announce();
}

bool RegistrationStation::receive(const std::string& payload) {
    alleycat_rdn_RegistrationApply message = alleycat_rdn_RegistrationApply_init_zero;
    pb_istream_t stream =
    pb_istream_from_buffer(reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
    if (!pb_decode(&stream, alleycat_rdn_RegistrationApply_fields, &message)) return false;
    // The broker may deliver one twice; the write under way answers both.
    if ((work == Work::WRITE || work == Work::WRITE_PDN) && message.scan_id == apply.scan_id &&
        std::strcmp(message.player_code, apply.player_code) == 0 &&
        message.write_pdn == apply.write_pdn && message.clear_band == apply.clear_band &&
        message.player.size == apply.player.size &&
        std::memcmp(message.player.bytes, apply.player.bytes, message.player.size) == 0) {
        return true;
    }
    // With no band an apply can still be for the PDN, which only loop() can give it to.
    const bool isPdnAlone = message.write_pdn && !message.clear_band;
    const bool hasTarget = band.uidLength != 0 || isPdnAlone;
    if (message.scan_id != scanId || !hasTarget) {
        // An earlier scan of this band named a PDN that has since left.
        const bool isPdnGone = message.scan_id >= placementScanId && message.scan_id < scanId;
        report(message, isPdnGone ? alleycat_rdn_RegistrationResult_Outcome_OUTCOME_PDN_REMOVED
                                  : alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAND_REMOVED);
    } else if (message.clear_band) {
        if (message.player_code[0] != '\0' || message.write_pdn || message.player.size != 0) {
            report(message, alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAD_REQUEST);
            return true;
        }
        if (config.pdn != nullptr) config.pdn->stopOffering();
        apply = message;
        wanted = {};
        work = Work::WRITE;
        tries = 0;
    } else if (!isPlayerCode(message.player_code) ||
               (message.write_pdn && message.player.size == 0)) {
        report(message, alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAD_REQUEST);
    } else if (!config.node->current().hasEvent) {
        report(message, alleycat_rdn_RegistrationResult_Outcome_OUTCOME_NO_EVENT);
    } else {
        if (config.pdn != nullptr) config.pdn->stopOffering();
        apply = message;
        wanted.code = message.player_code;
        wanted.eventTag = BandRecord::tagOf(config.node->current().eventId);
        // The PDN Mission Control was shown, so another plugged in meanwhile never gets this player.
        if (config.pdn != nullptr) {
            writingPdn = announcedPdn.isKnown ? announcedPdn.mac : config.pdn->current().mac;
        }
        if (band.uidLength != 0) {
            work = Work::WRITE;
            tries = 0;
        } else {
            startPdnWrite();
        }
    }
    return true;
}

void RegistrationStation::writeBand(uint32_t nowMs) {
    // Reading first both skips a write the band does not need and, on a retry,
    // finds one that landed although its answer was lost.
    NfcInterface::BlockData block;
    const NfcInterface::BlockData target =
    apply.clear_band ? NfcInterface::BlockData{} : wanted.encode();
    bool holds = config.nfc->readBlock(BandRecord::BLOCK, block) && block == target;
    // Reading can turn up another band, which must not get this player. No scan
    // starts between here and the write.
    if (!(config.nfc->getTag() == band)) return;
    if (!holds) {
        holds = config.nfc->writeBlock(BandRecord::BLOCK, target) &&
                config.nfc->readBlock(BandRecord::BLOCK, block) && block == target;
        // Another blank band would read back just like the one cleared.
        if (!(config.nfc->getTag() == band)) return;
    }
    if (!holds) {
        triedAtMs = nowMs;
        if (++tries < MAX_TRIES) return;
        finish(alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAND_WRITE_FAILED);
        return;
    }
    record = wanted;
    if (!apply.write_pdn) {
        finish(alleycat_rdn_RegistrationResult_Outcome_OUTCOME_DONE);
    } else {
        startPdnWrite();
    }
}

void RegistrationStation::startPdnWrite() {
    if (config.pdn == nullptr || !config.pdn->isPresent() ||
        config.pdn->current().mac != writingPdn) {
        finish(alleycat_rdn_RegistrationResult_Outcome_OUTCOME_PDN_REMOVED);
        return;
    }
    work = Work::WRITE_PDN;
    tries = 0;
}

void RegistrationStation::writePdn(uint32_t nowMs) {
    // Timed from the first pass: an apply arrives between passes, with no time of its own.
    if (tries == 0) {
        tries = 1;
        pdnWriteAtMs = nowMs;
    }
    const PdnLink::Pdn& pdn = config.pdn->current();
    if (!config.pdn->isPresent() || pdn.mac != writingPdn) {
        finish(alleycat_rdn_RegistrationResult_Outcome_OUTCOME_PDN_REMOVED);
    } else if (pdn.isKnown && !pdn.code.empty()) {
        // The PDN's own answer is the read-back. Another code means it already had a player.
        finish(pdn.code == wanted.code
               ? alleycat_rdn_RegistrationResult_Outcome_OUTCOME_DONE
               : alleycat_rdn_RegistrationResult_Outcome_OUTCOME_PDN_WRITE_FAILED);
    } else if (nowMs - pdnWriteAtMs >= PDN_WRITE_MS) {
        finish(alleycat_rdn_RegistrationResult_Outcome_OUTCOME_PDN_WRITE_FAILED);
    } else {
        config.pdn->offer(
        wanted.code,
        std::string(reinterpret_cast<const char*>(apply.player.bytes), apply.player.size));
    }
}

void RegistrationStation::finish(alleycat_rdn_RegistrationResult_Outcome outcome) {
    work = Work::NONE;
    tries = 0;
    if (config.pdn != nullptr) config.pdn->stopOffering();
    report(apply, outcome);
}

void RegistrationStation::report(const alleycat_rdn_RegistrationApply& request,
                                 alleycat_rdn_RegistrationResult_Outcome outcome) {
    alleycat_rdn_RegistrationResult message = alleycat_rdn_RegistrationResult_init_zero;
    message.scan_id = request.scan_id;
    message.outcome = outcome;
    // The band is named only when it is the one the apply was for.
    if (request.scan_id == scanId) copyBytes(message.band_id, band.uid.data(), band.uidLength);
    copyText(message.player_code, request.player_code);
    resultsToSend.push_back(encodeMessage<alleycat_rdn_RegistrationResult_size>(
    alleycat_rdn_RegistrationResult_fields, &message));
    LOG_I(TAG, "scan %lu: outcome %d", static_cast<unsigned long>(request.scan_id),
          static_cast<int>(outcome));
}

PdnLink::Pdn RegistrationStation::answeredPdn() const {
    return config.pdn != nullptr && config.pdn->current().isKnown ? config.pdn->current()
                                                                  : PdnLink::Pdn{};
}

void RegistrationStation::announce() {
    const PdnLink::Pdn pdnNow = answeredPdn();
    // Another PDN, or none, starts a new scan: an apply for the one named before must not reach it.
    if (announcedPdn.isKnown && pdnNow.mac != announcedPdn.mac) ++scanId;
    announcedPdn = pdnNow;
    alleycat_rdn_BandScan message = alleycat_rdn_BandScan_init_zero;
    message.scan_id = scanId;
    copyBytes(message.band_id, band.uid.data(), band.uidLength);
    message.band_unreadable = unreadable;
    if (!record.code.empty()) {
        copyText(message.band_code, record.code);
        copyBytes(message.band_event_tag, record.eventTag.data(), record.eventTag.size());
    }
    if (announcedPdn.isKnown) {
        message.pdn_state = announcedPdn.code.empty() ? alleycat_rdn_PdnState_PDN_STATE_NO_PLAYER
                                                      : alleycat_rdn_PdnState_PDN_STATE_HAS_PLAYER;
        copyBytes(message.pdn_mac, announcedPdn.mac.data(), announcedPdn.mac.size());
        copyText(message.pdn_code, announcedPdn.code);
    }
    scanToSend = encodeMessage<alleycat_rdn_BandScan_size>(alleycat_rdn_BandScan_fields, &message);
}

void RegistrationStation::sendPending() {
    if (config.mqtt == nullptr || !config.mqtt->isConnected()) return;
    // Mission Control may have missed the scan with the old connection.
    if (announcedOn != config.mqtt->connectionCount()) {
        announcedOn = config.mqtt->connectionCount();
        if (scanToSend.empty() && work != Work::READ) announce();
    }
    // Results first: they answer scans before the one waiting.
    while (!resultsToSend.empty()) {
        if (!config.mqtt->publish(RdnTopics::registrationResult(config.nodeId),
                                  resultsToSend.front(), 1, false)) {
            return;
        }
        resultsToSend.pop_front();
    }
    if (!scanToSend.empty() && config.mqtt->publish(RdnTopics::registrationScan(config.nodeId),
                                                    scanToSend, 1, false)) {
        scanToSend.clear();
    }
}
