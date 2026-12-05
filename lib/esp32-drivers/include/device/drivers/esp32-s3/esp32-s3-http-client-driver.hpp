#pragma once

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <esp_event.h>
#include <esp_netif.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_log.h>
#include <esp_netif_sntp.h>
#include <esp_mac.h>
#include <esp_http_client.h>
#include <queue>
#include <sdkconfig.h>
#include "device/drivers/driver-interface.hpp"
#include "device/drivers/esp32-s3/authorized-https-transport.hpp"
#include "wireless/tls-clock-gate.hpp"
#include "wireless/wireless-types.hpp"
#include "utils/simple-timer.hpp"

// The clock gates are not a substitute for checking elapsed certificate validity.
#if !CONFIG_MBEDTLS_HAVE_TIME_DATE
#error "CONFIG_MBEDTLS_HAVE_TIME_DATE is off: HTTPS certificate dates would not be checked"
#endif

// Forward declaration for the event handler
class Esp32S3HttpClient;
static const char* const HTTP_TAG = "HttpClient";

inline esp_err_t esp32_http_event_handler(esp_http_client_event_t* evt);

/**
 * Handles WiFi connection and HTTP requests using ESP-IDF's esp_http_client.
 *
 * This class manages:
 * - WiFi connection establishment and monitoring
 * - HTTP client initialization and cleanup
 * - Asynchronous request queueing and processing
 * - Retry logic with exponential backoff
 */
class Esp32S3HttpClient : public HttpClientDriverInterface {
public:
    static const int CONNECT_POLL_MS = 100;
    static const int WIFI_CONNECTION_TIMEOUT_MS = 12500;  // 2.5 sec * 5 attempts
    static const uint8_t MAX_RETRIES = 1;

    Esp32S3HttpClient(const std::string& name, WifiConfig* config)
        : HttpClientDriverInterface(name)
        , wifiConfig(config) {
    }

    ~Esp32S3HttpClient() override {
        disconnect();
        if (clockSyncStarted) {
            esp_netif_sntp_deinit();
        }
    }

    int initialize() override {
        wifiConnected = false;
        httpClientInitialized = false;
        wifiGivenUp = false;

        return 0;
    }

    void setWifiConfig(WifiConfig* config) override {
        wifiConfig = config;
        wifiConnected = false;
        httpClientInitialized = false;
        wifiGivenUp = false;

        LOG_I(HTTP_TAG, "Connecting to: %s", wifiConfig->ssid.c_str());
        startWifiConnection();
        connectionAttemptTimer.setTimer(WIFI_CONNECTION_TIMEOUT_MS);
    }

    bool isConnected() override {
        return wifiConnected && httpClientInitialized;
    }

    /**
     * Takes ownership of @p request; a large payload is moved, not copied.
     * Unless the server address is `https://` the request fails at once with
     * SERVER_NOT_TRUSTED and nothing is sent.
     */
    bool queueRequest(HttpRequest&& request) override {
        if (!isHttpsAddress(wifiConfig->baseUrl)) {
            LOG_E(HTTP_TAG, "Request refused: BASE_URL is not https://");
            if (request.onError) {
                request.onError(
                {WirelessError::SERVER_NOT_TRUSTED, "Server address is not https://"});
            }
            return false;
        }
        httpQueue.push(std::move(request));
        return true;
    }

    void exec() override {
        if (!wifiConnected && !wifiGivenUp && connectionAttemptTimer.isRunning()) {
            checkWifiConnection();
        } else if (wifiConnected && !httpClientInitialized) {
            httpClientInitialized = initializeHttpClient();
        } else if (wifiConnected) {
            processQueuedRequests();
            checkOngoingRequests();
        }
    }

    void disconnect() override {
        cleanupHttpClient();
        // Every request still queued, whether in flight, waiting out a retry
        // backoff or not yet started, belongs to the WiFi trip that is ending,
        // and its caller has moved on with the radio. Replaying one on a later
        // trip would deliver an answer to a caller that no longer expects it. A
        // callback that queues a new request from here has it failed too.
        while (!httpQueue.empty()) {
            completeFront(false, {WirelessError::CONNECTION_FAILED, "Disconnected before an answer"});
        }
        autoReconnect.store(false);
        esp_wifi_disconnect();  // Leave the AP but keep the radio on for ESP-NOW

        wifiConnected = false;
        httpClientInitialized = false;
        wifiGivenUp = false;
        connectionAttemptTimer.invalidate();
        clockGate.reset();
        httpClientState = HttpClientState::DISCONNECTED;
    }

    void updateConfig(WifiConfig* config) override {
        bool needsReconnect = wifiConnected &&
                              (config->ssid != wifiConfig->ssid || config->password != wifiConfig->password);

        wifiConfig = config;

        if (needsReconnect) {
            disconnect();
            setWifiConfig(config);
        }
    }

    void retryConnection() override {
        if (!wifiConnected) {
            LOG_I(HTTP_TAG, "Retrying WiFi connection...");
            wifiGivenUp = false;
            startWifiConnection();
            connectionAttemptTimer.setTimer(WIFI_CONNECTION_TIMEOUT_MS);
        }
    }

    uint8_t* getMacAddress() override {
        esp_read_mac(macAddress_, ESP_MAC_WIFI_STA);
        return macAddress_;
    }

    void setHttpClientState(HttpClientState state) override {
        if (state == HttpClientState::CONNECTED && httpClientState != HttpClientState::CONNECTED) {
            connect();
        } else if (state == HttpClientState::DISCONNECTED && httpClientState != HttpClientState::DISCONNECTED) {
            disconnect();
        }
        httpClientState = state;
    }

    HttpClientState getHttpClientState() override {
        return httpClientState;
    }

    void connect() {
        LOG_I(HTTP_TAG, "Enabling HTTP mode...");

        if (wifiConnected && isStationConnected()) {
            LOG_D(HTTP_TAG, "Already connected to WiFi");
        }

        // Start WiFi connection
        startWifiConnection();
        connectionAttemptTimer.setTimer(WIFI_CONNECTION_TIMEOUT_MS);

        // Wait for connection with timeout
        int attempts = 0;
        const int maxAttempts = 50;  // 5 seconds max (50 * 100ms)
        while (!isStationConnected() && attempts < maxAttempts) {
            vTaskDelay(pdMS_TO_TICKS(CONNECT_POLL_MS));
            attempts++;
        }

        if (isStationConnected()) {
            wifiConnected = true;
            wifiGivenUp = false;
            connectionAttemptTimer.invalidate();
            startClockSync();
            channel = stationChannel();
            LOG_I(HTTP_TAG, "WiFi connected, IP: %s, Channel: %d",
                  stationIpString().c_str(), channel);

            if (!httpClientInitialized) {
                httpClientInitialized = initializeHttpClient();
            }
            httpClientState = HttpClientState::CONNECTED;
        } else {
            LOG_W(HTTP_TAG, "WiFi connection failed after %d attempts", attempts);
        }
    }

    friend esp_err_t esp32_http_event_handler(esp_http_client_event_t* evt);

private:
    // SNTP starts on the first Wi-Fi connection and lwIP re-polls on its own. A
    // later connection asks again at once while the clock is unset, and restarts
    // SNTP if the configuration now names another server.
    void startClockSync() {
        if (wifiConfig->ntpServer.empty()) return;
        if (clockSyncStarted && sntpServer == wifiConfig->ntpServer) {
            if (!TlsClockGate::isClockSet()) {
                esp_netif_sntp_start();
            }
            return;
        }
        if (clockSyncStarted) {
            esp_netif_sntp_deinit();
        }
        // lwIP keeps this pointer, not a copy, so the driver owns the string.
        sntpServer = wifiConfig->ntpServer;
        esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(sntpServer.c_str());
        config.wait_for_sync = false;
        clockSyncStarted = esp_netif_sntp_init(&config) == ESP_OK;
        if (!clockSyncStarted) {
            LOG_E(HTTP_TAG, "SNTP did not start (%s)", sntpServer.c_str());
        }
    }

    /**
     * Station states this driver distinguishes. IDF only delivers these as
     * events, so the current state is tracked here for callers that poll.
     */
    enum class StationStatus { DISCONNECTED,
                               NO_SSID_AVAIL,
                               CONNECT_FAILED,
                               CONNECTION_LOST,
                               CONNECTED };

    // Written from the WiFi event task and read from exec() on the main loop.
    static inline std::atomic<StationStatus> stationStatus{StationStatus::DISCONNECTED};
    static inline std::atomic<uint32_t> stationIp{0};
    // IDF does not retry a dropped association, so the disconnect handler
    // consults this and re-dials.
    static inline std::atomic<bool> autoReconnect{false};
    static inline bool wifiStackReady = false;

    static void onWifiEvent(void* arg, esp_event_base_t base, int32_t id, void* data) {
        (void)arg;
        if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
            // Connected means an IP exists, not merely associated, so this is the
            // event that counts.
            auto* event = static_cast<ip_event_got_ip_t*>(data);
            stationIp.store(event->ip_info.ip.addr);
            stationStatus.store(StationStatus::CONNECTED);
            return;
        }
        if (base != WIFI_EVENT || id != WIFI_EVENT_STA_DISCONNECTED) {
            return;
        }
        auto* event = static_cast<wifi_event_sta_disconnected_t*>(data);
        bool wasConnected = stationStatus.load() == StationStatus::CONNECTED;
        stationIp.store(0);
        switch (event->reason) {
            case WIFI_REASON_NO_AP_FOUND:
                stationStatus.store(StationStatus::NO_SSID_AVAIL);
                break;
            case WIFI_REASON_AUTH_FAIL:
            case WIFI_REASON_ASSOC_FAIL:
            case WIFI_REASON_HANDSHAKE_TIMEOUT:
                stationStatus.store(StationStatus::CONNECT_FAILED);
                break;
            default:
                stationStatus.store(wasConnected ? StationStatus::CONNECTION_LOST
                                                 : StationStatus::DISCONNECTED);
                break;
        }
        if (autoReconnect.load()) {
            esp_wifi_connect();
        }
    }

    /**
     * Brings up everything a station needs: the netif and event loop, the radio
     * if nothing has started it, a default STA netif for DHCP, and the two event
     * handlers. The ESP-NOW driver raises the same radio and creates the same
     * netif, so those two steps are individually guarded and no-op on the second
     * caller; the event handlers are registered only here, so this body still
     * runs in full even when ESP-NOW got there first.
     */
    void ensureWifiStack() {
        if (wifiStackReady) {
            return;
        }
        esp_netif_init();
        esp_event_loop_create_default();
        wifi_mode_t mode;
        if (esp_wifi_get_mode(&mode) == ESP_ERR_WIFI_NOT_INIT) {
            wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
            if (esp_wifi_init(&init) != ESP_OK) {
                LOG_E(HTTP_TAG, "esp_wifi_init failed");
                return;
            }
            esp_wifi_set_storage(WIFI_STORAGE_RAM);
        }
        if (esp_netif_get_handle_from_ifkey("WIFI_STA_DEF") == nullptr) {
            esp_netif_create_default_wifi_sta();
        }
        esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &onWifiEvent, nullptr, nullptr);
        esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &onWifiEvent, nullptr, nullptr);
        esp_wifi_set_mode(WIFI_MODE_STA);
        esp_wifi_start();
        wifiStackReady = true;
    }

    static bool isStationConnected() {
        return stationStatus.load() == StationStatus::CONNECTED;
    }

    static int stationChannel() {
        uint8_t primary = 0;
        wifi_second_chan_t secondary = WIFI_SECOND_CHAN_NONE;
        esp_wifi_get_channel(&primary, &secondary);
        return primary;
    }

    static std::string stationIpString() {
        uint32_t addr = stationIp.load();
        char text[16] = {};
        std::snprintf(text, sizeof(text), "%u.%u.%u.%u",
                      static_cast<unsigned>(addr & 0xFF), static_cast<unsigned>((addr >> 8) & 0xFF),
                      static_cast<unsigned>((addr >> 16) & 0xFF), static_cast<unsigned>((addr >> 24) & 0xFF));
        return text;
    }

    void startWifiConnection() {
        ensureWifiStack();
        autoReconnect.store(true);
        esp_wifi_disconnect();

        wifi_config_t config = {};
        // IDF assumes a WPA2 floor only for passwords of 8+ characters; set it
        // outright so a shorter one cannot join an open AP broadcasting our SSID.
        config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        // memcpy rather than snprintf: a 32-character SSID or a 64-character key
        // fills the field exactly, leaving no room for a terminator to be written.
        std::memcpy(config.sta.ssid, wifiConfig->ssid.data(),
                    std::min(wifiConfig->ssid.size(), sizeof(config.sta.ssid)));
        std::memcpy(config.sta.password, wifiConfig->password.data(),
                    std::min(wifiConfig->password.size(), sizeof(config.sta.password)));
        esp_wifi_set_config(WIFI_IF_STA, &config);

        stationStatus.store(StationStatus::DISCONNECTED);
        esp_wifi_connect();
        LOG_I(HTTP_TAG, "Starting WiFi connection, timeout: %dms", WIFI_CONNECTION_TIMEOUT_MS);
    }

    void checkWifiConnection() {
        connectionAttemptTimer.updateTime();

        // Check if we've connected
        if (isStationConnected()) {
            channel = stationChannel();
            LOG_I(HTTP_TAG, "WiFi connected, IP: %s, Channel: %d", stationIpString().c_str(), channel);
            wifiConnected = true;
            wifiGivenUp = false;
            startClockSync();
            connectionAttemptTimer.invalidate();
            httpClientInitialized = initializeHttpClient();
            // Leave auto-reconnect ON so WiFi recovers from disconnections
            return;
        }

        // Check if connection timeout expired
        if (connectionAttemptTimer.expired()) {
            logWifiStatusError();
            wifiGivenUp = true;
            LOG_W(HTTP_TAG, "WiFi connection timeout after %dms. Device will work offline with ESP-NOW only.", WIFI_CONNECTION_TIMEOUT_MS);
            autoReconnect.store(false);  // Stop the retry spam
            esp_wifi_disconnect();       // Leave the AP but keep the radio on for ESP-NOW

            connectionAttemptTimer.invalidate();
        }
    }

    void logWifiStatusError() {
        const char* msg = "Unknown error";

        switch (stationStatus.load()) {
            case StationStatus::NO_SSID_AVAIL: msg = "SSID not found"; break;
            case StationStatus::CONNECT_FAILED: msg = "Connection failed"; break;
            case StationStatus::CONNECTION_LOST: msg = "Connection lost"; break;
            case StationStatus::DISCONNECTED: msg = "Disconnected"; break;
            default: break;
        }

        LOG_E(HTTP_TAG, "WiFi failed: %s (%s)", msg, wifiConfig->ssid.c_str());
    }

    bool initializeHttpClient() {
        // The SDK's debug logs include the HTTP request line.
        esp_log_level_set("HTTP_CLIENT", ESP_LOG_WARN);
        esp_http_client_config_t config = {};
        config.event_handler = esp32_http_event_handler;
        config.timeout_ms = 10000;
        config.user_data = this;
        config.keep_alive_enable = true;
        config.url = wifiConfig->baseUrl.c_str();
        config.transport = transport.initialize();
        if (config.transport == nullptr) {
            LOG_E(HTTP_TAG, "Failed to init authorized HTTPS transport");
            return false;
        }
        // A redirect could lead away from https, so none is followed; it is
        // answered as a failed request instead (httpStatusFailure).
        config.disable_auto_redirect = true;
        config.is_async = true;

        httpClient = esp_http_client_init(&config);

        if (!httpClient) {
            transport.destroy();
            LOG_E(HTTP_TAG, "Failed to init HTTP client");
        }

        return httpClient != nullptr;
    }

    void cleanupHttpClient() {
        if (httpClient) {
            esp_http_client_cleanup(httpClient);
            httpClient = nullptr;
        }
        transport.destroy();
    }

    // Headers persist on the reused handle. Delete by name: delete_all would drop Host/User-Agent.
    void deleteRequestHeaders(const HttpRequest& request) {
        for (const std::pair<std::string, std::string>& header : request.requestHeaders) {
            esp_http_client_delete_header(httpClient, header.first.c_str());
        }
    }

    static void logHttpErrorBody(const std::string& body) {
        constexpr size_t MAX_TEXT_LOG = 120;
        if (body.empty()) {
            LOG_W(HTTP_TAG, "HTTP error response body empty");
            return;
        }
        if (body.size() <= MAX_TEXT_LOG) {
            LOG_W(HTTP_TAG, "HTTP error response (%zu bytes): %s", body.size(), body.c_str());
        } else {
            LOG_W(HTTP_TAG, "HTTP error response (%zu bytes, first %zu): %.120s", body.size(),
                  MAX_TEXT_LOG, body.c_str());
        }
    }

    // Only an https:// address reaches here (queueRequest), so no scheme is added.
    std::string buildRequestUrl(const HttpRequest& request) const {
        std::string fullUrl = wifiConfig->baseUrl;

        if (!fullUrl.empty() && !request.path.empty()) {
            if (fullUrl.back() == '/' && request.path.front() == '/') {
                fullUrl += request.path.substr(1);
            } else if (fullUrl.back() != '/' && request.path.front() != '/') {
                fullUrl += "/" + request.path;
            } else {
                fullUrl += request.path;
            }
        }
        return fullUrl;
    }

    void processQueuedRequests() {
        if (httpQueue.empty() || httpQueue.front().inProgress) {
            return;
        }
        const unsigned long now = SimpleTimer::getPlatformClock()->milliseconds();
        // Signed difference, so the comparison survives the clock wrapping.
        if (retryAt != 0 && static_cast<long>(now - retryAt) < 0) {
            return;
        }
        // A request with an independent clock authority must not fall back to desk UTC.
        if (!httpQueue.front().requiresAuthenticatedUtc) {
            switch (clockGate.check()) {
                case TlsClockGate::Decision::HOLD: return;
                case TlsClockGate::Decision::GIVE_UP:
                    LOG_E(HTTP_TAG, "No usable local UTC for HTTPS");
                    completeFront(false, {WirelessError::TIMEOUT, "Clock not set"});
                    return;
                case TlsClockGate::Decision::SEND: break;
            }
        }
        initiateHttpRequest(httpQueue.front());
    }

    void initiateHttpRequest(HttpRequest& request) {
        const std::string fullUrl = buildRequestUrl(request);

        if (!isStationConnected()) {
            completeFront(false, {WirelessError::WIFI_NOT_CONNECTED, "WiFi lost"});
            return;
        }

        if (!httpClient && !initializeHttpClient()) {
            completeFront(false, {WirelessError::CONNECTION_FAILED, "HTTP init failed"});
            return;
        }

        request.responseData = "";
        request.inProgress = true;
        request.lastAttemptTime = SimpleTimer::getPlatformClock()->milliseconds();
        currentRequest = &request;
        writeAuthorization.begin(request);

        esp_http_client_set_url(httpClient, fullUrl.c_str());

        if (request.method == "POST") {
            esp_http_client_set_method(httpClient, HTTP_METHOD_POST);
        } else if (request.method == "PUT") {
            esp_http_client_set_method(httpClient, HTTP_METHOD_PUT);
        } else {
            esp_http_client_set_method(httpClient, HTTP_METHOD_GET);
        }

        for (const std::pair<std::string, std::string>& header : request.requestHeaders) {
            esp_http_client_set_header(httpClient, header.first.c_str(), header.second.c_str());
        }

        if (request.method == "POST" || request.method == "PUT") {
            esp_http_client_set_header(httpClient, "Content-Type", request.contentType.c_str());
            esp_http_client_set_post_field(httpClient, request.payload.c_str(), request.payload.length());
        } else {
            // The client keeps the post field across requests: without this a GET
            // after a POST sends the old body, whose buffer was freed with that
            // request. A null field also clears Content-Type.
            esp_http_client_set_post_field(httpClient, nullptr, 0);
        }

        LOG_D(HTTP_TAG, "Starting %s %s", request.method.c_str(),
              request.getLoggablePath().c_str());
        // The first perform() runs in checkOngoingRequests() on the same exec() tick.
    }

    // Keep SDK continuations only while their transport stays open.
    void pumpHttpTransfer() {
        if (!httpQueue.front().isDispatchAuthorized()) {
            resetHttpClient();
            completeFront(false, {WirelessError::TIMEOUT, "Request authorization expired"});
            return;
        }
        transport.beginPump();
        errno = 0;
        esp_err_t err = esp_http_client_perform(httpClient);
        if (writeAuthorization.didRefuse()) {
            resetHttpClient();
            completeFront(false, {WirelessError::TIMEOUT, "Request authorization expired"});
            return;
        }
        if (err == ESP_ERR_HTTP_EAGAIN) {
            if (transport.canContinuePump()) return;
            // The SDK closes on a nonpositive request-header write before it
            // translates EAGAIN. Only the driver's bounded retry may reconnect.
            err = ESP_ERR_HTTP_WRITE_DATA;
        }
        HttpRequest& request = httpQueue.front();
        if (err != ESP_OK) {
            // esp-tls records the certificate verification flags of a refused
            // handshake (CA, host name or dates); they go with the handle.
            const int tlsFlags = transport.getCertificateFlags();
            if (tlsFlags != 0) {
                LOG_E(HTTP_TAG, "Server certificate not verified (flags 0x%x, %s)", tlsFlags,
                      request.getLoggablePath().c_str());
                resetHttpClient();
                // No retry: the same server presents the same certificate.
                completeFront(
                false, {WirelessError::SERVER_NOT_TRUSTED, "Server certificate not verified"});
                return;
            }
            LOG_E(HTTP_TAG, "Request failed: %s (%s)", esp_err_to_name(err),
                  request.getLoggablePath().c_str());
            resetHttpClient();
            endAttempt({WirelessError::CONNECTION_FAILED, esp_err_to_name(err)});
            return;
        }
        deleteRequestHeaders(request);

        const int statusCode = esp_http_client_get_status_code(httpClient);
        const std::optional<WirelessErrorInfo> failure = httpStatusFailure(statusCode);
        if (!failure) {
            completeFront(true, {});
            return;
        }
        LOG_E(HTTP_TAG, "HTTP %d for: %s", statusCode, request.getLoggablePath().c_str());
        if (!request.hasPrivatePath()) logHttpErrorBody(request.responseData);
        completeFront(false, *failure);
    }

    void checkOngoingRequests() {
        if (httpQueue.empty() || !httpQueue.front().inProgress) {
            return;
        }

        const HttpRequest& request = httpQueue.front();
        const unsigned long elapsedTime =
            SimpleTimer::getPlatformClock()->milliseconds() - request.lastAttemptTime;
        if (elapsedTime > REQUEST_TIMEOUT_MS) {
            LOG_E(HTTP_TAG, "Timeout: %s", request.getLoggablePath().c_str());
            resetHttpClient();
            endAttempt({WirelessError::TIMEOUT, "Request timed out"});
            return;
        }

        pumpHttpTransfer();
    }

    void resetHttpClient() {
        cleanupHttpClient();
        initializeHttpClient();
    }

    void endAttempt(const WirelessErrorInfo& error) {
        HttpRequest& request = httpQueue.front();
        request.inProgress = false;
        currentRequest = nullptr;
        if (request.retryCount < MAX_RETRIES) {
            request.retryCount++;
            retryAt = SimpleTimer::getPlatformClock()->milliseconds() + (1UL << request.retryCount) * 1000;
            LOG_W(HTTP_TAG, "Retrying %s (attempt %d)", request.getLoggablePath().c_str(),
                  request.retryCount + 1);
            return;
        }
        completeFront(false, error);
    }

    // Pops the front request before calling back, so a callback may queue the
    // next request and the queue is never touched again for this one.
    void completeFront(bool success, const WirelessErrorInfo& error) {
        writeAuthorization.clear();
        HttpRequest done = std::move(httpQueue.front());
        httpQueue.pop();
        currentRequest = nullptr;
        retryAt = 0;
        if (success) {
            if (done.onSuccess) {
                done.onSuccess(done.responseData);
            }
        } else if (done.onError) {
            done.onError(error);
        }
    }

    void handleHttpData(HttpRequest* request, void* data, int dataLen) {
        if (dataLen > 0) {
            request->responseData.append(reinterpret_cast<char*>(data), dataLen);
        }
    }

    static constexpr unsigned long REQUEST_TIMEOUT_MS = 15000;

    // Configuration
    WifiConfig* wifiConfig = nullptr;
    uint8_t macAddress_[6];

    // WiFi connection state
    bool wifiConnected = false;
    bool httpClientInitialized = false;
    bool wifiGivenUp = false;
    SimpleTimer connectionAttemptTimer;

    // HTTP client state
    uint8_t channel = 0;
    std::queue<HttpRequest> httpQueue;
    esp_http_client_handle_t httpClient = nullptr;
    HttpRequest* currentRequest = nullptr;
    HttpWriteAuthorization writeAuthorization;
    AuthorizedHttpsTransport transport{writeAuthorization};
    HttpClientState httpClientState = HttpClientState::DISCONNECTED;
    // When the front request may be attempted again after a failure; 0 = now.
    unsigned long retryAt = 0;
    TlsClockGate clockGate;
    bool clockSyncStarted = false;
    // The NTP server SNTP was started with; lwIP points into it.
    std::string sntpServer;
};

// Defined after the class: collects the response body; outcomes are decided
// from perform()'s return in exec().
inline esp_err_t esp32_http_event_handler(esp_http_client_event_t* evt) {
    auto* client = static_cast<Esp32S3HttpClient*>(evt->user_data);
    if (evt->event_id == HTTP_EVENT_ON_DATA && client->currentRequest != nullptr) {
        client->handleHttpData(client->currentRequest, evt->data, evt->data_len);
    }
    return ESP_OK;
}
