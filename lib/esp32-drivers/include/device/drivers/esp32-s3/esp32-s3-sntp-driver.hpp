#pragma once

#include <atomic>
#include <string>

#include <sys/time.h>

#include <esp_netif_sntp.h>
#include <esp_sntp.h>
#include <esp_timer.h>

#include "device/drivers/driver-interface.hpp"
#include "device/drivers/logger.hpp"

/**
 * The system clock, set by lwIP's SNTP client from one server. The client runs
 * in the network task and steps the clock on each answer; this driver only
 * starts it, points it at a server and notes when an answer came.
 *
 * There is one SNTP client in the system, so there is one of these.
 */
class Esp32S3SntpDriver : public TimeSyncDriverInterface {
public:
    /** How often the server is asked once it has answered. The stack retries sooner while it has
     * not. */
    static constexpr uint32_t SYNC_INTERVAL_MS = 64000;

    /** Nothing is started until a server is named. */
    explicit Esp32S3SntpDriver(const std::string& name)
        : TimeSyncDriverInterface(name) {}

    /** Stops the client. */
    ~Esp32S3SntpDriver() override { esp_netif_sntp_deinit(); }

    /** Nothing to bring up: the client starts with its first server. */
    int initialize() override { return 0; }
    /** No periodic work: the network task runs the client. */
    void exec() override {}

    bool setServer(const std::string& newServer) override {
        if (started && newServer == server) return true;
        // Harmless when the client was never started.
        esp_netif_sntp_deinit();
        started = false;
        server = newServer;
        if (server.empty()) return true;

        esp_sntp_config_t config = {};
        // Step the clock on every answer; nothing waits on a semaphore for it.
        config.smooth_sync = false;
        config.wait_for_sync = false;
        config.start = true;
        config.sync_cb = &Esp32S3SntpDriver::onSync;
        config.num_of_servers = 1;
        // Copied by the call below.
        config.servers[0] = server.c_str();
        sntp_set_sync_interval(SYNC_INTERVAL_MS);
        const esp_err_t status = esp_netif_sntp_init(&config);
        if (status != ESP_OK) {
            LOG_E(TAG, "SNTP did not start for %s: %s", server.c_str(), esp_err_to_name(status));
            return false;
        }
        started = true;
        LOG_I(TAG, "asking %s for the time", server.c_str());
        return true;
    }

    void syncNow() override {
        if (started) sntp_restart();
    }

    bool isSynced() override { return syncedAtUs.load() != 0; }

    uint32_t millisSinceSync() override {
        const int64_t at = syncedAtUs.load();
        return at != 0 ? static_cast<uint32_t>((esp_timer_get_time() - at) / 1000) : 0;
    }

    uint64_t utcMs() override {
        if (!isSynced()) return 0;
        timeval now = {};
        gettimeofday(&now, nullptr);
        return static_cast<uint64_t>(now.tv_sec) * 1000 + static_cast<uint64_t>(now.tv_usec) / 1000;
    }

private:
    static constexpr const char* TAG = "SNTP";

    // Called in the network task each time the server has set the clock.
    static void onSync(timeval*) {
        // Never 0, which reads as "no answer yet".
        const int64_t now = esp_timer_get_time();
        syncedAtUs.store(now != 0 ? now : 1);
    }

    // Microseconds since boot at the newest answer; 0 before the first.
    static inline std::atomic<int64_t> syncedAtUs{0};

    std::string server;
    bool started = false;
};
