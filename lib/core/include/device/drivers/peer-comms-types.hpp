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
    // NOLINTNEXTLINE(readability-identifier-naming)
    kFirmwareUpdate = 16,
    // Retired roster messages. Keep their wire numbers reserved.
    kConnectionAnnounce = 17,
    kDisconnectReport = 18,
    kHeadTransfer = 19,
    // The lint runs only on lines a commit adds, so this new member trips the
    // UPPER_CASE enum-constant rule its grandfathered siblings never see. It keeps
    // their kFoo spelling rather than splitting the enum across two conventions.
    // NOLINTNEXTLINE(readability-identifier-naming)
    kChainJoin = 20,
    // Was 15 on main, where this branch had already taken that slot. Nothing
    // reads the number — one firmware version ships at a time — so it moves
    // rather than renumbering the context types every handler already uses.
    // NOLINTNEXTLINE(readability-identifier-naming)
    kCrashLog = 21,
    // Earlier rewrite builds used 22 for firmware. Records reserve 23 through 25.
    // NOLINTNEXTLINE(readability-identifier-naming)
    kFdnConnectionContext = 26,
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
// by the receiver. The packet type selects the decoder. The receiving jack
// accepts only the context kind declared by its serial HELLO.
struct PdnConnectionContext {
    uint8_t seqId;
    uint8_t chainRole;
    PlayerProfile player;
} __attribute__((packed));

// FDN self-description exchanged on cabled connection context. Carries the FDN's
// synchronized UTC wall clock in epoch milliseconds (or 0 when unsynchronized).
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
static_assert(static_cast<uint8_t>(PktType::kFirmwareUpdate) == 16,
              "event firmware listens for firmware frames on 16");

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
    uint8_t seqId;  // proposal ID for RING_CLOSED and CONFIRM, delivery ID otherwise
    uint8_t     payload[];
} __attribute__((packed));

struct ShootoutAckPayload
{
    ShootoutCmd cmd;
    uint8_t     seqId;
} __attribute__((packed));

// One direct peer and up to 63 positions in an upstream HELLO.
constexpr uint8_t MAX_CHAIN_MEMBERS = 64;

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
