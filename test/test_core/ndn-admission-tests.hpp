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
    ASSERT_NO_FATAL_FAILURE(checkIn());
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

TEST_F(NdnReceiptTests, acknowledgedGuardErasureKeepsFinalizationOnLocalJson) {
    ASSERT_NO_FATAL_FAILURE(checkIn());
    ASSERT_NO_FATAL_FAILURE(pinRoute(storage));
    NdnOriginStore origin(storage, originKey);
    NdnRecordRelay relay(radio, matches, crashes, origin, "", "", "", storage);
    ASSERT_EQ(relay.getMatchAdmissionQueue(), &matches);

    NativePeerCommsDriver bountyDriver("admission-bounty");
    bountyDriver.initialize();
    bountyDriver.enable();
    WirelessManager bountyRadio(&bountyDriver, nullptr);
    FakeRemoteDeviceCoordinator bountyRdc;
    bountyRdc.setPeerMac(SerialIdentifier::INPUT_JACK, pdn.getMacAddress());
    NativePrefsDriver local("admission-local", {MATCHES_PREFS_NAMESPACE});
    Player hunter;
    Player bounty;
    const NdnMatchRecord registered = matchRecord();
    hunter.setIsHunter(true);
    bounty.setIsHunter(false);
    char hunterCode[] = "hunt";
    char bountyCode[] = "bnty";
    hunter.setUserID(hunterCode);
    bounty.setUserID(bountyCode);
    hunter.applyRegistrationProfile(registered.hunterId, "Hunter", Team{}, {});
    bounty.applyRegistrationProfile(registered.bountyId, "Bounty", Team{}, {});
    MatchManager hunterManager(&radio);
    MatchManager bountyManager(&bountyRadio);
    hunterManager.initialize(&hunter, &local);
    bountyManager.initialize(&bounty, &local);
    bountyManager.setRemoteDeviceCoordinator(&bountyRdc);
    hunterManager.setNdnMatchStore(relay.getMatchAdmissionQueue(),
                                   [&relay]() { return relay.canAdmitMatch(); });

    const auto finishMatch = [&](std::string& matchId) {
        hunterManager.initializeMatch(bountyDriver.getMacAddress());
        // Legacy offer, capability acceptance, registered offer, registered ACK.
        for (int exchange = 0; exchange < 4; ++exchange) {
            deliver();
            bountyDriver.exec();
        }
        ASSERT_TRUE(hunterManager.isMatchReady());
        ASSERT_TRUE(bountyManager.isMatchReady());
        matchId = hunterManager.getCurrentMatch()->getMatchId();
        ASSERT_TRUE(hunterManager.setHunterDrawTime(220));
        ASSERT_TRUE(hunterManager.setBountyDrawTime(340));
        hunterManager.setReceivedDrawResult();
        ASSERT_TRUE(hunterManager.finalizeMatch());
        bountyManager.clearCurrentMatch();
    };

    std::string signedMatchId;
    ASSERT_NO_FATAL_FAILURE(finishMatch(signedMatchId));
    ASSERT_EQ(hunterManager.getStoredMatchCount(), 0u);
    ASSERT_TRUE(matches.append(registered));  // A newer head was queued before the replica loss.
    relay.sync(false);
    deliver();
    ASSERT_EQ(matchOffers, 1u);
    ASSERT_EQ(matchFrame.getNumber(), 1u);
    const NdnSavedReceipt acknowledgement = saveAndSign(matchFrame);
    ASSERT_EQ(acknowledgement.kind, static_cast<uint8_t>(SavedRecordKind::MATCH));
    receipt(relay, acknowledgement);
    ASSERT_EQ(storage.read(NDN_MATCH_NAMESPACE, "saved", ""), "1");

    const std::string artifact = storage.read(NDN_MATCH_NAMESPACE, "offer_match", "");
    const unsigned writes = storage.writeAttempts;
    storage.eraseOnRead = "guard_match_a";
    std::string duringError;
    ASSERT_NO_FATAL_FAILURE(finishMatch(duringError));
    std::string value;
    ASSERT_EQ(storage.readString(NDN_MATCH_NAMESPACE, "guard_match_a", value),
              StorageReadResult::NOT_FOUND);
    EXPECT_EQ(hunterManager.getStoredMatchCount(), 1u);
    EXPECT_NE(hunterManager.toJson().find(duringError), std::string::npos);

    std::string afterErasure;
    ASSERT_NO_FATAL_FAILURE(finishMatch(afterErasure));
    EXPECT_EQ(hunterManager.getStoredMatchCount(), 2u);
    EXPECT_NE(hunterManager.toJson().find(afterErasure), std::string::npos);
    EXPECT_EQ(hunterManager.toJson().find(signedMatchId), std::string::npos);
    relay.sync(false);
    deliver();
    EXPECT_EQ(matchOffers, 1u);
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "offer_match", ""), artifact);
    EXPECT_EQ(storage.writeAttempts, writes);
    uint32_t newest = 0;
    uint32_t saved = 0;
    ASSERT_TRUE(matches.readNewest(newest, &saved));
    EXPECT_EQ(newest, 2u);
    EXPECT_EQ(saved, 1u);
}

TEST_F(NdnReceiptTests, pendingGuardErasureReopensOnlyTheExactCurrentOffer) {
    ASSERT_NO_FATAL_FAILURE(checkIn());
    ASSERT_NO_FATAL_FAILURE(pinRoute(storage));
    ASSERT_TRUE(matches.append(matchRecord()));
    NdnOriginStore origin(storage, originKey);
    NdnRecordRelay relay(radio, matches, crashes, origin, "", "", "", storage);
    relay.sync(false);
    deliver();
    ASSERT_EQ(matchOffers, 1u);
    const NdnOrigin::MatchFrame original = matchFrame;
    const NdnSavedReceipt acknowledgement = saveAndSign(original);
    ASSERT_EQ(acknowledgement.kind, static_cast<uint8_t>(SavedRecordKind::MATCH));

    storage.eraseOnRead = "guard_match_b";
    EXPECT_FALSE(relay.canAdmitMatch());
    std::string value;
    ASSERT_EQ(storage.readString(NDN_MATCH_NAMESPACE, "guard_match_b", value),
              StorageReadResult::NOT_FOUND);
    const unsigned writes = storage.writeAttempts;
    EXPECT_TRUE(relay.canAdmitMatch());
    EXPECT_EQ(storage.writeAttempts, writes);
    receipt(relay, acknowledgement);
    EXPECT_EQ(storage.markAttempts, 0u);

    clock.advance(12001);
    relay.sync(false);
    deliver();
    ASSERT_EQ(matchOffers, 2u);
    EXPECT_EQ(
    std::memcmp(original.canonicalBytes(), matchFrame.canonicalBytes(), original.SIGNED_SIZE), 0);
    receipt(relay, acknowledgement);
    EXPECT_EQ(storage.read(NDN_MATCH_NAMESPACE, "saved", ""), "1");
}
