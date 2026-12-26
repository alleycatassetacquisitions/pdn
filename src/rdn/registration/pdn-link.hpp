#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include "device/drivers/peer-comms-interface.hpp"
#include "device/drivers/serial-wrapper.hpp"
#include "device/serial-frame-parser.hpp"

/**
 * The PDN in a registration station's jack. HELLO frames on the cable say which
 * PDN it is and tell the PDN that this is a station; the player then goes
 * over ESP-NOW. While no PDN is there it listens on each of the jack's wirings in
 * turn, and sends nothing until it hears one. Runs on the main loop.
 */
class PdnLink {
public:
    /** The PDN on the cable, as it last answered. */
    struct Pdn {
        /** False until the PDN has said whether it has a player. */
        bool isKnown = false;
        std::array<uint8_t, 6> mac = {};
        /** Empty for a PDN with no player. */
        std::string code;

        /** True when both are the same PDN in the same state. */
        bool operator==(const Pdn& other) const {
            return isKnown == other.isKnown && mac == other.mac && code == other.code;
        }
    };

    /** How often the station says HELLO. The PDN allows STATION_SILENCE_MS between two. */
    static constexpr uint32_t HELLO_MS = 50;
    /** A PDN silent on the cable for this long is gone. It says HELLO every 20 ms. */
    static constexpr uint32_t PDN_SILENCE_MS = 300;
    /** How long each wiring is listened on: several of a PDN's HELLOs. */
    static constexpr uint32_t LISTEN_MS = 100;
    /** How often a PDN is asked while something is awaited from it, and otherwise. */
    static constexpr uint32_t ASK_MS = 200;
    static constexpr uint32_t WATCH_MS = 1000;

    /** Takes over the jack's bytes. Both must outlive the link. */
    PdnLink(HWSerialWrapper* jack, PeerCommsInterface* peerComms);
    /** Lets go of the jack and the packets. */
    ~PdnLink();
    /** The jack and the packet handler hold this object's address. */
    PdnLink(const PdnLink&) = delete;
    /** The jack and the packet handler hold this object's address. */
    PdnLink& operator=(const PdnLink&) = delete;

    /** Says HELLO, notices a PDN leaving and asks the one there. After the drivers' pass, so a
     * slow main loop does not read as an unplugged cable. */
    void loop(uint32_t nowMs);

    /** True while a PDN is on the cable, whether or not it has answered. */
    bool isPresent() const { return present; }
    /** The PDN there now; all empty for none. */
    const Pdn& current() const { return pdn; }

    /** Sends this player to the PDN with every question until it is told to stop. `player` is the
     * server's DevicePlayerResponse, passed on unread. */
    void offer(const std::string& code, const std::string& player);
    /** Goes back to only asking. */
    void stopOffering() {
        offered.clear();
        offeredPlayer.clear();
    }

private:
    void onHello(const HelloPayload& hello);
    void onReply(const uint8_t* fromMac, const uint8_t* data, size_t length);
    void listenOn(size_t nextWiring, uint32_t nowMs);
    void sayHello();
    void ask();

    HWSerialWrapper* jack;
    PeerCommsInterface* peerComms;
    SerialFrameParser parser;
    Pdn pdn;
    bool present = false;
    bool heardHello = false;
    uint32_t heardAtMs = 0;
    uint32_t helloAtMs = 0;
    uint32_t askedAtMs = 0;
    uint32_t listeningSinceMs = 0;
    size_t wiring = 0;
    bool askNow = false;
    std::string offered;
    std::string offeredPlayer;
};
