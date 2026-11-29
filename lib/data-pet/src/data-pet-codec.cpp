#include "data-pet/data-pet-codec.hpp"
#include "data-pet/data_pet.pb.h"

#include <pb_decode.h>
#include <pb_encode.h>
#include <cstring>

namespace DataPetWire {

namespace {

using PbCreature = alleycat_data_pet_v1_CreatureView;

static_assert(sizeof(PbCreature::player_id) == UUIDBytes::SIZE,
              "UUID fields in data_pet.options must be fixed_length UUIDBytes::SIZE");
static_assert(sizeof(alleycat_data_pet_v1_ActionRequest::request_id) == UUIDBytes::SIZE,
              "UUID fields in data_pet.options must be fixed_length UUIDBytes::SIZE");
static_assert(sizeof(PbCreature::stats) / sizeof(PbCreature::stats[0]) == MAX_STATS,
              "MAX_STATS must match CreatureView.stats max_count in data_pet.options");
static_assert(sizeof(PbCreature::actions) / sizeof(PbCreature::actions[0]) == MAX_ACTIONS,
              "MAX_ACTIONS must match CreatureView.actions max_count in data_pet.options");
static_assert(sizeof(PbCreature::sprite_key) == SPRITE_KEY_BUFFER_SIZE, "sprite_key size drifted");
static_assert(sizeof(alleycat_data_pet_v1_SessionResponse::reaction_text) == REACTION_TEXT_BUFFER_SIZE,
              "reaction_text size drifted");

/** Copies a NUL-terminated nanopb string into a buffer of the same or larger size. */
template <size_t N, size_t M>
void copyText(char (&destination)[N], const char (&source)[M]) {
    static_assert(N >= M, "destination smaller than the wire field");
    std::strncpy(destination, source, N - 1);
    destination[N - 1] = '\0';
}

/** @return false when @p text (with its NUL) does not fit in the wire field. */
template <size_t N>
bool setText(char (&destination)[N], const char* text) {
    const size_t length = text == nullptr ? 0 : std::strlen(text);
    if (length >= N) {
        return false;
    }
    std::memcpy(destination, text == nullptr ? "" : text, length);
    destination[length] = '\0';
    return true;
}

Interaction toInteraction(alleycat_data_pet_v1_InteractionKind kind) {
    switch (kind) {
        case alleycat_data_pet_v1_InteractionKind_INSTANT: return Interaction::INSTANT;
        case alleycat_data_pet_v1_InteractionKind_TIMING_GAME: return Interaction::TIMING_GAME;
        default: return Interaction::UNKNOWN;
    }
}

SessionStatus toSessionStatus(alleycat_data_pet_v1_SessionStatus status) {
    switch (status) {
        case alleycat_data_pet_v1_SessionStatus_OK: return SessionStatus::OK;
        case alleycat_data_pet_v1_SessionStatus_NOT_REGISTERED: return SessionStatus::NOT_REGISTERED;
        case alleycat_data_pet_v1_SessionStatus_NO_ACTIVE_EVENT: return SessionStatus::NO_ACTIVE_EVENT;
        case alleycat_data_pet_v1_SessionStatus_EVENT_CLOSED: return SessionStatus::EVENT_CLOSED;
        default: return SessionStatus::UNSPECIFIED;
    }
}

void toCreature(const PbCreature& in, Creature& out) {
    out = Creature();
    std::memcpy(out.playerId.bytes, in.player_id, UUIDBytes::SIZE);
    copyText(out.speciesId, in.species_id);
    copyText(out.stageId, in.stage_id);
    copyText(out.stageLabel, in.stage_label);
    copyText(out.spriteKey, in.sprite_key);
    copyText(out.moodKey, in.mood_key);

    out.statCount = static_cast<uint8_t>(in.stats_count);
    for (pb_size_t i = 0; i < in.stats_count; ++i) {
        copyText(out.stats[i].id, in.stats[i].id);
        copyText(out.stats[i].label, in.stats[i].label);
        out.stats[i].value = in.stats[i].value;
        out.stats[i].max = in.stats[i].max;
    }

    out.actionCount = static_cast<uint8_t>(in.actions_count);
    for (pb_size_t i = 0; i < in.actions_count; ++i) {
        const alleycat_data_pet_v1_ActionView& action = in.actions[i];
        copyText(out.actions[i].id, action.id);
        copyText(out.actions[i].label, action.label);
        out.actions[i].kind = toInteraction(action.kind);
        if (action.has_timing) {
            out.actions[i].timing.zoneStart = action.timing.zone_start;
            out.actions[i].timing.zoneWidth = action.timing.zone_width;
            out.actions[i].timing.speed = action.timing.speed;
            out.actions[i].timing.rounds = action.timing.rounds;
        }
    }

    out.ageOpenMinutes = in.age_open_minutes;
    out.rulesetVersion = in.ruleset_version;
}

template <typename Message>
std::string encodeMessage(const pb_msgdesc_t* fields, const Message& message) {
    size_t size = 0;
    if (!pb_get_encoded_size(&size, fields, &message)) {
        return std::string();
    }
    std::string body(size, '\0');
    pb_ostream_t stream = pb_ostream_from_buffer(reinterpret_cast<pb_byte_t*>(&body[0]), size);
    if (!pb_encode(&stream, fields, &message)) {
        return std::string();
    }
    body.resize(stream.bytes_written);
    return body;
}

template <typename Message>
bool decodeMessage(const std::string& body, const pb_msgdesc_t* fields, Message& message) {
    pb_istream_t stream = pb_istream_from_buffer(
        reinterpret_cast<const pb_byte_t*>(body.data()), body.size());
    return pb_decode(&stream, fields, &message);
}

}  // namespace

std::string encodeSessionRequest(const UUIDBytes& playerId, const std::string& deviceId) {
    alleycat_data_pet_v1_SessionRequest message = alleycat_data_pet_v1_SessionRequest_init_zero;
    std::memcpy(message.player_id, playerId.bytes, UUIDBytes::SIZE);
    if (!setText(message.device_id, deviceId.c_str())) {
        return std::string();
    }
    return encodeMessage(alleycat_data_pet_v1_SessionRequest_fields, message);
}

std::string encodeHatchRequest(const UUIDBytes& playerId, const std::string& deviceId,
                               const UUIDBytes& requestId) {
    alleycat_data_pet_v1_HatchRequest message = alleycat_data_pet_v1_HatchRequest_init_zero;
    std::memcpy(message.player_id, playerId.bytes, UUIDBytes::SIZE);
    std::memcpy(message.request_id, requestId.bytes, UUIDBytes::SIZE);
    if (!setText(message.device_id, deviceId.c_str())) {
        return std::string();
    }
    return encodeMessage(alleycat_data_pet_v1_HatchRequest_fields, message);
}

std::string encodeActionRequest(const UUIDBytes& playerId, const std::string& deviceId,
                                const char* actionId, Result result, const UUIDBytes& requestId) {
    alleycat_data_pet_v1_ActionRequest message = alleycat_data_pet_v1_ActionRequest_init_zero;
    std::memcpy(message.player_id, playerId.bytes, UUIDBytes::SIZE);
    std::memcpy(message.request_id, requestId.bytes, UUIDBytes::SIZE);
    if (!setText(message.device_id, deviceId.c_str()) || !setText(message.action_id, actionId)) {
        return std::string();
    }
    switch (result) {
        case Result::HIT: message.result = alleycat_data_pet_v1_Result_HIT; break;
        case Result::MISS: message.result = alleycat_data_pet_v1_Result_MISS; break;
        case Result::NONE: message.result = alleycat_data_pet_v1_Result_RESULT_NONE; break;
    }
    return encodeMessage(alleycat_data_pet_v1_ActionRequest_fields, message);
}

bool decodeSession(const std::string& body, Session& out) {
    alleycat_data_pet_v1_SessionResponse message = alleycat_data_pet_v1_SessionResponse_init_zero;
    if (!decodeMessage(body, alleycat_data_pet_v1_SessionResponse_fields, message)) {
        return false;
    }
    out = Session();
    out.status = toSessionStatus(message.status);
    out.needsHatch = message.needs_hatch;
    out.hasCreature = message.has_creature;
    if (message.has_creature) {
        toCreature(message.creature, out.creature);
    }
    copyText(out.reaction.key, message.reaction_key);
    copyText(out.reaction.text, message.reaction_text);
    return true;
}

bool decodeActionOutcome(const std::string& body, ActionOutcome& out) {
    alleycat_data_pet_v1_ActionResponse message = alleycat_data_pet_v1_ActionResponse_init_zero;
    if (!decodeMessage(body, alleycat_data_pet_v1_ActionResponse_fields, message)) {
        return false;
    }
    out = ActionOutcome();
    out.hasCreature = message.has_creature;
    if (message.has_creature) {
        toCreature(message.creature, out.creature);
    }
    copyText(out.reaction.key, message.reaction_key);
    copyText(out.reaction.text, message.reaction_text);
    copyText(out.evolvedTo, message.evolved_to);
    return true;
}

bool decodeHealth(const std::string& body, Health& out) {
    // String and bytes fields are callbacks with no decoder set, so nanopb skips them.
    alleycat_data_pet_v1_Health message = alleycat_data_pet_v1_Health_init_zero;
    if (!decodeMessage(body, alleycat_data_pet_v1_Health_fields, message)) {
        return false;
    }
    out.ok = message.ok;
    out.mcsReachable = message.mcs_reachable;
    out.eventOpen = message.event_open;
    return true;
}

}  // namespace DataPetWire
