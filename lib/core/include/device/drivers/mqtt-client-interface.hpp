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

    /** Asks for a session to `config.brokerUri`, replacing any running one. */
    virtual void start(const MqttSessionConfig& config) = 0;

    /** Asks for the session to be closed. */
    virtual void stop() = 0;

    /** True between the broker's accept and the next drop. */
    virtual bool isConnected() = 0;

    /**
     * Counts broker accepts. A change means a new connection: subscriptions are
     * gone and any publish not yet delivered may be too.
     */
    virtual uint32_t connectionCount() = 0;

    /** Queues a publish; false with no connection or no room. Queued is not delivered. */
    virtual bool publish(const std::string& topic, const std::string& payload, int qos,
                         bool retain) = 0;

    /** Queues a subscription on the live connection; false with no connection or no room. */
    virtual bool subscribe(const std::string& topic, int qos) = 0;

    /** One handler for every inbound message; setting it replaces the last. */
    virtual void setMessageHandler(MessageHandler handler) = 0;
};
