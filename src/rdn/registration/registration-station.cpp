#include "registration/registration-station.hpp"

#include <algorithm>
#include <array>
#include <cstring>

#include <pb_decode.h>
#include <pb_encode.h>

#include "apps/uplink/rdn-topics.hpp"
#include "device/drivers/logger.hpp"

#define TAG "REG"

namespace {

template <size_t SIZE>
std::string encodeMessage(const pb_msgdesc_t* fields, const void* message) {
    std::array<uint8_t, SIZE> buffer{};
    pb_ostream_t stream = pb_ostream_from_buffer(buffer.data(), buffer.size());
    if (!pb_encode(&stream, fields, message)) {
        LOG_E(TAG, "message did not encode: %s", PB_GET_ERROR(&stream));
        return {};
    }
    return std::string(reinterpret_cast<const char*>(buffer.data()), stream.bytes_written);
}

template <typename BYTES>
void copyBytes(BYTES& to, const uint8_t* from, size_t size) {
    to.size = static_cast<pb_size_t>(size);
    std::memcpy(to.bytes, from, size);
}

void copyText(char (&to)[BandRecord::CODE_LENGTH + 1], const std::string& from) {
    const size_t length = std::min(from.size(), BandRecord::CODE_LENGTH);
    std::memcpy(to, from.data(), length);
    to[length] = '\0';
}

}  // namespace

RegistrationStation::RegistrationStation(const Config& config)
    : config(config)
    , scanId((config.bootCount << 16) | 1) {}

void RegistrationStation::loop(uint32_t nowMs) {
    if (config.nfc == nullptr) return;
    followBand();
    if (work != Work::NONE && retryIsDue(nowMs)) {
        if (work == Work::READ) {
            readBand(nowMs);
        } else {
            writeBand(nowMs);
        }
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
    ++scanId;
    tries = 0;
    if (band.uidLength != 0) {
        work = Work::READ;
    } else {
        work = Work::NONE;
        announce();
    }
}

void RegistrationStation::readBand(uint32_t nowMs) {
    NfcInterface::PageData block;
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
    if (work == Work::WRITE && message.scan_id == apply.scan_id &&
        std::strcmp(message.player_code, apply.player_code) == 0 &&
        message.write_pdn == apply.write_pdn) {
        return true;
    }
    if (message.scan_id != scanId || band.uidLength == 0) {
        report(message, alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAND_REMOVED);
    } else if (!BandRecord::isCode(message.player_code)) {
        report(message, alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAD_REQUEST);
    } else if (config.node == nullptr || !config.node->current().hasEvent) {
        report(message, alleycat_rdn_RegistrationResult_Outcome_OUTCOME_NO_EVENT);
    } else {
        apply = message;
        wanted.code = message.player_code;
        wanted.eventTag = BandRecord::tagOf(config.node->current().eventId);
        work = Work::WRITE;
        tries = 0;
    }
    return true;
}

void RegistrationStation::writeBand(uint32_t nowMs) {
    // Reading first both skips a write the band does not need and, on a retry,
    // finds one that landed although its answer was lost.
    NfcInterface::PageData block;
    const NfcInterface::PageData target = wanted.encode();
    bool holds = config.nfc->readBlock(BandRecord::BLOCK, block) && block == target;
    // Reading can turn up another band, which must not get this player. No scan
    // starts between here and the write.
    if (!(config.nfc->getTag() == band)) return;
    if (!holds) {
        holds = config.nfc->writeBlock(BandRecord::BLOCK, target) &&
                config.nfc->readBlock(BandRecord::BLOCK, block) && block == target;
    }
    if (!holds) {
        triedAtMs = nowMs;
        if (++tries < MAX_TRIES) return;
        finish(alleycat_rdn_RegistrationResult_Outcome_OUTCOME_BAND_WRITE_FAILED);
        return;
    }
    record = wanted;
    finish(apply.write_pdn ? alleycat_rdn_RegistrationResult_Outcome_OUTCOME_PDN_REMOVED
                           : alleycat_rdn_RegistrationResult_Outcome_OUTCOME_DONE);
}

void RegistrationStation::finish(alleycat_rdn_RegistrationResult_Outcome outcome) {
    work = Work::NONE;
    tries = 0;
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

void RegistrationStation::announce() {
    alleycat_rdn_BandScan message = alleycat_rdn_BandScan_init_zero;
    message.scan_id = scanId;
    copyBytes(message.band_id, band.uid.data(), band.uidLength);
    message.band_unreadable = unreadable;
    if (!record.code.empty()) {
        copyText(message.band_code, record.code);
        copyBytes(message.band_event_tag, record.eventTag.data(), record.eventTag.size());
    }
    scanToSend =
    encodeMessage<alleycat_rdn_BandScan_size>(alleycat_rdn_BandScan_fields, &message);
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
        if (config.mqtt->publish(RdnTopics::registrationResult(config.nodeId),
                                 resultsToSend.front(), 1, false) == 0) {
            return;
        }
        resultsToSend.pop_front();
    }
    if (!scanToSend.empty() && config.mqtt->publish(RdnTopics::registrationScan(config.nodeId),
                                                    scanToSend, 1, false) != 0) {
        scanToSend.clear();
    }
}
