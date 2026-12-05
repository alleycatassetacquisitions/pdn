#pragma once

#include "application-frame-hand-off-tests.hpp"
#include "fdn-registration-tests.hpp"
#include "rdc-application-frame-tests.hpp"

TEST_F(AlleycatApiTestSuite, playerApiQueuesBandLookupAsUpperHex) {
    playerApiQueuesBandLookupAsUpperHex(this);
}
TEST_F(AlleycatApiTestSuite, playerApiQueuesNoLookupForUidOfAnotherLength) {
    playerApiQueuesNoLookupForUidOfAnotherLength(this);
}
TEST_F(AlleycatApiTestSuite, playerApiReportsKeyIssuedOnlyForThirtyTwoByteKey) {
    playerApiReportsKeyIssuedOnlyForThirtyTwoByteKey(this);
}
TEST_F(AlleycatApiTestSuite, playerApiReportsUndecodableAnswerAsFailedWithoutKey) {
    playerApiReportsUndecodableAnswerAsFailedWithoutKey(this);
}
TEST_F(AlleycatApiTestSuite, playerApiHandsNoKeyWithFailedLookup) {
    playerApiHandsNoKeyWithFailedLookup(this);
}
TEST_F(AlleycatApiTestSuite, playerApiClassifiesLookupErrors) {
    playerApiClassifiesLookupErrors(this);
}
TEST_F(AlleycatApiTestSuite, playerApiReportsRefusedLookupAsUntrustedOnce) {
    playerApiReportsRefusedLookupAsUntrustedOnce(this);
}
TEST_F(AlleycatApiTestSuite, playerApiEndsLookupWithoutHttpClient) {
    playerApiEndsLookupWithoutHttpClient(this);
}
TEST_F(AlleycatApiTestSuite, playerApiNeverLogsBandUid) { playerApiNeverLogsBandUid(this); }
TEST(HttpRequest, withoutPrivatePartLogsWholePath) { httpRequestWithoutPrivatePartLogsWholePath(); }
TEST(BandReader, isReachedThroughDriverFramework) { bandReaderIsReachedThroughDriverFramework(); }

TEST(PlayerProvider, clearDropsAndOverwritesRecordKey) {
    playerProviderClearDropsAndOverwritesRecordKey();
}
TEST_F(RDCHelloTests, applicationFrameRoutesByKindWithItsJack) {
    rdcApplicationFrameRoutesByKindWithItsJack(this);
}
TEST_F(RDCHelloTests, applicationFrameCountsOnlyFromTheJacksHelloPeer) {
    rdcApplicationFrameCountsOnlyFromTheJacksHelloPeer(this);
}
TEST_F(RDCHelloTests, applicationFrameFromAConnectingPeerWaitsForItToConnect) {
    rdcApplicationFrameFromAConnectingPeerWaitsForItToConnect(this);
}
TEST_F(RDCHelloTests, applicationFrameIsWrittenAfterHelloToAConnectedJack) {
    rdcApplicationFrameIsWrittenAfterHelloToAConnectedJack(this);
}
TEST_F(RDCHelloTests, applicationFrameIsDroppedWhenThePeerLeavesFirst) {
    rdcApplicationFrameIsDroppedWhenThePeerLeavesFirst(this);
}
TEST(ApplicationFrameHandOff, keepsFramesWholeAcrossTwoThreads) {
    applicationFrameHandOffKeepsFramesWholeAcrossTwoThreads();
}
