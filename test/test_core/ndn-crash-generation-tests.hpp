#pragma once

#include "ndn-receipt-tests.hpp"

TEST_F(NdnReceiptTests, crashCapturedBeforeRouteCanDrainAfterFirstProvisioning) {
    MarkStorage flash;
    {
        NdnMatchStore queue(flash);
        CrashRecordStore history(flash, NDN_MATCH_NAMESPACE);
        NdnOriginStore origin(flash, originKey);
        NdnRecordRelay offline(radio, queue, history, origin, "", "", "", flash);
        CrashRecord captured{};
        captured.resetReason = 4;
        ASSERT_TRUE(history.append(captured));
        ASSERT_EQ(captured.crashNumber, 1u);
        offline.sync(false);
        deliver();
        EXPECT_EQ(crashOffers, 0u);
    }

    ASSERT_NO_FATAL_FAILURE(checkIn());
    NdnMatchStore queue(flash);
    CrashRecordStore history(flash, NDN_MATCH_NAMESPACE);
    NdnOriginStore origin(flash, originKey);
    const std::string mac = ReceiptTestSigner::hex(ndn.getMacAddress(), 6);
    NdnRecordRelay provisioned(radio, queue, history, origin, EVENT_ID, mac, signer.publicHex(),
                               flash, true);
    provisioned.sync(false);
    deliver();
    ASSERT_EQ(crashOffers, 1u);
    EXPECT_EQ(crashFrame.getNumber(), 1u);
    receipt(provisioned, saveAndSign(crashFrame));
    EXPECT_EQ(flash.read(NDN_MATCH_NAMESPACE, "ndnSaved", ""), "1");
    EXPECT_EQ(history.getSentSequence(), 0u);
}

TEST_F(NdnReceiptTests, routeDoesNotRecategorizeSealedOldCrashHistory) {
    ASSERT_NO_FATAL_FAILURE(checkIn());
    MarkStorage flash;
    NdnMatchStore queue(flash);
    CrashRecordStore history(flash, NDN_MATCH_NAMESPACE);
    NdnOriginStore origin(flash, originKey);
    CrashRecord captured{};
    ASSERT_TRUE(history.append(captured));
    ASSERT_TRUE(origin.initializeLane(SavedRecordKind::CRASH, captured.crashNumber));
    ASSERT_TRUE(history.append(captured));
    ASSERT_NO_FATAL_FAILURE(pinRoute(flash));
    const std::string mac = ReceiptTestSigner::hex(ndn.getMacAddress(), 6);
    NdnRecordRelay provisioned(radio, queue, history, origin, EVENT_ID, mac, signer.publicHex(),
                               flash);
    provisioned.sync(false);
    deliver();
    EXPECT_EQ(crashOffers, 0u);
    EXPECT_EQ(flash.read(NDN_MATCH_NAMESPACE, "ndnSaved", ""), "");

    for (unsigned i = 0; i < 9; ++i)
        ASSERT_TRUE(history.append(captured));
    ASSERT_EQ(captured.crashNumber, 11u);
    EXPECT_FALSE(history.readRecord(1, captured));
    clock.setTime(14000);
    provisioned.sync(false);
    deliver();
    ASSERT_EQ(crashOffers, 1u);
    EXPECT_EQ(crashFrame.getNumber(), 2u);
    EXPECT_TRUE(history.readRecord(2, captured));
}
