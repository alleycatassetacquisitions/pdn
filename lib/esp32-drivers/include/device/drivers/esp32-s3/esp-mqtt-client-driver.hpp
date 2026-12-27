#pragma once

#include <atomic>
#include <deque>
#include <string>
#include <utility>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <mqtt_client.h>

#include "device/drivers/driver-interface.hpp"
#include "device/drivers/logger.hpp"

/**
 * One MQTT session on IDF's esp-mqtt.
 *
 * Every esp-mqtt call is made from a worker task this driver owns. esp-mqtt
 * holds one lock across its blocking network work (a connect, a write into a
 * full send buffer), and a caller that takes that lock waits out the whole
 * timeout. On the main loop that wait stopped beats for seconds. The interface
 * calls therefore only queue a command, and the worker runs it.
 *
 * Inbound messages cross back through a locked queue and are handed out from
 * exec() on the main loop.
 */
class EspMqttClientDriver : public MqttClientDriverInterface {
public:
    /** The session is opened by start(), not here. */
    explicit EspMqttClientDriver(const std::string& name)
        : MqttClientDriverInterface(name)
        , lock(xSemaphoreCreateMutex())
        , wake(xSemaphoreCreateBinary()) {}

    /** Starts the worker; -1 when it cannot be created. */
    int initialize() override {
        if (lock == nullptr || wake == nullptr) return -1;
        return xTaskCreatePinnedToCore(&run, "rdn_mqtt", STACK_BYTES, this, PRIORITY, nullptr,
                                       CORE) == pdPASS
               ? 0
               : -1;
    }

    /** Delivers queued inbound messages to the handler, oldest first. */
    void exec() override {
        std::deque<Inbound> pending;
        xSemaphoreTake(lock, portMAX_DELAY);
        pending.swap(inbox);
        inboxBytes = 0;
        const uint32_t dropped = droppedMessages;
        droppedMessages = 0;
        xSemaphoreGive(lock);
        if (dropped > 0) {
            LOG_W(TAG, "dropped %lu inbound messages: inbox over %u bytes",
                  static_cast<unsigned long>(dropped), static_cast<unsigned>(INBOX_MAX_BYTES));
        }
        if (!handler) return;
        for (const Inbound& message : pending) {
            handler(message.topic, message.payload, message.retained);
        }
    }

    /**
     * Asks for a session to `config.brokerUri`. Only the latest request counts:
     * the worker closes whatever is running and opens this one, however many
     * requests arrived while it was busy.
     */
    void start(const MqttSessionConfig& config) override {
        xSemaphoreTake(lock, portMAX_DELAY);
        desired = config;
        wanted = true;
        ++generation;
        // Publishes and subscriptions queued for the old session mean nothing to the new one.
        commands.clear();
        xSemaphoreGive(lock);
        xSemaphoreGive(wake);
    }

    /** Asks for the session to be closed. Like start(), only the latest request counts. */
    void stop() override {
        // Read by publish() and subscribe() at once, so nothing more is queued
        // for a session the caller has already given up on.
        connected.store(false);
        xSemaphoreTake(lock, portMAX_DELAY);
        wanted = false;
        ++generation;
        commands.clear();
        xSemaphoreGive(lock);
        xSemaphoreGive(wake);
    }

    /** Follows the client's connect and disconnect events. */
    bool isConnected() override { return connected.load(); }

    /** Incremented on every broker accept. */
    uint32_t connectionCount() override { return connections.load(); }

    /** Queues the publish for the worker; false with no connection or a full queue. */
    bool publish(const std::string& topic, const std::string& payload, int qos,
                 bool retain) override {
        if (!connected.load()) return false;
        Command command;
        command.kind = Command::Kind::PUBLISH;
        command.topic = topic;
        command.payload = payload;
        command.qos = qos;
        command.retain = retain;
        return push(std::move(command));
    }

    /** Queues the subscription for the worker. */
    bool subscribe(const std::string& topic, int qos) override {
        if (!connected.load()) return false;
        Command command;
        command.kind = Command::Kind::SUBSCRIBE;
        command.topic = topic;
        command.qos = qos;
        return push(std::move(command));
    }

    /** The handler runs from exec() on the main loop. */
    void setMessageHandler(MessageHandler messageHandler) override {
        handler = std::move(messageHandler);
    }

private:
    static constexpr const char* TAG = "MQTT";
    static constexpr int RECONNECT_MS = 1000;
    /** One connect or write may block the worker this long. */
    static constexpr int NETWORK_TIMEOUT_MS = 3000;
    static constexpr int BUFFER_BYTES = 2048;
    /** Bounds what a burst of retained messages can hold before exec() drains it. */
    static constexpr size_t INBOX_MAX_BYTES = 64 * 1024;
    /** Publishes and subscriptions that may wait for the worker. Past this they are refused. */
    static constexpr size_t COMMAND_LIMIT = 48;
    static constexpr int KEEP_ALIVE_S = 15;
    static constexpr uint32_t STACK_BYTES = 6144;
    // Above the main loop: a queued command should reach the network promptly,
    // and the worker spends its life blocked on the queue or the socket.
    static constexpr UBaseType_t PRIORITY = 3;
    static constexpr BaseType_t CORE = 0;
    static constexpr int STOP_RETRY_MS = 500;
    /** A wanted session with no broker for this long is closed and opened again. */
    static constexpr int CONNECT_GIVE_UP_MS = 30000;
    /** How often the worker retries a wanted session that failed to open. */
    static constexpr int RETRY_MS = 1000;

    struct Command {
        enum class Kind : uint8_t { PUBLISH, SUBSCRIBE };
        Kind kind = Kind::PUBLISH;
        std::string topic;
        std::string payload;
        int qos = 0;
        bool retain = false;
    };

    struct Inbound {
        std::string topic;
        std::string payload;
        bool retained;
    };

    bool push(Command&& command) {
        xSemaphoreTake(lock, portMAX_DELAY);
        const bool room = commands.size() < COMMAND_LIMIT;
        if (room) commands.push_back(std::move(command));
        xSemaphoreGive(lock);
        if (room) xSemaphoreGive(wake);
        return room;
    }

    static void run(void* arg) {
        auto* self = static_cast<EspMqttClientDriver*>(arg);
        for (;;) {
            // Woken by a request, or after RETRY_MS to try again a session that
            // is wanted and could not be opened.
            xSemaphoreTake(self->wake, pdMS_TO_TICKS(RETRY_MS));
            self->applyDesiredSession();
            for (;;) {
                Command command;
                xSemaphoreTake(self->lock, portMAX_DELAY);
                const bool any = !self->commands.empty();
                if (any) {
                    command = std::move(self->commands.front());
                    self->commands.pop_front();
                }
                xSemaphoreGive(self->lock);
                if (!any) break;
                self->execute(command);
            }
        }
    }

    // Worker task only. Brings the running session in line with the latest
    // start() or stop(). A wanted session that is not there is opened, and one
    // that has gone CONNECT_GIVE_UP_MS without a broker is closed and opened
    // again: esp-mqtt's own task can exit without reporting anything (a failed
    // allocation while it builds its transport), and from outside that looks
    // exactly like a session that is still trying.
    void applyDesiredSession() {
        xSemaphoreTake(lock, portMAX_DELAY);
        const uint32_t target = generation;
        const bool want = wanted;
        const MqttSessionConfig config = desired;
        xSemaphoreGive(lock);
        const TickType_t now = xTaskGetTickCount();
        if (connected.load()) lastAliveAt = now;
        const bool givenUp =
        client != nullptr && now - lastAliveAt >= pdMS_TO_TICKS(CONNECT_GIVE_UP_MS);
        if (target != applied || givenUp) {
            close();
            applied = target;
        }
        if (want && client == nullptr) {
            open(config);
            lastAliveAt = now;
        }
    }

    // Worker task only.
    void execute(const Command& command) {
        switch (command.kind) {
            case Command::Kind::PUBLISH:
                if (client != nullptr) {
                    esp_mqtt_client_publish(client, command.topic.c_str(), command.payload.data(),
                                            static_cast<int>(command.payload.size()), command.qos,
                                            command.retain ? 1 : 0);
                }
                break;
            case Command::Kind::SUBSCRIBE:
                if (client != nullptr) {
                    esp_mqtt_client_subscribe_single(client, command.topic.c_str(), command.qos);
                }
                break;
        }
    }

    // Worker task only.
    void open(const MqttSessionConfig& config) {
        esp_mqtt_client_config_t settings = {};
        settings.broker.address.uri = config.brokerUri.c_str();
        settings.credentials.client_id = config.clientId.c_str();
        settings.session.keepalive = KEEP_ALIVE_S;
        if (!config.willTopic.empty()) {
            settings.session.last_will.topic = config.willTopic.c_str();
            settings.session.last_will.msg = config.willPayload.c_str();
            settings.session.last_will.msg_len = static_cast<int>(config.willPayload.size());
            settings.session.last_will.qos = 1;
            settings.session.last_will.retain = 1;
        }
        settings.network.reconnect_timeout_ms = RECONNECT_MS;
        settings.network.timeout_ms = NETWORK_TIMEOUT_MS;
        settings.buffer.size = BUFFER_BYTES;
        settings.buffer.out_size = BUFFER_BYTES;

        client = esp_mqtt_client_init(&settings);
        if (client == nullptr) {
            LOG_E(TAG, "esp_mqtt_client_init failed");
            return;
        }
        esp_mqtt_client_register_event(client, MQTT_EVENT_ANY, &onEvent, this);
        if (esp_mqtt_client_start(client) != ESP_OK) {
            LOG_E(TAG, "esp_mqtt_client_start failed");
            esp_mqtt_client_destroy(client);
            client = nullptr;
        }
    }

    // Worker task only. Stops the client and frees it. A stop fails in two
    // cases. The usual one is a client whose own task has already exited: there
    // is nothing to stop, and destroying it is safe and is the only way to get
    // its memory back. The rare one is a running client that could not build
    // its disconnect message; esp_mqtt_client_disconnect makes the client task
    // drop the connection itself, so a second stop has no message to build.
    void close() {
        if (client == nullptr) return;
        connected.store(false);
        esp_mqtt_client_unregister_event(client, MQTT_EVENT_ANY, &onEvent);
        if (esp_mqtt_client_stop(client) != ESP_OK) {
            esp_mqtt_client_disconnect(client);
            vTaskDelay(pdMS_TO_TICKS(STOP_RETRY_MS));
            esp_mqtt_client_stop(client);
        }
        esp_mqtt_client_destroy(client);
        client = nullptr;
        connected.store(false);
    }

    // Runs on the esp-mqtt task.
    static void onEvent(void* arg, esp_event_base_t, int32_t id, void* data) {
        auto* self = static_cast<EspMqttClientDriver*>(arg);
        auto* event = static_cast<esp_mqtt_event_handle_t>(data);
        if (id == MQTT_EVENT_CONNECTED) {
            self->connections.fetch_add(1);
            self->connected.store(true);
        } else if (id == MQTT_EVENT_DISCONNECTED) {
            self->connected.store(false);
        } else if (id == MQTT_EVENT_DATA) {
            // A message larger than the buffer arrives in pieces; nothing this
            // node subscribes to is that large, so a fragment is dropped whole.
            if (event->current_data_offset != 0 || event->data_len != event->total_data_len) {
                return;
            }
            const size_t size = static_cast<size_t>(event->topic_len + event->data_len);
            xSemaphoreTake(self->lock, portMAX_DELAY);
            if (self->inboxBytes + size > INBOX_MAX_BYTES) {
                ++self->droppedMessages;
            } else {
                self->inbox.push_back({std::string(event->topic, event->topic_len),
                                       std::string(event->data, event->data_len),
                                       event->retain != 0});
                self->inboxBytes += size;
            }
            xSemaphoreGive(self->lock);
        }
    }

    // Worker task only.
    esp_mqtt_client_handle_t client = nullptr;
    uint32_t applied = 0;
    /** When the session was last opened or last seen connected. */
    TickType_t lastAliveAt = 0;

    std::atomic<bool> connected{false};
    std::atomic<uint32_t> connections{0};
    // Main loop only.
    MessageHandler handler;

    // Everything below is guarded by `lock`.
    SemaphoreHandle_t lock;
    SemaphoreHandle_t wake;
    /** The session the caller last asked for, and a count of its requests. */
    MqttSessionConfig desired;
    bool wanted = false;
    uint32_t generation = 0;
    std::deque<Command> commands;
    std::deque<Inbound> inbox;
    size_t inboxBytes = 0;
    uint32_t droppedMessages = 0;
};
