#pragma once

#include "band-registration-tests.hpp"
#include "practice-match-tests.hpp"

TEST_F(BandRegistrationTests, demoHoldLeadsToChooseTeamThenWelcome) {
    bandRegistrationDemoHoldLeadsToChooseTeamThenWelcome(this);
}

TEST_F(PlayerFetchTestSuite, chooseTeamTestIdentityRegistersMacPlayerAndEntersWelcome) {
    chooseTeamTestIdentityRegistersMacPlayerAndEntersWelcome(this);
}

TEST_F(PlayerFetchTestSuite, chooseTeamDemoKeepsNilPlayerId) {
    chooseTeamDemoKeepsNilPlayerId(this);
}

TEST_F(PlayerFetchTestSuite, pinEntryHoldStartsFirmwareUpdateAndReturnsToPinEntry) {
    pinEntryHoldStartsFirmwareUpdateAndReturnsToPinEntry(this);
}

TEST_F(PlayerFetchTestSuite, welcomeShowsPlayerNameThenHandsOff) {
    welcomeShowsPlayerNameThenHandsOff(this);
}

TEST_F(ConnectStateTests, freshContextComesAgainWhileMounted) {
    connectStateFreshContextComesAgainWhileMounted(this);
}

#include "text-lines-tests.hpp"

TEST(TextLines, keepAShortNameOnOneLine) { textLinesKeepAShortNameOnOneLine(); }

TEST(TextLines, breakAtASpace) { textLinesBreakAtASpace(); }

TEST(TextLines, fitALongestNameWithSpacesOnThreeLines) {
    textLinesFitALongestNameWithSpacesOnThreeLines();
}

TEST(TextLines, showAllOfANameThatOnlyFitsWhenFilled) {
    textLinesShowAllOfANameThatOnlyFitsWhenFilled();
}

TEST(TextLines, fillThreeLinesWithALongestNameWithoutSpaces) {
    textLinesFillThreeLinesWithALongestNameWithoutSpaces();
}

TEST(TextLines, splitAWordWiderThanTheLimit) { textLinesSplitAWordWiderThanTheLimit(); }

TEST(TextLines, cutTextBeyondTheLastLine) { textLinesCutTextBeyondTheLastLine(); }

TEST(TextLines, giveNoLinesForNoText) { textLinesGiveNoLinesForNoText(); }
