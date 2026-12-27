#pragma once

#include <cstddef>
#include <cstdint>

//PktType determines which callback will handle the packet on the receiving end
enum class PktType : uint8_t {
    kPlayerInfoBroadcast = 0,
    // NOLINTNEXTLINE(readability-identifier-naming)
    kMatchCommand = 1,
    kDebugPacket = 2,
    kChainGameEvent = 6,
    kChainConfirm = 7,
    kRoleAnnounce = 8,
    kChainGameEventAck = 10,
    kShootoutCommand = 11,
    kShootoutCommandAck = 12,
    kSymbolMatchCommand = 13,
    kFdnConnect = 14,
    kPdnConnectionContext = 15,
    kFdnConnectionContext = 16,
    kConnectionAnnounce = 17,
    kDisconnectReport = 18,
    kHeadTransfer = 19,
    // The lint runs only on lines a commit adds, so this new member trips the
    // UPPER_CASE enum-constant rule its grandfathered siblings never see. It keeps
    // their kFoo spelling rather than splitting the enum across two conventions.
    // NOLINTNEXTLINE(readability-identifier-naming)
    kChainJoin = 20,
    // Retired crash report slot. Keep its number separate from peer protocols.
    // NOLINTNEXTLINE(readability-identifier-naming)
    kCrashLog = 21,
    // NOLINTNEXTLINE(readability-identifier-naming)
    kFirmwareUpdate = 22,
    // NOLINTNEXTLINE(readability-identifier-naming)
    kCrashRecord = 23,
    // NOLINTNEXTLINE(readability-identifier-naming)
    kMatchRecord = 24,
    // NOLINTNEXTLINE(readability-identifier-naming)
    kRecordAck = 25,
    // An RDN's place in the backhaul tree, broadcast as its parent heartbeat.
    // NOLINTNEXTLINE(readability-identifier-naming)
    kRdnBeat = 26,
    // A registration station asking the PDN on its cable for its player, or giving it one.
    // NOLINTNEXTLINE(readability-identifier-naming)
    kStationQuery = 27,
    // NOLINTNEXTLINE(readability-identifier-naming)
    kPdnPlayerState = 28,
    kNumPacketTypes  // Not a real packet type, DO NOT USE
};

// A player's identity + game state, exchanged once per jack connection so a
// neighbour knows who it is plugged into. Packed: the struct layout IS the
// wire format (both ends run the same firmware). RDC never reads these fields —
// it forwards the profile to the game layer opaquely.
struct PlayerProfile {
    uint16_t userId;   // 0xFFFF while unregistered
    uint8_t gameRole;  // 1 = hunter, 0 = bounty
    uint8_t allegiance;
    char faction[8];
    char name[16];
} __attribute__((packed));

// PDN-to-neighbour connection context. seqId is stamped by the ReliableChannel.
// chainRole is the sender's own ChainRole as of the send (0 = standalone), recorded
// by the receiver. The peer's device kind arrives out-of-band in HELLO and picks
// which context struct to decode.
struct PdnConnectionContext {
    uint8_t seqId;
    uint8_t chainRole;
    PlayerProfile player;
} __attribute__((packed));

// FDN cabled peer context; the legacy UTC slot is sent as zero and ignored.
struct FdnProfile {
    int64_t utcUnixMs;
} __attribute__((packed));

// FDN-to-neighbour connection context; same header as PdnConnectionContext, FDN body.
struct FdnConnectionContext {
    uint8_t seqId;
    uint8_t chainRole;
    FdnProfile fdn;
} __attribute__((packed));

// Frozen: older builds must parse a newer build's firmware frames (this header, kFirmwareUpdate,
// FirmwareChunkHeader, FIRMWARE_CHUNK_SIZE, ESPNOW_CHANNEL) or they can only be updated over USB.
struct DataPktHdr
{
    PktType packetType;
} __attribute__((packed));
static_assert(sizeof(DataPktHdr) == 1, "older builds parse firmware frames with a one-byte header");

// ---- Registration station (LDN) and the PDN on its cable ----

/** A side that hears another version ignores the frame. */
constexpr uint8_t STATION_PROTOCOL_VERSION = 2;
/** ASCII digits, with no terminator on the wire. */
constexpr size_t PLAYER_CODE_LENGTH = 4;

/** True for exactly PLAYER_CODE_LENGTH ASCII digits, up to the terminator. */
constexpr bool isPlayerCode(const char* text) {
    for (size_t i = 0; i < PLAYER_CODE_LENGTH; i++) {
        if (text[i] < '0' || text[i] > '9') return false;
    }
    return text[PLAYER_CODE_LENGTH] == '\0';
}
/** The longest player a station passes on, as the server encoded it. */
constexpr size_t STATION_PLAYER_MAX_BYTES = 1024;

/** With a code, the player follows: the server's DevicePlayerResponse, to the end of the frame. */
struct StationQueryPayload {
    uint8_t version;
    /** The player to take; all zero bytes to only ask. */
    char code[PLAYER_CODE_LENGTH];
    /** The time now, for a PDN that has not been online; 0 when the station does not know it. */
    int64_t utcUnixMs;
} __attribute__((packed));

enum class PdnPlayerState : uint8_t {
    /** Neither has a player nor can take one now. */
    NOT_READY = 0,
    /** On the Pairing Code screen. */
    NO_PLAYER = 1,
    HAS_PLAYER = 2,
};

struct PdnPlayerStatePayload {
    uint8_t version;
    PdnPlayerState state;
    /** The player's code with HAS_PLAYER; zero bytes otherwise. */
    char code[PLAYER_CODE_LENGTH];
} __attribute__((packed));

struct ChainConfirmPayload
{
    uint8_t originatorMac[6];
    uint8_t seqId;
} __attribute__((packed));

// Sent by a supporter straight to the challenger whose MAC reached it through the
// role-announce cascade. The cascade only ever travels downstream, so this is
// the sole evidence a challenger gets that a device more than one cable away
// follows it — and the only thing that lets that device's press count.
// challengerMac is the challenger the sender believes in, so a frame that arrives
// by radio accident cannot enrol anyone in the wrong chain's roster.
struct ChainJoinPayload {
    uint8_t challengerMac[6];
    uint8_t seqId;
} __attribute__((packed));

struct RoleAnnouncePayload
{
    uint8_t challengerMac[6];
    uint8_t seqId;
} __attribute__((packed));

struct ChainGameEventAckPayload
{
    uint8_t seqId;
} __attribute__((packed));

enum class ShootoutCmd : uint8_t {
    CONFIRM = 0,
    BRACKET = 1,
    MATCH_START = 2,
    MATCH_RESULT = 3,
    TOURNAMENT_END = 4,
    ABORT = 5,
    // Coordinator -> members on ring closure. Carries the ring roster because
    // only the head's RDC serves one; every other member gets its copy here.
    RING_CLOSED = 6,
};

struct ShootoutPacket
{
    ShootoutCmd cmd;
    uint8_t     seqId;   // nonzero for reliable commands; 0 = no ack expected
    uint8_t     payload[];
} __attribute__((packed));

struct ShootoutAckPayload
{
    ShootoutCmd cmd;
    uint8_t     seqId;
} __attribute__((packed));

// ---- Head roster management ----
// Point-to-point ReliableChannel payloads; the chain head is the sole consumer.
// seqId is stamped by the channel on send.

// Head-roster capacity, sized to the event envelope rather than to a frame: a
// single ESP-NOW v2 HeadTransfer frame holds well over a hundred (member,
// upstream) pairs, so framing is not what bounds this.
//
// Overflow contract: past this cap the head drops the announce, and the member
// cannot learn that. SEND_SUCCESS on the announce is the only delivery signal
// the no-ack design has, and the radio acks a frame the head then discards, so
// the member's HELLO confirmed bit rises while it is absent from the roster.
// The cap is set past any real chain so the divergence is unreachable in
// practice; closing it would need an admission reply the design excludes.
constexpr uint8_t MAX_CHAIN_MEMBERS = 64;

// Sent by a newly joined member directly to the head it read from its upstream
// neighbour's HELLO. upstreamMac names the sender's direct upstream (INPUT) peer.
struct ConnectionAnnouncePayload {
    uint8_t seqId;
    uint8_t upstreamMac[6];
} __attribute__((packed));

// Sent to the head by the upstream neighbour of a departed member — the only
// node that observes the HELLO timeout of a non-adjacent (to the head) link.
struct DisconnectReportPayload {
    uint8_t seqId;
    uint8_t disconnectedMac[6];
} __attribute__((packed));

// Sent once by a demoted head to its successor; the only place a member list
// ever travels, and it is a single unicast. Entries are (member, upstream)
// pairs — memberMacs[i]'s recorded direct upstream is upstreamMacs[i] — so the
// receiver keeps the chain's true order instead of flattening every
// transferred member onto the demoted head. At MAX_CHAIN_MEMBERS=64 this is
// 770 bytes. The ceiling is the driver's reliable-payload budget
// (MAX_PKT_DATA_SIZE, one ESP-NOW v2 frame), asserted where the driver includes
// this header.
struct HeadTransferPayload {
    uint8_t seqId;
    uint8_t memberCount;
    uint8_t memberMacs[MAX_CHAIN_MEMBERS][6];
    uint8_t upstreamMacs[MAX_CHAIN_MEMBERS][6];
} __attribute__((packed));

constexpr uint16_t FIRMWARE_CHUNK_SIZE = 1400;

constexpr size_t FIRMWARE_IMAGE_ID_LENGTH = 32;

/**
 * Unsigned: IDF checks the assembled image's signature, so a forged frame can spoil a download
 * or wipe the spare slot but cannot install an image.
 */
struct FirmwareChunkHeader {
    /** The image's esp_app_desc_t::app_elf_sha256. */
    uint8_t imageId[FIRMWARE_IMAGE_ID_LENGTH];
    /** Length of the whole image, signature sector included. */
    uint32_t imageLength;
    uint16_t index;
} __attribute__((packed));
