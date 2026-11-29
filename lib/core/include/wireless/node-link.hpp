#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "device/drivers/peer-comms-types.hpp"
#include "device/wireless-manager.hpp"
#include "utils/uuid-bytes.hpp"

/**
 * PDN <-> FDN introduction over ESP-NOW (PktType::kNodeLink), sent once both are cabled.
 *
 * The PDN says who its player is (PDN_HELLO). An FDN running an app that drives the
 * session from its own screen answers NODE_HOSTED, and the PDN then steps aside instead
 * of starting Symbol Match, forwarding its button presses (BUTTON) so the player plays
 * with the PDN in hand. An FDN that doesn't know the packet ignores it, so older FDNs keep
 * today's behaviour.
 */
enum class NodeLinkCmd : uint8_t {
    PDN_HELLO = 0,    // PDN -> FDN: carries the player's server id
    NODE_HOSTED = 1,  // FDN -> PDN: this node runs its own session
    BUTTON = 2,       // PDN -> FDN: a button press, in `flags` as a NodeLinkButton
    COUNT,
};

/** A PDN button event; the hosting app decides what each one means. */
enum class NodeLinkButton : uint8_t {
    PRIMARY_CLICK = 0,
    SECONDARY_CLICK = 1,
    PRIMARY_LONG_PRESS = 2,
    SECONDARY_LONG_PRESS = 3,
    COUNT,
};

constexpr uint8_t NODE_LINK_FLAG_REGISTERED = 0x01;

struct NodeLinkPacket {
    uint8_t command;
    uint8_t flags;  // PDN_HELLO: NODE_LINK_FLAG_*; BUTTON: the NodeLinkButton
    uint8_t playerId[UUIDBytes::SIZE];
} __attribute__((packed));

namespace NodeLink {

struct Message {
    NodeLinkCmd command = NodeLinkCmd::PDN_HELLO;
    bool registered = false;
    UUIDBytes playerId;
    NodeLinkButton button = NodeLinkButton::PRIMARY_CLICK;
};

/** @p playerId is the nil UUID, with @p registered false, for a player with no registration. */
inline NodeLinkPacket makeHello(const UUIDBytes& playerId, bool registered) {
    NodeLinkPacket packet{};
    packet.command = static_cast<uint8_t>(NodeLinkCmd::PDN_HELLO);
    packet.flags = registered ? NODE_LINK_FLAG_REGISTERED : 0;
    std::memcpy(packet.playerId, playerId.bytes, UUIDBytes::SIZE);
    return packet;
}

inline NodeLinkPacket makeHosted() {
    NodeLinkPacket packet{};
    packet.command = static_cast<uint8_t>(NodeLinkCmd::NODE_HOSTED);
    return packet;
}

inline NodeLinkPacket makeButton(NodeLinkButton button) {
    NodeLinkPacket packet{};
    packet.command = static_cast<uint8_t>(NodeLinkCmd::BUTTON);
    packet.flags = static_cast<uint8_t>(button);
    return packet;
}

/** @return false for a packet of the wrong length, an unknown command or an unknown button. */
inline bool parse(const uint8_t* data, size_t length, Message& out) {
    if (data == nullptr || length != sizeof(NodeLinkPacket)) {
        return false;
    }
    NodeLinkPacket packet;
    std::memcpy(&packet, data, sizeof(packet));
    if (packet.command >= static_cast<uint8_t>(NodeLinkCmd::COUNT)) {
        return false;
    }
    out.command = static_cast<NodeLinkCmd>(packet.command);
    if (out.command == NodeLinkCmd::BUTTON) {
        if (packet.flags >= static_cast<uint8_t>(NodeLinkButton::COUNT)) {
            return false;
        }
        out.button = static_cast<NodeLinkButton>(packet.flags);
    }
    out.registered = (packet.flags & NODE_LINK_FLAG_REGISTERED) != 0;
    std::memcpy(out.playerId.bytes, packet.playerId, UUIDBytes::SIZE);
    return true;
}

inline int send(WirelessManager* wirelessManager, const uint8_t* mac, const NodeLinkPacket& packet) {
    if (wirelessManager == nullptr || mac == nullptr) {
        return -1;
    }
    return wirelessManager->sendEspNowData(mac, PktType::kNodeLink,
                                           reinterpret_cast<const uint8_t*>(&packet), sizeof(packet));
}

}  // namespace NodeLink

/**
 * PDN side: remembers which FDN last answered NODE_HOSTED, for the states that
 * decide between Symbol Match and stepping aside.
 */
class NodeLinkClient {
public:
    void processPacket(const uint8_t* senderMac, const uint8_t* data, size_t length) {
        NodeLink::Message message;
        if (senderMac == nullptr || !NodeLink::parse(data, length, message) ||
            message.command != NodeLinkCmd::NODE_HOSTED) {
            return;
        }
        std::memcpy(hostedMac, senderMac, sizeof(hostedMac));
        hasHostedMac = true;
    }

    bool isHostedBy(const uint8_t* mac) const {
        return hasHostedMac && mac != nullptr && std::memcmp(hostedMac, mac, sizeof(hostedMac)) == 0;
    }

    void clear() { hasHostedMac = false; }

private:
    uint8_t hostedMac[6] = {};
    bool hasHostedMac = false;
};

/**
 * FDN side: while hosting, answers each PDN_HELLO with NODE_HOSTED and keeps the
 * latest hello per sender, so the hosting app can match a cabled jack to its player.
 * BUTTON presses are queued for the app to take, sender by sender.
 */
class NodeLinkHost {
public:
    struct Hello {
        uint8_t mac[6] = {};
        NodeLink::Message message;
        bool valid = false;
    };

    void initialize(WirelessManager* wirelessManager) { this->wirelessManager = wirelessManager; }

    /** Off by default: a node that isn't hosting stays silent, as older firmware is. */
    void setHosting(bool hosting) {
        this->hosting = hosting;
        if (!hosting) {
            forgetAll();
        }
    }

    bool isHosting() const { return hosting; }

    void processPacket(const uint8_t* senderMac, const uint8_t* data, size_t length) {
        NodeLink::Message message;
        if (!hosting || senderMac == nullptr || !NodeLink::parse(data, length, message)) {
            return;
        }
        if (message.command == NodeLinkCmd::BUTTON) {
            queueButton(senderMac, message.button);
            return;
        }
        if (message.command != NodeLinkCmd::PDN_HELLO) {
            return;
        }
        Hello* slot = slotFor(senderMac);
        std::memcpy(slot->mac, senderMac, sizeof(slot->mac));
        slot->message = message;
        slot->valid = true;
        NodeLink::send(wirelessManager, senderMac, NodeLink::makeHosted());
    }

    /** @return the latest hello from @p mac, or nullptr when it hasn't said hello. */
    const Hello* helloFrom(const uint8_t* mac) const {
        if (mac == nullptr) {
            return nullptr;
        }
        for (const Hello& hello : hellos) {
            if (hello.valid && std::memcmp(hello.mac, mac, sizeof(hello.mac)) == 0) {
                return &hello;
            }
        }
        return nullptr;
    }

    void forget(const uint8_t* mac) {
        for (Hello& hello : hellos) {
            if (mac != nullptr && std::memcmp(hello.mac, mac, sizeof(hello.mac)) == 0) {
                hello.valid = false;
            }
        }
    }

    void forgetAll() {
        for (Hello& hello : hellos) {
            hello.valid = false;
        }
        clearButtons();
    }

    /** Takes the oldest queued press from @p mac; presses from other senders are dropped. */
    bool takeButton(const uint8_t* mac, NodeLinkButton& out) {
        while (buttonCount > 0) {
            const QueuedButton& next = buttons[buttonHead];
            buttonHead = (buttonHead + 1) % MAX_BUTTONS;
            --buttonCount;
            if (mac != nullptr && std::memcmp(next.mac, mac, sizeof(next.mac)) == 0) {
                out = next.button;
                return true;
            }
        }
        return false;
    }

    void clearButtons() {
        buttonHead = 0;
        buttonCount = 0;
    }

private:
    struct QueuedButton {
        uint8_t mac[6];
        NodeLinkButton button;
    };
    static constexpr size_t MAX_BUTTONS = 8;

    void queueButton(const uint8_t* mac, NodeLinkButton button) {
        if (buttonCount == MAX_BUTTONS) {
            // Full: the oldest press goes, so the latest intent survives.
            buttonHead = (buttonHead + 1) % MAX_BUTTONS;
            --buttonCount;
        }
        QueuedButton& slot = buttons[(buttonHead + buttonCount) % MAX_BUTTONS];
        std::memcpy(slot.mac, mac, sizeof(slot.mac));
        slot.button = button;
        ++buttonCount;
    }

    // One per input jack is all an FDN can be cabled to.
    static constexpr size_t MAX_HELLOS = 2;

    Hello* slotFor(const uint8_t* mac) {
        for (Hello& hello : hellos) {
            if (hello.valid && std::memcmp(hello.mac, mac, sizeof(hello.mac)) == 0) {
                return &hello;
            }
        }
        for (Hello& hello : hellos) {
            if (!hello.valid) {
                return &hello;
            }
        }
        // Both slots taken by other PDNs: replace the older one.
        Hello* oldest = &hellos[nextEvict];
        nextEvict = (nextEvict + 1) % MAX_HELLOS;
        return oldest;
    }

    WirelessManager* wirelessManager = nullptr;
    bool hosting = false;
    Hello hellos[MAX_HELLOS];
    size_t nextEvict = 0;
    QueuedButton buttons[MAX_BUTTONS] = {};
    size_t buttonHead = 0;
    size_t buttonCount = 0;
};
