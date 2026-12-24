#pragma once

#include <cstdint>
#include <functional>
#include <string>

struct MqttSessionConfig {
    /** `mqtt://host:port`. */
    std::string brokerUri;
    std::string clientId;
    /** Published retained by the broker if this session drops; empty for none. */
    std::string willTopic;
    std::string willPayload;
    uint16_t keepAliveSeconds = 15;
};

/**
 * One broker session. Every call returns at once: the driver does its network
 * work on a task of its own, so a caller on the main loop is never held up by a
 * slow or dead connection. The message handler fires from the driver's exec()
 * on the main loop.
 */
class MqttClientInterface {
public:
    /** `retained` is true for a message the broker stored before this subscription. */
    using MessageHandler =
    std::function<void(const std::string& topic, const std::string& payload, bool retained)>;

    /** Lets a driver close its session through this pointer. */
    virtual ~MqttClientInterface() = default;

    /** Asks for a session to `config.brokerUri`, replacing any running one. False when the driver
     * cannot take the request. */
    virtual bool start(const MqttSessionConfig& config) = 0;

    /** Asks for the session to be closed. */
    virtual void stop() = 0;

    /** True between the broker's accept and the next drop. */
    virtual bool isConnected() = 0;

    /**
     * Counts broker accepts. A change means a new connection: subscriptions are
     * gone and any publish not yet delivered may be too.
     */
    virtual uint32_t connectionCount() = 0;

    /**
     * Queues a publish and returns a nonzero ticket, or 0 when there is no
     * connection or no room. A QoS 1 ticket comes back through takeDelivered()
     * once the broker has acknowledged it; a ticket that never comes back was
     * not confirmed delivered, and the message may or may not have arrived.
     */
    virtual uint32_t publish(const std::string& topic, const std::string& payload, int qos,
                             bool retain) = 0;

    /** Takes one acknowledged QoS 1 ticket; false when none is waiting. */
    virtual bool takeDelivered(uint32_t& ticket) = 0;

    /** Queues a subscription on the live connection; false with no connection or no room. */
    virtual bool subscribe(const std::string& topic, int qos) = 0;

    /** One handler for every inbound message; setting it replaces the last. */
    virtual void setMessageHandler(MessageHandler handler) = 0;
};
