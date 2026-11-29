#pragma once

#include <gtest/gtest.h>
#include <cstring>

#include "wireless/node-link.hpp"

inline void nodeLinkHelloRoundTrips() {
    UUIDBytes player;
    ASSERT_TRUE(UUIDBytes::parse("0f8e2b9a-1c3d-4e5f-8a7b-6c5d4e3f2a1b", player));
    const NodeLinkPacket packet = NodeLink::makeHello(player, true);

    NodeLink::Message message;
    ASSERT_TRUE(NodeLink::parse(reinterpret_cast<const uint8_t*>(&packet), sizeof(packet), message));
    EXPECT_EQ(message.command, NodeLinkCmd::PDN_HELLO);
    EXPECT_TRUE(message.registered);
    EXPECT_TRUE(message.playerId == player);
}

inline void nodeLinkRejectsWrongLengthAndCommand() {
    NodeLinkPacket packet = NodeLink::makeHosted();
    NodeLink::Message message;
    EXPECT_FALSE(NodeLink::parse(reinterpret_cast<const uint8_t*>(&packet), sizeof(packet) - 1, message));
    packet.command = static_cast<uint8_t>(NodeLinkCmd::COUNT);
    EXPECT_FALSE(NodeLink::parse(reinterpret_cast<const uint8_t*>(&packet), sizeof(packet), message));
}

inline void nodeLinkHostedCarriesNoPlayer() {
    const NodeLinkPacket packet = NodeLink::makeHosted();
    const uint8_t fdnMac[6] = {1, 2, 3, 4, 5, 6};
    const uint8_t otherMac[6] = {1, 2, 3, 4, 5, 7};

    NodeLinkClient client;
    EXPECT_FALSE(client.isHostedBy(fdnMac));
    client.processPacket(fdnMac, reinterpret_cast<const uint8_t*>(&packet), sizeof(packet));
    EXPECT_TRUE(client.isHostedBy(fdnMac));
    EXPECT_FALSE(client.isHostedBy(otherMac));

    // A hello is not an answer, so it never marks a node as hosting.
    client.clear();
    const NodeLinkPacket hello = NodeLink::makeHello(UUIDBytes(), false);
    client.processPacket(fdnMac, reinterpret_cast<const uint8_t*>(&hello), sizeof(hello));
    EXPECT_FALSE(client.isHostedBy(fdnMac));
}

inline void nodeLinkHostKeepsHellosOnlyWhileHosting() {
    UUIDBytes player;
    ASSERT_TRUE(UUIDBytes::parse("0f8e2b9a-1c3d-4e5f-8a7b-6c5d4e3f2a1b", player));
    const NodeLinkPacket hello = NodeLink::makeHello(player, true);
    const uint8_t pdnMac[6] = {9, 8, 7, 6, 5, 4};

    NodeLinkHost host;  // no wireless manager: the NODE_HOSTED reply is dropped
    host.processPacket(pdnMac, reinterpret_cast<const uint8_t*>(&hello), sizeof(hello));
    EXPECT_EQ(host.helloFrom(pdnMac), nullptr);

    host.setHosting(true);
    host.processPacket(pdnMac, reinterpret_cast<const uint8_t*>(&hello), sizeof(hello));
    const NodeLinkHost::Hello* stored = host.helloFrom(pdnMac);
    ASSERT_NE(stored, nullptr);
    EXPECT_TRUE(stored->message.playerId == player);
    EXPECT_TRUE(stored->message.registered);

    host.forget(pdnMac);
    EXPECT_EQ(host.helloFrom(pdnMac), nullptr);
}

inline void nodeLinkButtonRoundTripsAndRejectsUnknown() {
    NodeLinkPacket packet = NodeLink::makeButton(NodeLinkButton::SECONDARY_LONG_PRESS);
    NodeLink::Message message;
    ASSERT_TRUE(NodeLink::parse(reinterpret_cast<const uint8_t*>(&packet), sizeof(packet), message));
    EXPECT_EQ(message.command, NodeLinkCmd::BUTTON);
    EXPECT_EQ(message.button, NodeLinkButton::SECONDARY_LONG_PRESS);

    packet.flags = static_cast<uint8_t>(NodeLinkButton::COUNT);
    EXPECT_FALSE(NodeLink::parse(reinterpret_cast<const uint8_t*>(&packet), sizeof(packet), message));
}

inline void nodeLinkHostQueuesButtonsPerSender() {
    const uint8_t playerMac[6] = {1, 1, 1, 1, 1, 1};
    const uint8_t otherMac[6] = {2, 2, 2, 2, 2, 2};
    const NodeLinkPacket next = NodeLink::makeButton(NodeLinkButton::PRIMARY_CLICK);
    const NodeLinkPacket confirm = NodeLink::makeButton(NodeLinkButton::SECONDARY_CLICK);
    auto bytes = [](const NodeLinkPacket& p) { return reinterpret_cast<const uint8_t*>(&p); };

    NodeLinkHost host;
    host.processPacket(playerMac, bytes(next), sizeof(next));  // not hosting: ignored
    host.setHosting(true);
    host.processPacket(playerMac, bytes(next), sizeof(next));
    host.processPacket(otherMac, bytes(confirm), sizeof(confirm));
    host.processPacket(playerMac, bytes(confirm), sizeof(confirm));

    NodeLinkButton button;
    ASSERT_TRUE(host.takeButton(playerMac, button));
    EXPECT_EQ(button, NodeLinkButton::PRIMARY_CLICK);
    ASSERT_TRUE(host.takeButton(playerMac, button));  // the other sender's press is dropped
    EXPECT_EQ(button, NodeLinkButton::SECONDARY_CLICK);
    EXPECT_FALSE(host.takeButton(playerMac, button));

    // A full queue keeps the newest presses.
    for (int i = 0; i < 10; ++i) {
        host.processPacket(playerMac, bytes(i < 9 ? next : confirm), sizeof(next));
    }
    int taken = 0;
    NodeLinkButton last = NodeLinkButton::PRIMARY_CLICK;
    while (host.takeButton(playerMac, button)) {
        last = button;
        ++taken;
    }
    EXPECT_EQ(taken, 8);
    EXPECT_EQ(last, NodeLinkButton::SECONDARY_CLICK);
}
