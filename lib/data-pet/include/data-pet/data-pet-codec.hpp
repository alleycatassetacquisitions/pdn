#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "utils/uuid-bytes.hpp"

/**
 * DataPet device API wire format (data_pet.proto): encodes the three FDN requests and
 * decodes the replies into plain fixed-size structs. Pure functions with no platform
 * dependencies, so the native tests decode the server's reference files with them.
 *
 * Sizes mirror data_pet.options; the server's ruleset validation enforces the same limits.
 */
namespace DataPetWire {

constexpr size_t ID_BUFFER_SIZE = 17;          // 16 characters + NUL
constexpr size_t SPRITE_KEY_BUFFER_SIZE = 33;
constexpr size_t REACTION_TEXT_BUFFER_SIZE = 65;
constexpr size_t MAX_STATS = 6;
constexpr size_t MAX_ACTIONS = 6;

enum class Interaction : uint8_t { UNKNOWN = 0, INSTANT = 1, TIMING_GAME = 2 };
enum class Result : uint8_t { NONE = 0, HIT = 1, MISS = 2 };
enum class SessionStatus : uint8_t {
    UNSPECIFIED = 0,
    OK = 1,
    NOT_REGISTERED = 2,
    NO_ACTIVE_EVENT = 3,
    EVENT_CLOSED = 4,
};

struct Stat {
    char id[ID_BUFFER_SIZE] = {};
    char label[ID_BUFFER_SIZE] = {};
    int32_t value = 0;
    int32_t max = 0;
};

struct TimingGame {
    int32_t zoneStart = 0;   // 0..100 along the bar
    int32_t zoneWidth = 0;   // 0..100
    int32_t speed = 0;       // ruleset units; higher is faster
    int32_t rounds = 0;
};

struct Action {
    char id[ID_BUFFER_SIZE] = {};
    char label[ID_BUFFER_SIZE] = {};
    Interaction kind = Interaction::UNKNOWN;
    TimingGame timing;
};

struct Creature {
    UUIDBytes playerId;
    char speciesId[ID_BUFFER_SIZE] = {};
    char stageId[ID_BUFFER_SIZE] = {};
    char stageLabel[ID_BUFFER_SIZE] = {};
    char spriteKey[SPRITE_KEY_BUFFER_SIZE] = {};
    char moodKey[ID_BUFFER_SIZE] = {};
    uint8_t statCount = 0;
    Stat stats[MAX_STATS];
    uint8_t actionCount = 0;
    Action actions[MAX_ACTIONS];
    uint32_t ageOpenMinutes = 0;
    uint32_t rulesetVersion = 0;
};

struct Reaction {
    char key[ID_BUFFER_SIZE] = {};
    char text[REACTION_TEXT_BUFFER_SIZE] = {};
};

/** Reply to POST /v1/session. */
struct Session {
    SessionStatus status = SessionStatus::UNSPECIFIED;
    bool needsHatch = false;
    bool hasCreature = false;
    Creature creature;
    Reaction reaction;
};

/** Reply to POST /v1/hatch and POST /v1/action. */
struct ActionOutcome {
    bool hasCreature = false;
    Creature creature;
    Reaction reaction;
    char evolvedTo[ID_BUFFER_SIZE] = {};
};

/** Reply to GET /health; only the fields the FDN shows. */
struct Health {
    bool ok = false;
    bool mcsReachable = false;
    bool eventOpen = false;
};

/** SessionRequest. @return the encoded body, or empty when @p deviceId does not fit. */
std::string encodeSessionRequest(const UUIDBytes& playerId, const std::string& deviceId);

/** HatchRequest. @return the encoded body, or empty when an argument does not fit. */
std::string encodeHatchRequest(const UUIDBytes& playerId, const std::string& deviceId,
                               const UUIDBytes& requestId);

/** ActionRequest; @p result is NONE except for TIMING_GAME actions. Empty when an argument does not fit. */
std::string encodeActionRequest(const UUIDBytes& playerId, const std::string& deviceId,
                                const char* actionId, Result result, const UUIDBytes& requestId);

/** @return false when @p body is not a valid SessionResponse. */
bool decodeSession(const std::string& body, Session& out);

/** @return false when @p body is not a valid ActionResponse. */
bool decodeActionOutcome(const std::string& body, ActionOutcome& out);

/** @return false when @p body is not a valid Health. */
bool decodeHealth(const std::string& body, Health& out);

}  // namespace DataPetWire
