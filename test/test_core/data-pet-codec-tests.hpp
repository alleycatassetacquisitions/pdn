#pragma once

#include <gtest/gtest.h>
#include <cstring>
#include <string>

#include "data-pet/data-pet-codec.hpp"
#include "data-pet-fixtures.gen.hpp"
#include "utils/uuid-bytes.hpp"

// The ids the server's data_pet/fixtures.py builds its reference messages with.
constexpr const char* DATA_PET_FIXTURE_PLAYER = "0f8e2b9a-1c3d-4e5f-8a7b-6c5d4e3f2a1b";
constexpr const char* DATA_PET_FIXTURE_REQUEST = "a1b2c3d4-e5f6-4789-8abc-def012345678";
constexpr const char* DATA_PET_FIXTURE_DEVICE = "A4CF12F0E1D2";

inline UUIDBytes dataPetFixtureUuid(const char* text) {
    UUIDBytes id;
    UUIDBytes::parse(text, id);
    return id;
}

/** The creature fixtures.py's _creature() builds, shared by two fixtures. */
inline void expectFixtureCreature(const DataPetWire::Creature& creature) {
    EXPECT_TRUE(creature.playerId == dataPetFixtureUuid(DATA_PET_FIXTURE_PLAYER));
    EXPECT_STREQ(creature.speciesId, "blob");
    EXPECT_STREQ(creature.stageId, "baby");
    EXPECT_STREQ(creature.stageLabel, "BABY");
    EXPECT_STREQ(creature.spriteKey, "blob_baby");
    EXPECT_STREQ(creature.moodKey, "happy");

    ASSERT_EQ(creature.statCount, 2);
    EXPECT_STREQ(creature.stats[0].id, "fullness");
    EXPECT_STREQ(creature.stats[0].label, "FOOD");
    EXPECT_EQ(creature.stats[0].value, 80);
    EXPECT_EQ(creature.stats[0].max, 100);
    EXPECT_STREQ(creature.stats[1].label, "JOY");
    EXPECT_EQ(creature.stats[1].value, 72);

    ASSERT_EQ(creature.actionCount, 3);
    EXPECT_STREQ(creature.actions[0].id, "feed");
    EXPECT_EQ(creature.actions[0].kind, DataPetWire::Interaction::INSTANT);
    EXPECT_STREQ(creature.actions[1].id, "play");
    EXPECT_EQ(creature.actions[1].kind, DataPetWire::Interaction::TIMING_GAME);
    EXPECT_EQ(creature.actions[1].timing.zoneStart, 50);
    EXPECT_EQ(creature.actions[1].timing.zoneWidth, 18);
    EXPECT_EQ(creature.actions[1].timing.speed, 3);
    EXPECT_EQ(creature.actions[1].timing.rounds, 1);
    EXPECT_STREQ(creature.actions[2].label, "PET");

    EXPECT_EQ(creature.ageOpenMinutes, 95u);
    EXPECT_EQ(creature.rulesetVersion, 1u);
}

inline void dataPetDecodesSessionOk() {
    DataPetWire::Session session;
    ASSERT_TRUE(DataPetWire::decodeSession(DataPetFixtures::session_response_ok(), session));
    EXPECT_EQ(session.status, DataPetWire::SessionStatus::OK);
    EXPECT_FALSE(session.needsHatch);
    ASSERT_TRUE(session.hasCreature);
    expectFixtureCreature(session.creature);
    EXPECT_STREQ(session.reaction.key, "greet");
    EXPECT_STREQ(session.reaction.text, "You came back!");
}

inline void dataPetDecodesSessionNeedsHatch() {
    DataPetWire::Session session;
    ASSERT_TRUE(DataPetWire::decodeSession(DataPetFixtures::session_response_needs_hatch(), session));
    EXPECT_EQ(session.status, DataPetWire::SessionStatus::OK);
    EXPECT_TRUE(session.needsHatch);
    EXPECT_FALSE(session.hasCreature);
}

inline void dataPetDecodesSessionGameOutcomes() {
    DataPetWire::Session session;
    ASSERT_TRUE(DataPetWire::decodeSession(DataPetFixtures::session_response_not_registered(), session));
    EXPECT_EQ(session.status, DataPetWire::SessionStatus::NOT_REGISTERED);
    ASSERT_TRUE(DataPetWire::decodeSession(DataPetFixtures::session_response_event_closed(), session));
    EXPECT_EQ(session.status, DataPetWire::SessionStatus::EVENT_CLOSED);
    EXPECT_FALSE(session.hasCreature);
}

inline void dataPetDecodesEvolvedAction() {
    DataPetWire::ActionOutcome outcome;
    ASSERT_TRUE(DataPetWire::decodeActionOutcome(DataPetFixtures::action_response_evolved(), outcome));
    ASSERT_TRUE(outcome.hasCreature);
    expectFixtureCreature(outcome.creature);
    EXPECT_STREQ(outcome.reaction.key, "yum");
    EXPECT_STREQ(outcome.reaction.text, "Yum!");
    EXPECT_STREQ(outcome.evolvedTo, "teen");
}

inline void dataPetEncodesRequestsLikeTheServer() {
    const UUIDBytes player = dataPetFixtureUuid(DATA_PET_FIXTURE_PLAYER);
    const UUIDBytes request = dataPetFixtureUuid(DATA_PET_FIXTURE_REQUEST);

    EXPECT_EQ(DataPetWire::encodeSessionRequest(player, DATA_PET_FIXTURE_DEVICE),
              DataPetFixtures::session_request());
    EXPECT_EQ(DataPetWire::encodeHatchRequest(player, DATA_PET_FIXTURE_DEVICE, request),
              DataPetFixtures::hatch_request());
    EXPECT_EQ(DataPetWire::encodeActionRequest(player, DATA_PET_FIXTURE_DEVICE, "feed",
                                               DataPetWire::Result::NONE, request),
              DataPetFixtures::action_request_feed());
    EXPECT_EQ(DataPetWire::encodeActionRequest(player, DATA_PET_FIXTURE_DEVICE, "play",
                                               DataPetWire::Result::HIT, request),
              DataPetFixtures::action_request_play_hit());
}

inline void dataPetRejectsOversizedRequestFields() {
    const UUIDBytes player = dataPetFixtureUuid(DATA_PET_FIXTURE_PLAYER);
    EXPECT_TRUE(DataPetWire::encodeSessionRequest(player, std::string(24, 'a')).empty());
    EXPECT_TRUE(DataPetWire::encodeActionRequest(player, "dev", "an_action_id_too_long",
                                                 DataPetWire::Result::NONE, player).empty());
}

inline void dataPetRejectsGarbage() {
    DataPetWire::Session session;
    EXPECT_FALSE(DataPetWire::decodeSession(std::string("\xff\xff\xff", 3), session));
    DataPetWire::ActionOutcome outcome;
    EXPECT_FALSE(DataPetWire::decodeActionOutcome(std::string("\x0a\x7f", 2), outcome));
}
