#pragma once

#include "match-manager-tests.hpp"
#include "ndn-receipt-tests.hpp"

TEST_F(NdnReceiptTests, unprovisionedOrConflictingRouteDoesNotSealAnUncertainQueue) {
    MarkStorage fresh;
    NdnMatchStore queue(fresh);
    CrashRecordStore crashStore(fresh, NDN_MATCH_NAMESPACE);
    NdnOriginStore origin(fresh, originKey);
    const std::string mac = ReceiptTestSigner::hex(ndn.getMacAddress(), 6);
    const std::string publicKey = signer.publicHex();
    {
        NdnRecordRelay unprovisioned(radio, queue, crashStore, origin, "", "", "", fresh);
        EXPECT_EQ(unprovisioned.getMatchAdmissionQueue(), nullptr);
        EXPECT_FALSE(unprovisioned.canAdmitMatch());
    }
    const std::string route = EVENT_ID + mac + publicKey;
    ASSERT_TRUE(NdnCustodyGuard::write(fresh, "route_a", route));
    ASSERT_TRUE(
    NdnCustodyGuard::write(fresh, "route_b", EVENT_ID + mac + ReceiptTestSigner(173).publicHex()));
    NdnRecordRelay conflicted(radio, queue, crashStore, origin, EVENT_ID, mac, publicKey, fresh,
                              true);
    EXPECT_FALSE(conflicted.canAdmitMatch());
    std::string value;
    EXPECT_EQ(fresh.readString(NDN_MATCH_NAMESPACE, "guard_match_a", value),
              StorageReadResult::NOT_FOUND);
    EXPECT_EQ(fresh.readString(NDN_MATCH_NAMESPACE, "guard_crash_a", value),
              StorageReadResult::NOT_FOUND);
    ASSERT_EQ(NdnCustodyGuard::read(fresh, "route_a", value), StorageReadResult::FOUND);
    EXPECT_EQ(value, route);
}

TEST_F(NdnReceiptTests, routeLossWithPendingMatchesCannotRebootstrapFromOriginalTuple) {
    MarkStorage fresh;
    NdnMatchStore queue(fresh);
    CrashRecordStore crashStore(fresh, NDN_MATCH_NAMESPACE);
    NdnOriginStore origin(fresh, originKey);
    const std::string mac = ReceiptTestSigner::hex(ndn.getMacAddress(), 6);
    const std::string publicKey = signer.publicHex();
    std::string slot;
    {
        NdnRecordRelay enrolled(radio, queue, crashStore, origin, EVENT_ID, mac, publicKey, fresh,
                                true);
        ASSERT_EQ(enrolled.getMatchAdmissionQueue(), &queue);
        ASSERT_TRUE(enrolled.canAdmitMatch());
        ASSERT_TRUE(queue.append(matchRecord()));
        ASSERT_EQ(fresh.readString(NDN_MATCH_NAMESPACE, "m_0", slot), StorageReadResult::FOUND);
        fresh.failNextRead = "route_a";
        EXPECT_FALSE(enrolled.canAdmitMatch());
        ASSERT_TRUE(fresh.remove(NDN_MATCH_NAMESPACE, "route_a"));
        ASSERT_TRUE(fresh.remove(NDN_MATCH_NAMESPACE, "route_b"));
        EXPECT_FALSE(enrolled.canAdmitMatch());
    }
    NdnRecordRelay afterBoot(radio, queue, crashStore, origin, EVENT_ID, mac, publicKey, fresh,
                             true);
    EXPECT_EQ(afterBoot.getMatchAdmissionQueue(), nullptr);
    std::string value;
    EXPECT_EQ(fresh.readString(NDN_MATCH_NAMESPACE, "route_a", value),
              StorageReadResult::NOT_FOUND);
    EXPECT_EQ(fresh.readString(NDN_MATCH_NAMESPACE, "route_b", value),
              StorageReadResult::NOT_FOUND);
    ASSERT_EQ(fresh.readString(NDN_MATCH_NAMESPACE, "m_0", value), StorageReadResult::FOUND);
    EXPECT_EQ(value, slot);
}

TEST_F(RegisteredMatchHandshakeTests, routeDenialAndAmbiguousQueueBothFallBackToLocalStorage) {
    matchManager->setNdnMatchStore(&hunterPending, []() { return false; });
    ASSERT_EQ(bountyPendingStorage.write(NDN_MATCH_NAMESPACE, "seq", "invalid"), 7u);
    ASSERT_NO_FATAL_FAILURE(negotiate());
    hunterFrames.back().deliver(bountyTap, hunterMac);
    hunterFrames.back().confirm(radioTap, bountyMac);
    ASSERT_EQ(bountyFrames.size(), 2u);
    bountyFrames.back().deliver(radioTap, bountyMac);
    bountyFrames.back().confirm(bountyTap, hunterMac);
    for (MatchManager* manager : {matchManager, &*bountyManager}) {
        ASSERT_TRUE(manager->isMatchReady());
        manager->setHunterDrawTime(220);
        manager->setBountyDrawTime(340);
        EXPECT_TRUE(manager->finalizeMatch());
        EXPECT_EQ(manager->getStoredMatchCount(), 1u);
    }
    EXPECT_EQ(hunterPendingStorage.read(NDN_MATCH_NAMESPACE, "seq", ""), "");
    EXPECT_EQ(bountyPendingStorage.read(NDN_MATCH_NAMESPACE, "seq", ""), "invalid");
}
