#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <string>

#include "alleycat-server/rdn-registration.pb.h"
#include "device/drivers/mqtt-client-interface.hpp"
#include "device/drivers/nfc-interface.hpp"
#include "device/rdn-config.hpp"
#include "registration/band-record.hpp"
#include "registration/pdn-link.hpp"

/**
 * The registration station (Linking Data Node, LDN): it tells Mission Control
 * which band is on the reader and which PDN is in the jack, writes the player it is
 * told to, reads that back and reports how it went. Mission Control holds the session and makes
 * every decision; nothing here outlives a restart.
 *
 * An apply that asks for the PDN too writes the band first, then gives the PDN the
 * player. With no band on the reader it is for the PDN alone. One that clears the band
 * makes its block blank, and never touches the PDN. While the PDN is being
 * given its player, a band lifted or placed is noticed only once that ends.
 *
 * Runs on the main loop. A band read or write holds it for tens of milliseconds.
 */
class RegistrationStation {
public:
    struct Config {
        NfcInterface* nfc = nullptr;
        /** Null on a station with no jack, whose PDN steps then end as PDN_REMOVED. */
        PdnLink* pdn = nullptr;
        MqttClientInterface* mqtt = nullptr;
        /** Where the current event comes from. */
        const RdnConfigKeeper* node = nullptr;
        uint8_t nodeId = 0;
        /** Boots so far. It starts the scan ids, so an answer to a scan from before a restart
         * matches nothing. */
        uint32_t bootCount = 0;
    };

    /** How long to leave the reader before trying a band again: it needs a scan in between. */
    static constexpr uint32_t RETRY_MS = 300;
    /** Tries at reading or writing one band. */
    static constexpr uint8_t MAX_TRIES = 4;
    /** How long a PDN has to confirm its player. It is sent again every PdnLink::ASK_MS. */
    static constexpr uint32_t PDN_WRITE_MS = 3000;

    /** Everything `config` points at must outlive the station. */
    explicit RegistrationStation(const Config& config);

    /** Follows the band on the reader and moves a read, write or unsent message along. */
    void loop(uint32_t nowMs);

    /** Takes a RegistrationApply. False when the bytes are not one. */
    bool receive(const std::string& payload);

private:
    void followBand();
    void readBand(uint32_t nowMs);
    void writeBand(uint32_t nowMs);
    /** Begins giving the PDN there its player, or ends the write when there is none. */
    void startPdnWrite();
    void writePdn(uint32_t nowMs);
    void announce();
    /** The PDN to tell Mission Control of: none until it has said whether it has a player. */
    PdnLink::Pdn answeredPdn() const;
    /** Ends the write under way. */
    void finish(alleycat_rdn_RegistrationResult_Outcome outcome);
    /** Queues the answer to `request`; work under way goes on. */
    void report(const alleycat_rdn_RegistrationApply& request,
                alleycat_rdn_RegistrationResult_Outcome outcome);
    void sendPending();
    bool retryIsDue(uint32_t nowMs) const { return tries == 0 || nowMs - triedAtMs >= RETRY_MS; }

    enum class Work : uint8_t { NONE, READ, WRITE, WRITE_PDN };

    Config config;
    Work work = Work::NONE;
    uint8_t tries = 0;
    uint32_t triedAtMs = 0;

    NfcTag band;
    BandRecord record;
    bool unreadable = false;
    uint32_t scanId;
    /** The first scan of the band on the reader now; later ones name another PDN. */
    uint32_t placementScanId;

    /** What the write under way puts on the band, empty to clear it, and the apply that asked for
     * it. */
    BandRecord wanted;
    alleycat_rdn_RegistrationApply apply = alleycat_rdn_RegistrationApply_init_zero;

    /** Encoded and not yet taken by the broker session; empty for none. */
    std::string scanToSend;
    /** The PDN the last scan named, and the one the apply under way is for. */
    PdnLink::Pdn announcedPdn;
    std::array<uint8_t, 6> writingPdn = {};
    uint32_t pdnWriteAtMs = 0;
    std::deque<std::string> resultsToSend;
    /** The connection the current scan was last announced on. */
    uint32_t announcedOn = 0;
};
