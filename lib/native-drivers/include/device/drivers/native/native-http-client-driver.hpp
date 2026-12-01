#pragma once

#include "device/drivers/driver-interface.hpp"

#include <queue>

class NativeHttpClientDriver : public HttpClientDriverInterface {
public:
    using ResponseHandler = std::function<int(const HttpRequest& request, std::string& body)>;

    /**
     * Queues HTTP requests for a simulated server; an unconfigured server returns 404.
     * @p macAddress is borrowed from the device's peer driver.
     */
    NativeHttpClientDriver(const std::string& name, uint8_t* macAddress)
        : HttpClientDriverInterface(name)
        , macAddress(macAddress) {}

    /** @copydoc DriverInterface::initialize */
    int initialize() override { return 0; }

    /** Delivers one queued response after the wireless manager has enabled Wi-Fi. */
    void exec() override {
        if (!isConnected() || requests.empty()) return;

        HttpRequest request = std::move(requests.front());
        requests.pop();
        std::string body;
        const int status = respond ? respond(request, body) : 404;
        if (const std::optional<WirelessErrorInfo> failure = httpStatusFailure(status)) {
            if (request.onError) request.onError(*failure);
        } else if (request.onSuccess) {
            request.onSuccess(body);
        }
    }

    /** Installs an in-process fake HTTP server for this device. */
    void setResponseHandler(ResponseHandler handler) { respond = std::move(handler); }

    /** The simulated network does not require credentials. */
    void setWifiConfig(WifiConfig*) override {}
    /** @copydoc HttpClientInterface::isConnected */
    bool isConnected() override { return state == HttpClientState::CONNECTED; }
    /** @copydoc HttpClientInterface::queueRequest */
    bool queueRequest(HttpRequest&& request) override {
        requests.push(std::move(request));
        return true;
    }
    /** Fails all requests belonging to the Wi-Fi session being closed. */
    void disconnect() override {
        state = HttpClientState::DISCONNECTED;
        while (!requests.empty()) {
            HttpRequest request = std::move(requests.front());
            requests.pop();
            if (request.onError) {
                request.onError(
                {WirelessError::CONNECTION_FAILED, "Disconnected before an answer"});
            }
        }
    }
    /** The simulated network does not require credentials. */
    void updateConfig(WifiConfig*) override {}
    /** Simulates a successful connection. */
    void retryConnection() override { state = HttpClientState::CONNECTED; }
    /** Returns the MAC address shared with the simulated ESP-NOW driver. */
    uint8_t* getMacAddress() override { return macAddress; }
    /** Simulates switching the shared radio between Wi-Fi and ESP-NOW. */
    void setHttpClientState(HttpClientState next) override {
        if (next == HttpClientState::DISCONNECTED) {
            disconnect();
        } else {
            state = next;
        }
    }
    /** @copydoc HttpClientInterface::getHttpClientState */
    HttpClientState getHttpClientState() override { return state; }

private:
    HttpClientState state = HttpClientState::DISCONNECTED;
    std::queue<HttpRequest> requests;
    ResponseHandler respond;
    uint8_t* macAddress = nullptr;
};
