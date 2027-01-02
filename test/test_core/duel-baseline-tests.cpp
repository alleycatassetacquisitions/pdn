#ifdef NATIVE_BUILD

#include <ArduinoJson.h>
#include <gtest/gtest.h>
#include <gtest/gtest-spi.h>

#include "device-mock.hpp"
#include "utility-tests.hpp"
#include "device/drivers/native/native-prefs-driver.hpp"
#include "game/draw.hpp"
#include "game/quickdraw-apps.hpp"
#include "game/quickdraw-states.hpp"
#include "state/state-lifecycle.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

namespace {
using testing::_;
using testing::Field;
using testing::Return;
using testing::StrEq;

constexpr unsigned long DRAW_EXPIRY_MS = 4001;
constexpr unsigned long PUSHED_EXPIRY_MS = 2501;
constexpr unsigned long RECEIVED_EXPIRY_MS = 751;

struct SlotInput {
    std::string_view status;
    unsigned long measuredMs;
    unsigned long earlyPresses = 0;
    unsigned long providerBoostMs = 0;
};

struct CaseShape {
    std::string_view id;
    SlotInput hunter;
    SlotInput bounty;
    std::string_view firstReport = "delivered";
    std::string_view secondReport = {};
};

// Bind names to inputs, not to serialization or calculated results. A single view is shared.
constexpr SlotInput TIMEOUT_SLOT{"timeout", 900};
constexpr CaseShape REQUIRED_CASES[] = {
{"zero-is-valid", {"valid", 0}, {"valid", 90}},
{"equal-unboosted-times", {"valid", 160}, {"valid", 160}},
{"negative-tie-different-penalized-times", {"valid", 60, 0, 75}, {"valid", 75, 0, 90}},
{"stacked-early-presses-at-boost-cap", {"valid", 50, 1, 135}, {"valid", 30, 3, 285}},
{"hunter-timeout-at-equal-effective-time", TIMEOUT_SLOT, {"valid", 90, 11, 15}},
{"bounty-timeout", {"valid", 120}, TIMEOUT_SLOT},
{"one-way-loss-of-valid-zero-report", {"valid", 10, 0, 15}, {"valid", 0}, "missing", "delivered"},
{"both-valid-reports-lost", {"valid", 80}, {"valid", 100}, "missing", "missing"},
{"synthetic-double-timeout-flags", TIMEOUT_SLOT, TIMEOUT_SLOT, "delivered", "delivered"},
{"both-silent-return-to-idle", {}, {}, "missing"},
};

bool matchesSlot(JsonVariantConst slot, const SlotInput& input) {
    if (input.status.empty()) return slot.isUnbound();
    const JsonVariantConst count = slot["earlyPressCount"];
    const JsonVariantConst requested = slot["requestedBoostMs"];
    const JsonVariantConst boost = slot["boostMs"];
    const JsonVariantConst provider = requested.isUnbound() ? boost : requested;
    return slot["status"].as<std::string_view>() == input.status &&
           slot["measuredMs"].is<unsigned long>() && slot["measuredMs"] == input.measuredMs &&
           (input.status == "timeout" ? count.isUnbound()
                                      : count.is<unsigned long>() && count == input.earlyPresses) &&
           provider.is<unsigned long>() && provider == input.providerBoostMs &&
           boost.is<unsigned long>() &&
           boost.as<unsigned long>() <= PosseManager::getMaxBoostMs() &&
           slot["penalizedMs"].is<long>() && slot["effectiveMs"].is<long>();
}

JsonArray::iterator findCase(JsonArray cases, std::string_view id) {
    for (JsonArray::iterator it = cases.begin(); it != cases.end(); ++it) {
        if ((*it)["id"].as<std::string_view>() == id) return it;
    }
    return cases.end();
}

testing::AssertionResult validateCorpus(JsonArray cases) {
    if (cases.size() != std::size(REQUIRED_CASES))
        return testing::AssertionFailure() << "Expected " << std::size(REQUIRED_CASES)
                                           << " Duel baseline cases, got " << cases.size();
    // At equal cardinality, finding every required ID also rules out duplicates and extras.
    for (const CaseShape& required : REQUIRED_CASES) {
        JsonArray::iterator found = findCase(cases, required.id);
        if (found == cases.end())
            return testing::AssertionFailure() << "Missing case: " << required.id;
        const JsonObjectConst example = (*found).as<JsonObjectConst>();
        const JsonArrayConst views = example["views"].as<JsonArrayConst>();
        const size_t viewCount = required.secondReport.empty() ? 1u : 2u;
        if (views.size() != viewCount)
            return testing::AssertionFailure()
                   << required.id << " requires " << viewCount << " view(s)";
        const JsonObjectConst slots = example["slots"].as<JsonObjectConst>();
        const bool silent = required.hunter.status.empty();
        if (slots.isNull() || slots.size() != (silent ? 0u : 2u) ||
            !matchesSlot(slots["hunter"], required.hunter) ||
            !matchesSlot(slots["bounty"], required.bounty))
            return testing::AssertionFailure() << "Unexpected v1 payload: " << required.id;
        for (size_t index = 0; index < viewCount; ++index) {
            const JsonObjectConst view = views[index].as<JsonObjectConst>();
            const std::string_view report =
            index == 0 ? required.firstReport : required.secondReport;
            const JsonVariantConst wins = view["win"];
            if (view["peerReport"].as<std::string_view>() != report)
                return testing::AssertionFailure() << "Unexpected v1 delivery: " << required.id;
            if (silent) {
                if (!wins.isUnbound())
                    return testing::AssertionFailure() << "Unexpected outcome: " << required.id;
                continue;
            }
            const char* observer = index == 0 ? "hunter" : "bounty";
            if (wins.size() != (viewCount == 1 ? 2u : 1u) || !wins[observer].is<bool>() ||
                (viewCount == 1 && !wins["bounty"].is<bool>()))
                return testing::AssertionFailure() << "Unexpected v1 view: " << required.id;
        }
    }
    return testing::AssertionSuccess();
}

bool isStatsCard(const Image& image) {
    // The bitmap has a separate address in each translation unit.
    return image.width == 60 && image.height == 64 && image.defaultStartX == 0 &&
           image.defaultStartY == 0 && image.rawImage != nullptr &&
           std::memcmp(image.rawImage, image_stats_card, sizeof(image_stats_card)) == 0;
}

class DuelLifecycleTests : public testing::Test {
protected:
    void SetUp() override { SimpleTimer::setPlatformClock(&clock); }
    void TearDown() override { SimpleTimer::setPlatformClock(nullptr); }

    FakePlatformClock clock;
};

class DuelBaselineTests : public DuelLifecycleTests {
protected:
    JsonDocument document;
    JsonArray cases;

    void SetUp() override {
        DuelLifecycleTests::SetUp();
        // PlatformIO runs the native suite from its project directory.
        std::ifstream input("test/fixtures/neo-2027/duel-baseline-v1.json");
        ASSERT_TRUE(input.is_open()) << "Cannot open duel-baseline-v1.json";
        const DeserializationError error = deserializeJson(document, input);
        ASSERT_FALSE(error) << error.c_str();
        ASSERT_EQ(document["fixtureVersion"].as<int>(), 1);
        ASSERT_EQ(document["ruleVersion"].as<std::string_view>(), "baseline");
        cases = document["cases"].as<JsonArray>();
        ASSERT_TRUE(validateCorpus(cases));
    }

    void replay(bool hunter) {
        const JsonObjectConst settings = document["settings"].as<JsonObjectConst>();
        ASSERT_TRUE(settings["earlyPressPenaltyMs"].is<unsigned long>());
        ASSERT_TRUE(settings["missingPeerTimeMs"].is<long>());
        ASSERT_TRUE(settings["admittedBoostMs"]["min"].is<unsigned long>());
        ASSERT_EQ(settings["admittedBoostMs"]["min"].as<unsigned long>(), 0UL);
        ASSERT_EQ(settings["admittedBoostMs"]["max"].as<unsigned long>(),
                  PosseManager::getMaxBoostMs());
        for (JsonObjectConst example : cases) {
            SCOPED_TRACE(example["id"].as<const char*>());
            const JsonArrayConst views = example["views"].as<JsonArrayConst>();
            replayView(example["slots"].as<JsonObjectConst>(),
                       views[views.size() == 1 || hunter ? 0 : 1], settings, hunter);
        }
    }

    void replayView(JsonObjectConst slots, JsonObjectConst view, JsonObjectConst settings,
                    bool hunter) {
        ASSERT_FALSE(slots.isNull());
        ASSERT_FALSE(view.isNull());
        ASSERT_FALSE(view["recordWinner"].isUnbound());
        const std::string_view report = view["peerReport"].as<std::string_view>();
        ASSERT_TRUE(report == "delivered" || report == "missing");
        const std::string_view comparison = view["comparison"].as<std::string_view>();
        if (report == "missing") {
            ASSERT_EQ(comparison, "missing");
        } else {
            ASSERT_TRUE(comparison == "hunter" || comparison == "bounty" || comparison == "tie" ||
                        comparison == "bothTimeout");
        }
        const char* localSlot = hunter ? "hunter" : "bounty";
        const char* peerSlot = hunter ? "bounty" : "hunter";
        SCOPED_TRACE(localSlot);
        MockDevice device;
        ON_CALL(*device.mockDisplay, invalidateScreen()).WillByDefault(Return(device.mockDisplay));
        ON_CALL(*device.mockDisplay, drawImage(_)).WillByDefault(Return(device.mockDisplay));
        ON_CALL(*device.mockDisplay, setGlyphMode(_)).WillByDefault(Return(device.mockDisplay));
        QuickdrawRadioTap radio;
        radio.attach(device.mockPeerComms);
        NativePrefsDriver storage("duel-baseline", {MATCHES_PREFS_NAMESPACE});
        StorageInterface* records = &storage;
        Player player;
        const bool silent = slots.size() == 0;
        if (silent) {
            // An orphan write would be invisible to the public batch reader.
            EXPECT_CALL(*device.mockStorage, write(_, _, _)).Times(0);
            EXPECT_CALL(*device.mockStorage, writeUChar(_, _, _)).Times(0);
            records = device.mockStorage;
        }
        // Distinct prior totals expose resets and swaps on both results and silent returns.
        player.incrementWins();
        player.incrementLosses();
        player.incrementLosses();
        char hunterId[] = "hunt";
        char bountyId[] = "boun";
        player.setUserID(hunter ? hunterId : bountyId);
        player.setIsHunter(hunter);
        // A zero updates the last reaction but leaves the cumulative time unchanged.
        constexpr unsigned long PRIOR_REACTION_MS = 200;
        player.addReactionTime(PRIOR_REACTION_MS);
        player.incrementMatchesPlayed();
        player.incrementStreak();
        const int startingStreak = player.getStreak();
        const int startingWins = player.getWins();
        const int startingLosses = player.getLosses();
        FakeRemoteDeviceCoordinator& coordinator = device.fakeRemoteDeviceCoordinator;
        uint8_t peerMac[] = {1, 2, 3, 4, 5, 6};
        const SerialIdentifier jack =
        hunter ? SerialIdentifier::OUTPUT_JACK : SerialIdentifier::INPUT_JACK;
        coordinator.setConnectedPdn(jack, peerMac);
        coordinator.setPeerRole(jack, !hunter);
        MatchManager manager(device.getWirelessManager());
        manager.initialize(&player, records);
        manager.setRemoteDeviceCoordinator(&coordinator);
        PosseManager posse(&player, device.getWirelessManager(), &coordinator);
        const GameContext context{&player, &manager, &coordinator, &posse};
        HubApp hub(context);
        MatchApp app(context);
        device.loadAppConfig({{StateId(HUB_APP_ID), &hub}, {StateId(MATCH_APP_ID), &app}},
                             StateId(HUB_APP_ID));
        device.setActiveApp(StateId(HUB_APP_ID), StateId(IDLE));
        const auto state = [&device]() {
            return device.getActiveApp()->getCurrentState()->getStateId();
        };
        // The peer sees the invitation on the wire, not the manager's local match.
        MatchPacket invitation{};
        if (hunter) {
            device.loop();
            ASSERT_EQ(radio.sentFrames.size(), 1u);
            invitation = *radio.lastFrame();
            ASSERT_EQ(invitation.command, MatchCmd::SEND_MATCH_ID);
            ASSERT_TRUE(invitation.isHunter);
            ASSERT_EQ(std::strncmp(invitation.playerId, hunterId, sizeof(invitation.playerId)), 0);
            ASSERT_EQ(invitation.matchId[sizeof(invitation.matchId) - 1], '\0');
        } else {
            invitation.command = MatchCmd::SEND_MATCH_ID;
            invitation.isHunter = true;
            IdGenerator::copyId(invitation.matchId, "duel-baseline");
            IdGenerator::copyId(invitation.playerId, hunterId);
            radio.deliverFrameFrom(peerMac, &invitation);
            ASSERT_EQ(radio.sentFrames.size(), 1u);
            const MatchPacket& ack = *radio.lastFrame();
            ASSERT_EQ(ack.command, MatchCmd::MATCH_ID_ACK);
            ASSERT_FALSE(ack.isHunter);
            ASSERT_EQ(std::strncmp(ack.playerId, bountyId, sizeof(ack.playerId)), 0);
            ASSERT_EQ(std::strncmp(ack.matchId, invitation.matchId, sizeof(ack.matchId)), 0);
        }
        const std::string matchId = invitation.matchId;
        ASSERT_FALSE(matchId.empty());
        ASSERT_TRUE(manager.getCurrentMatch().has_value());
        ASSERT_EQ(manager.getCurrentMatch()->getMatchId(), matchId);
        ASSERT_FALSE(manager.isMatchReady());
        // Idle must stay mounted until the Hunter receives the ACK or the Bounty gets SEND_SUCCESS.
        device.loop();
        ASSERT_EQ(device.getActiveApp(), &hub);
        ASSERT_EQ(state(), IDLE);
        ASSERT_FALSE(manager.isMatchReady());
        ASSERT_EQ(radio.sentFrames.size(), 1u);
        if (hunter) {
            MatchPacket ack{};
            ack.command = MatchCmd::MATCH_ID_ACK;
            IdGenerator::copyId(ack.matchId, invitation.matchId);
            IdGenerator::copyId(ack.playerId, bountyId);
            radio.deliverFrameFrom(peerMac, &ack);
        } else {
            radio.confirmLastSend();
        }
        ASSERT_TRUE(manager.isMatchReady());
        ASSERT_TRUE(manager.getCurrentMatch().has_value());
        ASSERT_EQ(manager.getCurrentMatch()->getMatchId(), matchId);
        const JsonObjectConst local = slots[localSlot].as<JsonObjectConst>();
        const JsonObjectConst peer = slots[peerSlot].as<JsonObjectConst>();
        const unsigned long earlyPresses = local["earlyPressCount"].as<unsigned long>();
        const size_t framesBeforeDraw = radio.sentFrames.size();
        device.loop();
        ASSERT_EQ(device.getActiveApp(), &app);
        ASSERT_EQ(state(), MATCH_COUNTDOWN);
        for (unsigned long press = 0; press < earlyPresses; ++press) {
            device.mockPrimaryButton->trigger(ButtonInteraction::PRESS);
        }
        for (int step = 0; step < 3; ++step) {
            ASSERT_EQ(state(), MATCH_COUNTDOWN);
            clock.advance(2001);
            device.loop();
        }
        ASSERT_EQ(state(), MATCH);
        ASSERT_EQ(manager.getMatchLocalStartTime(), clock.milliseconds());

        if (silent) {
            ASSERT_EQ(report, "missing");
            ASSERT_TRUE(view["recordWinner"].isNull());
            ASSERT_TRUE(view["win"].isNull());
            device.loop();
            ASSERT_EQ(state(), MATCH);
            clock.advance(DRAW_EXPIRY_MS - 1);
            device.loop();
            ASSERT_EQ(state(), MATCH);
            clock.advance(1);
            device.loop();
            ASSERT_EQ(device.getActiveApp(), &hub);
            ASSERT_EQ(state(), IDLE);
            EXPECT_FALSE(manager.isMatchReady());
            EXPECT_FALSE(manager.getCurrentMatch().has_value());
            EXPECT_EQ(radio.sentFrames.size(), framesBeforeDraw);
            EXPECT_EQ(manager.getStoredMatchCount(), 0u);
            JsonDocument batch;
            ASSERT_FALSE(deserializeJson(batch, manager.toJson()));
            ASSERT_TRUE(batch["matches"].is<JsonArray>());
            EXPECT_EQ(batch["matches"].size(), 0u);
            EXPECT_EQ(player.getMatchesPlayed(), 1);
            EXPECT_EQ(player.getLastReactionTime(), PRIOR_REACTION_MS);
            EXPECT_EQ(player.getAverageReactionTime(), PRIOR_REACTION_MS);
            EXPECT_EQ(player.getStreak(), startingStreak);
            EXPECT_EQ(player.getWins(), startingWins);
            EXPECT_EQ(player.getLosses(), startingLosses);
            EXPECT_FALSE(manager.getLastMatchDisplay().hasData);
            StateLifecycle& activeHub = hub;
            activeHub.dismount(&device);
            return;
        }

        const bool localPressed = local["status"] == "valid";
        const bool peerPressed = peer["status"] == "valid";
        const bool delivered = report == "delivered";
        const unsigned long boost = local["boostMs"].as<unsigned long>();
        const unsigned long requestedBoost = local["requestedBoostMs"] | boost;
        manager.setBoostProvider([requestedBoost]() { return requestedBoost; });
        const unsigned long measuredTime = local["measuredMs"].as<unsigned long>();
        const bool ordinaryTimeout = !localPressed && peerPressed && delivered;
        if (ordinaryTimeout) ASSERT_GE(measuredTime, RECEIVED_EXPIRY_MS);
        const bool shouldWin = view["win"][localSlot].as<bool>();
        const std::string_view winner = view["recordWinner"].as<std::string_view>();
        ASSERT_TRUE(winner == "hunter" || winner == "bounty");

        const auto deliverReport = [&]() {
            MatchPacket packet{};
            IdGenerator::copyId(packet.matchId, matchId.c_str());
            IdGenerator::copyId(packet.playerId, hunter ? bountyId : hunterId);
            packet.isHunter = !hunter;
            packet.command = peerPressed ? MatchCmd::DRAW_RESULT : MatchCmd::NEVER_PRESSED;
            packet.playerDrawTime = peer["penalizedMs"].as<long>();
            packet.boostMs = peer["boostMs"].as<unsigned long>();
            radio.deliverFrameFrom(peerMac, &packet);
        };

        // V1 has no arrival timestamps. For a timeout, start grace one expiry before the pity
        // sample.
        const unsigned long reportTime = ordinaryTimeout ? measuredTime - RECEIVED_EXPIRY_MS
                                                         : peer["measuredMs"].as<unsigned long>();
        const unsigned long firstTick =
        delivered ? std::min(measuredTime, reportTime) : measuredTime;
        clock.advance(firstTick);
        if (firstTick == measuredTime) {
            if (localPressed) {
                device.mockPrimaryButton->trigger(ButtonInteraction::PRESS);
            } else {
                // Only the synthetic double-timeout flags bypass a local press or grace expiry.
                manager.sendNeverPressed(measuredTime);
            }
        }
        // On equal times both inputs precede the same tick; MatchState prioritizes receipt.
        const bool received = delivered && firstTick == reportTime;
        if (received) deliverReport();
        ASSERT_EQ(manager.getHasReceivedDrawResult(), received);
        device.loop();
        const int waitingState = received ? MATCH_RECEIVED_RESULT : MATCH_PUSHED;
        ASSERT_EQ(state(), waitingState);

        if (ordinaryTimeout || !delivered) {
            const unsigned long expiry = delivered ? RECEIVED_EXPIRY_MS : PUSHED_EXPIRY_MS;
            clock.advance(expiry - 1);
            device.loop();
            ASSERT_EQ(state(), waitingState);
            if (ordinaryTimeout) EXPECT_EQ(radio.sentFrames.size(), framesBeforeDraw);
            clock.advance(1);
        } else if (firstTick < measuredTime) {
            ASSERT_FALSE(manager.getHasPressedButton());
            ASSERT_EQ(radio.sentFrames.size(), framesBeforeDraw);
            ASSERT_LT(measuredTime - reportTime, RECEIVED_EXPIRY_MS);
            clock.advance(measuredTime - reportTime);
            device.mockPrimaryButton->trigger(ButtonInteraction::PRESS);
            ASSERT_TRUE(manager.getHasPressedButton());
        } else if (firstTick < reportTime) {
            ASSERT_TRUE(manager.getHasPressedButton());
            ASSERT_EQ(radio.sentFrames.size(), framesBeforeDraw + 1);
            if (!peerPressed) ASSERT_GE(reportTime - measuredTime, RECEIVED_EXPIRY_MS);
            ASSERT_LT(reportTime - measuredTime, PUSHED_EXPIRY_MS);
            clock.advance(reportTime - measuredTime);
            device.loop();
            ASSERT_EQ(state(), MATCH_PUSHED);
            ASSERT_FALSE(manager.getHasReceivedDrawResult());
            deliverReport();
        }
        EXPECT_EQ(manager.getHasReceivedDrawResult(), delivered);
        device.loop();
        ASSERT_EQ(state(), MATCH_RESULT);
        if (ordinaryTimeout) {
            ASSERT_EQ(radio.sentFrames.size(), framesBeforeDraw + 1);
            EXPECT_EQ(radio.lastFrame()->command, MatchCmd::NEVER_PRESSED);
            EXPECT_EQ(radio.lastFrame()->playerDrawTime, measuredTime);
        }
        EXPECT_EQ(player.getMatchesPlayed(), 2);
        EXPECT_EQ(player.getStreak(), shouldWin ? startingStreak + 1 : 0);
        const unsigned long reaction = local["penalizedMs"].as<unsigned long>();
        EXPECT_EQ(player.getLastReactionTime(), reaction);
        EXPECT_EQ(player.getAverageReactionTime(), (PRIOR_REACTION_MS + reaction) / 2);

        const long missingTime = settings["missingPeerTimeMs"].as<long>();
        const long localTime = local["effectiveMs"].as<long>();
        const long opponentTime = delivered ? peer["effectiveMs"].as<long>() : missingTime;
        const LastMatchDisplay& display = manager.getLastMatchDisplay();
        EXPECT_TRUE(display.hasData);
        EXPECT_EQ(display.myTimeMs, localTime);
        EXPECT_EQ(display.opponentTimeMs, opponentTime);
        const unsigned long penalty =
        earlyPresses * settings["earlyPressPenaltyMs"].as<unsigned long>();
        EXPECT_EQ(display.penaltyMs, penalty);
        EXPECT_EQ(display.boostMs, boost);
        char you[28];
        char opponent[28];
        std::snprintf(you, sizeof(you), "You:%4ld", localTime);
        std::snprintf(opponent, sizeof(opponent), "Opp:%4ld", opponentTime);
        const Image background =
        getImageForAllegiance(player.getAllegiance(), shouldWin ? ImageType::WIN : ImageType::LOSE);
        {
            const testing::Expectation result = EXPECT_CALL(
            *device.mockDisplay, drawImage(Field(&Image::rawImage, background.rawImage)));
            const testing::Expectation card =
            EXPECT_CALL(*device.mockDisplay, drawImage(testing::Truly(isStatsCard))).After(result);
            testing::ExpectationSet lines;
            const auto expectLine = [&](const std::string& text) {
                lines += EXPECT_CALL(*device.mockDisplay, drawText(StrEq(text), _, _)).After(card);
            };
            expectLine(you);
            expectLine(opponent);
            if (boost != 0)
                expectLine("Boost: " +
                           std::to_string(boost / PosseManager::BOOST_PER_SUPPORTER_MS));
            if (penalty != 0) expectLine("Pen:+" + std::to_string(penalty));
            EXPECT_CALL(*device.mockDisplay, render()).After(lines);
        }
        device.loop();
        const int screen = state();
        EXPECT_EQ(screen, shouldWin ? WIN : LOSE);
        StateLifecycle& match = app;
        match.dismount(&device);

        EXPECT_EQ(player.getWins(), startingWins + (shouldWin ? 1 : 0));
        EXPECT_EQ(player.getLosses(), startingLosses + (shouldWin ? 0 : 1));
        if (delivered) {
            std::string_view observedComparison = screen == WIN ? localSlot : peerSlot;
            if (!localPressed && !peerPressed) {
                observedComparison = "bothTimeout";
            } else if (localPressed && peerPressed && display.myTimeMs == display.opponentTimeMs) {
                observedComparison = "tie";
                EXPECT_EQ(screen, LOSE);
            }
            EXPECT_EQ(comparison, observedComparison)
            << "Duel comparison disagrees with the result";
        }
        EXPECT_EQ(radio.sentFrames.size(), framesBeforeDraw + 1);
        const MatchPacket* sent = radio.lastFrame();
        ASSERT_NE(sent, nullptr);
        EXPECT_EQ(std::strncmp(sent->matchId, matchId.c_str(), sizeof(sent->matchId)), 0);
        EXPECT_EQ(sent->command, localPressed ? MatchCmd::DRAW_RESULT : MatchCmd::NEVER_PRESSED);
        EXPECT_EQ(sent->isHunter, hunter);
        EXPECT_EQ(sent->playerDrawTime, local["penalizedMs"].as<long>());
        EXPECT_EQ(sent->boostMs, boost);

        ASSERT_EQ(manager.getStoredMatchCount(), 1u);
        JsonDocument record;
        ASSERT_FALSE(deserializeJson(record, manager.toJson()));
        ASSERT_TRUE(record["matches"].is<JsonArray>());
        ASSERT_EQ(record["matches"].size(), 1u);
        const JsonObjectConst saved = record["matches"][0].as<JsonObjectConst>();
        EXPECT_EQ(saved[JSON_KEY_MATCH_ID].as<std::string_view>(), matchId);
        EXPECT_EQ(saved[JSON_KEY_HUNTER_ID].as<std::string_view>(), hunterId);
        EXPECT_EQ(saved[JSON_KEY_BOUNTY_ID].as<std::string_view>(), bountyId);
        ASSERT_TRUE(saved[JSON_KEY_WINNER_IS_HUNTER].is<bool>());
        EXPECT_EQ(saved[JSON_KEY_WINNER_IS_HUNTER].as<bool>(), winner == "hunter");
        const long localStored = local["penalizedMs"].as<long>();
        const long peerStored = delivered ? peer["penalizedMs"].as<long>() : missingTime;
        ASSERT_TRUE(saved[JSON_KEY_HUNTER_TIME].is<unsigned long>());
        ASSERT_TRUE(saved[JSON_KEY_BOUNTY_TIME].is<unsigned long>());
        EXPECT_EQ(saved[JSON_KEY_HUNTER_TIME].as<long>(), hunter ? localStored : peerStored);
        EXPECT_EQ(saved[JSON_KEY_BOUNTY_TIME].as<long>(), hunter ? peerStored : localStored);
    }
};

class ReversedHandshake : public DuelLifecycleTests,
                          public testing::WithParamInterface<std::tuple<bool, bool>> {};

TEST_P(ReversedHandshake, keepsSoloDuelAcrossCableChangeBeforeAck) {
    const bool hunter = std::get<0>(GetParam());
    const bool disconnect = std::get<1>(GetParam());
    MockDevice device;
    ON_CALL(*device.mockDisplay, invalidateScreen()).WillByDefault(Return(device.mockDisplay));
    ON_CALL(*device.mockDisplay, drawImage(_)).WillByDefault(Return(device.mockDisplay));
    ON_CALL(*device.mockDisplay, setGlyphMode(_)).WillByDefault(Return(device.mockDisplay));
    QuickdrawRadioTap radio;
    radio.attach(device.mockPeerComms);
    Player player;
    player.setIsHunter(hunter);
    EXPECT_CALL(*device.mockPeerComms, sendData(_, _, _, _)).Times(testing::AnyNumber());
    EXPECT_CALL(*device.mockPeerComms, sendData(_, PktType::kChainJoin, _, _)).Times(0);
    NativePrefsDriver storage("reversed-duel", {MATCHES_PREFS_NAMESPACE});
    FakeRemoteDeviceCoordinator& coordinator = device.fakeRemoteDeviceCoordinator;
    const SerialIdentifier duel =
    hunter ? SerialIdentifier::INPUT_JACK : SerialIdentifier::OUTPUT_JACK;
    const SerialIdentifier other =
    hunter ? SerialIdentifier::OUTPUT_JACK : SerialIdentifier::INPUT_JACK;
    uint8_t peer[] = {1, 2, 3, 4, 5, 6};
    uint8_t teammate[] = {6, 5, 4, 3, 2, 1};
    coordinator.setConnectedPdn(duel, peer);
    coordinator.setPeerRole(duel, !hunter);
    MatchManager manager(device.getWirelessManager());
    manager.initialize(&player, &storage);
    manager.setRemoteDeviceCoordinator(&coordinator);
    PosseManager posse(&player, device.getWirelessManager(), &coordinator);
    const GameContext context{&player, &manager, &coordinator, &posse};
    HubApp hub(context);
    MatchApp app(context);
    device.loadAppConfig({{StateId(HUB_APP_ID), &hub}, {StateId(MATCH_APP_ID), &app}},
                         StateId(HUB_APP_ID));
    device.setActiveApp(StateId(HUB_APP_ID), StateId(IDLE));
    if (hunter) {
        device.loop();
    } else {
        manager.listenForMatchEvents(
        MatchCommand(peer, MatchCmd::SEND_SOLO_MATCH_ID, "reversed", "hunt", 0, true));
    }
    ASSERT_TRUE(manager.getCurrentMatch());
    const std::string id = manager.getCurrentMatch()->getMatchId();
    if (disconnect) {
        coordinator.setJackStatus(duel, JackStatus::DISCONNECTED);
        coordinator.setPeerMac(duel, nullptr);
    } else {
        coordinator.setConnectedPdn(other, teammate);
        coordinator.setPeerRole(other, hunter);
        posse.onChainStateChanged();
        posse.onRoleAnnounceReceived(teammate, teammate);
    }
    device.loop();
    ASSERT_EQ(hub.getCurrentState()->getStateId(), IDLE);
    ASSERT_TRUE(manager.getCurrentMatch());
    if (hunter) {
        manager.listenForMatchEvents(
        MatchCommand(peer, MatchCmd::MATCH_ID_ACK, id.c_str(), "boun", 0, false));
    } else {
        radio.confirmLastSend();
    }
    device.loop();
    ASSERT_EQ(device.getActiveApp(), &app);
    ASSERT_EQ(app.getCurrentState()->getStateId(), MATCH_COUNTDOWN);
    if (disconnect) {
        clock.advance(100);
        coordinator.setConnectedPdn(duel, peer);
        coordinator.setConnectedPdn(other, teammate);
        coordinator.setPeerRole(other, hunter);
    }
    posse.onChainStateChanged();
    device.loop();
    clock.advance(600);
    device.loop();
    ASSERT_EQ(device.getActiveApp(), &app);
    ASSERT_TRUE(manager.getCurrentMatch());
    EXPECT_EQ(manager.getCurrentMatch()->getMatchId(), id);
    EXPECT_TRUE(manager.isSoloDuel());
    StateLifecycle& match = app;
    match.dismount(&device);
    EXPECT_TRUE(posse.isSupporter());
}

INSTANTIATE_TEST_SUITE_P(DuelOrdering, ReversedHandshake,
                         testing::Combine(testing::Bool(), testing::Bool()));

TEST_F(DuelLifecycleTests, bountyIdleAcceptsInvitationOnlyWhileMounted) {
    MockDevice device;
    QuickdrawRadioTap radio;
    radio.attach(device.mockPeerComms);
    Player player;
    player.setIsHunter(false);
    NativePrefsDriver storage("idle-baseline", {MATCHES_PREFS_NAMESPACE});
    FakeRemoteDeviceCoordinator& coordinator = device.fakeRemoteDeviceCoordinator;
    uint8_t peer[] = {1, 2, 3, 4, 5, 6};
    coordinator.setConnectedPdn(SerialIdentifier::INPUT_JACK, peer);
    coordinator.setPeerRole(SerialIdentifier::INPUT_JACK, true);
    MatchManager manager(device.getWirelessManager());
    manager.initialize(&player, &storage);
    manager.setRemoteDeviceCoordinator(&coordinator);
    PosseManager posse(&player, device.getWirelessManager(), &coordinator);
    Idle idle(GameContext{&player, &manager, &coordinator, &posse});
    StateLifecycle& lifecycle = idle;
    const MatchCommand invitation(peer, MatchCmd::SEND_MATCH_ID, "duel-baseline", "hunt", 0, true);
    for (size_t tenure = 0; tenure < 2; ++tenure) {
        manager.listenForMatchEvents(invitation);
        EXPECT_FALSE(manager.getCurrentMatch().has_value());
        EXPECT_EQ(radio.sentFrames.size(), tenure);
        lifecycle.mount(&device);
        manager.listenForMatchEvents(invitation);
        ASSERT_EQ(radio.sentFrames.size(), tenure + 1);
        ASSERT_EQ(radio.lastFrame()->command, MatchCmd::MATCH_ID_ACK);
        EXPECT_EQ(
        std::strncmp(radio.lastFrame()->matchId, invitation.matchId, sizeof(invitation.matchId)),
        0);
        EXPECT_FALSE(manager.isMatchReady());
        EXPECT_FALSE(idle.transitionToMatchCountdown());
        radio.confirmLastSend();
        EXPECT_TRUE(idle.transitionToMatchCountdown());
        lifecycle.dismount(&device);
        manager.clearCurrentMatch();
    }
}

TEST_F(DuelBaselineTests, comparesReportedDrawsInEitherOrder) {
    for (JsonObjectConst example : cases) {
        SCOPED_TRACE(example["id"].as<const char*>());
        const JsonObjectConst slots = example["slots"];
        const JsonArrayConst views = example["views"];
        for (size_t index = 0; index < views.size(); ++index) {
            const JsonObjectConst view = views[index];
            const bool missing = view["peerReport"] == "missing";
            const auto input = [&](const char* role, bool peer) -> DrawInput {
                if (slots.size() == 0 || (missing && peer)) return {DrawStatus::MISSING, 0, 0};
                const JsonObjectConst slot = slots[role];
                const DrawStatus status =
                slot["status"] == "timeout" ? DrawStatus::TIMEOUT : DrawStatus::VALID;
                return {status, slot["penalizedMs"].as<unsigned long>(),
                        slot["boostMs"].as<unsigned long>()};
            };
            const DrawInput hunter = input("hunter", index == 1);
            const DrawInput bounty = input("bounty", index == 0);
            const auto expectBothOrders = [&](DrawComparison forward, DrawComparison reverse) {
                EXPECT_EQ(compareDraws(hunter, bounty), forward);
                EXPECT_EQ(compareDraws(bounty, hunter), reverse);
            };
            const std::string_view label = view["comparison"].as<std::string_view>();
            if (label == "missing")
                expectBothOrders(DrawComparison::INCOMPLETE, DrawComparison::INCOMPLETE);
            else if (label == "bothTimeout")
                expectBothOrders(DrawComparison::BOTH_TIMED_OUT, DrawComparison::BOTH_TIMED_OUT);
            else if (label == "tie")
                expectBothOrders(DrawComparison::TIE, DrawComparison::TIE);
            else if (hunter.status == DrawStatus::TIMEOUT)
                expectBothOrders(DrawComparison::FIRST_TIMED_OUT, DrawComparison::SECOND_TIMED_OUT);
            else if (bounty.status == DrawStatus::TIMEOUT)
                expectBothOrders(DrawComparison::SECOND_TIMED_OUT, DrawComparison::FIRST_TIMED_OUT);
            else if (label == "hunter")
                expectBothOrders(DrawComparison::FIRST_FASTER, DrawComparison::SECOND_FASTER);
            else {
                ASSERT_EQ(label, "bounty");
                expectBothOrders(DrawComparison::SECOND_FASTER, DrawComparison::FIRST_FASTER);
            }
        }
    }
}

TEST_F(DuelBaselineTests, rejectsDecisiveLossLabeledAsTie) {
    JsonObject example = *findCase(cases, "one-way-loss-of-valid-zero-report");
    JsonObject view = example["views"][1];
    view["comparison"] = "tie";
    EXPECT_NONFATAL_FAILURE(replayView(example["slots"], view, document["settings"], false),
                            "Duel comparison disagrees with the result");
}

TEST_F(DuelBaselineTests, boostCapExampleRequestsMoreThanTheLimit) {
    JsonObject example = *findCase(cases, "stacked-early-presses-at-boost-cap");
    JsonObject bounty = example["slots"]["bounty"];
    ASSERT_GT(bounty["requestedBoostMs"].as<unsigned long>(), PosseManager::getMaxBoostMs());
    ASSERT_EQ(bounty["boostMs"].as<unsigned long>(), PosseManager::getMaxBoostMs());
}

TEST_F(DuelBaselineTests, rejectsSilentPayloadUnderNegativeTieId) {
    JsonObject tie = *findCase(cases, "negative-tie-different-penalized-times");
    JsonObject silence = *findCase(cases, "both-silent-return-to-idle");
    ASSERT_TRUE(tie["slots"].set(silence["slots"]));
    ASSERT_TRUE(tie["views"].set(silence["views"]));
    EXPECT_FALSE(validateCorpus(cases));
}

TEST_F(DuelBaselineTests, rejectsDifferentDrawUnderNegativeTieId) {
    JsonObject tie = *findCase(cases, "negative-tie-different-penalized-times");
    JsonObject equal = *findCase(cases, "equal-unboosted-times");
    ASSERT_TRUE(tie["slots"].set(equal["slots"]));
    EXPECT_FALSE(validateCorpus(cases));
}

TEST_F(DuelBaselineTests, boundsEarlyPressesBeforeReplay) {
    JsonObject example = *findCase(cases, "hunter-timeout-at-equal-effective-time");
    JsonObject bounty = example["slots"]["bounty"];
    for (unsigned long count : {12UL, 2147483648UL}) {
        bounty["earlyPressCount"] = count;
        EXPECT_FALSE(validateCorpus(cases));
    }
}

TEST_F(DuelBaselineTests, rejectsMissingNegativeTie) {
    cases.remove(findCase(cases, "negative-tie-different-penalized-times"));
    EXPECT_FALSE(validateCorpus(cases));
}

TEST_F(DuelBaselineTests, rejectsDuplicateAtSameCount) {
    (*findCase(cases, "negative-tie-different-penalized-times"))["id"] = "equal-unboosted-times";
    EXPECT_FALSE(validateCorpus(cases));
}

TEST_F(DuelBaselineTests, rejectsUnknownSubstitution) {
    cases[0]["id"] = "unknown";
    EXPECT_FALSE(validateCorpus(cases));
}

TEST_F(DuelBaselineTests, rejectsMissingBountyView) {
    (*findCase(cases, "one-way-loss-of-valid-zero-report"))["views"].as<JsonArray>().remove(1);
    EXPECT_FALSE(validateCorpus(cases));
}

TEST_F(DuelBaselineTests, rejectsBountyViewWithHunterOutcome) {
    JsonObject loss = *findCase(cases, "one-way-loss-of-valid-zero-report");
    ASSERT_TRUE(loss["views"][1]["win"].set(loss["views"][0]["win"]));
    EXPECT_FALSE(validateCorpus(cases));
}

TEST_F(DuelBaselineTests, rejectsExtraViewOnSharedCase) {
    (*findCase(cases, "zero-is-valid"))["views"].as<JsonArray>().add<JsonObject>();
    EXPECT_FALSE(validateCorpus(cases));
}

TEST_F(DuelBaselineTests, rejectsChangedDeliveryUnderSameId) {
    JsonObject loss = *findCase(cases, "one-way-loss-of-valid-zero-report");
    loss["views"][0]["peerReport"] = "delivered";
    EXPECT_FALSE(validateCorpus(cases));
}

TEST_F(DuelBaselineTests, acceptsReorderedSlotFields) {
    JsonObject tie = *findCase(cases, "negative-tie-different-penalized-times");
    JsonObject hunter = tie["slots"]["hunter"];
    const long measured = hunter["measuredMs"];
    hunter.remove("measuredMs");
    hunter["measuredMs"] = measured;
    EXPECT_TRUE(validateCorpus(cases));
}

TEST_F(DuelBaselineTests, acceptsReorderedCorpus) {
    ASSERT_TRUE(cases.add(cases[0].as<JsonObjectConst>()));
    cases.remove(0);
    EXPECT_TRUE(validateCorpus(cases));
}

TEST_F(DuelBaselineTests, hunterObserver) { replay(true); }
TEST_F(DuelBaselineTests, bountyObserver) { replay(false); }
}

#endif
