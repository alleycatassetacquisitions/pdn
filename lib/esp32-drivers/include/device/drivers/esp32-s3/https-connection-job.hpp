#pragma once

#include <atomic>
#include <new>
#include <string>

#include <esp_crt_bundle.h>
#include <esp_tls.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

/** Keeps blocking DNS, TCP setup and TLS verification off the device loop. */
class HttpsConnectionJob {
public:
    /** Starts a worker with its own host name and no access to the HTTP request. */
    static HttpsConnectionJob* start(const char* host, int port, int timeout) {
        auto* job = new (std::nothrow) HttpsConnectionJob(host, port, timeout);
        if (job == nullptr) return nullptr;
        if (xTaskCreate(run, "https-connect", STACK_BYTES, job, tskIDLE_PRIORITY + 1, nullptr) !=
            pdPASS) {
            delete job;
            return nullptr;
        }
        return job;
    }

    /** Returns true once the caller may collect the verified connection or its error. */
    bool isFinished() const { return status.load() == Status::FINISHED; }

    /** Transfers the verified handle, or returns null and gives its TLS verification flags. */
    esp_tls_t* takeConnection(int& flags) {
        flags = certificateFlags;
        esp_tls_t* verified = connection;
        connection = nullptr;
        return verified;
    }

    /** Discards this attempt without waiting for a blocked DNS or TLS call. */
    void cancel() {
        Status expected = Status::RUNNING;
        if (!status.compare_exchange_strong(expected, Status::CANCELLED) &&
            expected == Status::FINISHED) {
            discard();
        }
    }

    /** Drops the caller's ownership without waiting for any blocked worker. */
    void release() {
        if (owners.fetch_sub(1) == 1) delete this;
    }

private:
    static constexpr uint32_t STACK_BYTES = 10240;
    enum class Status : uint8_t { RUNNING, CANCELLED, FINISHED };

    HttpsConnectionJob(const char* host, int port, int timeout)
        : host(host)
        , port(port)
        , timeout(timeout) {}

    ~HttpsConnectionJob() { discard(); }

    void discard() {
        if (connection != nullptr) esp_tls_conn_destroy(connection);
        connection = nullptr;
    }

    static void run(void* argument) {
        HttpsConnectionJob* job = static_cast<HttpsConnectionJob*>(argument);
        job->connect();
        Status expected = Status::RUNNING;
        if (!job->status.compare_exchange_strong(expected, Status::FINISHED)) {
            job->discard();
            job->status.store(Status::FINISHED);
        }
        job->release();
        vTaskDelete(nullptr);
    }

    void connect() {
        esp_tls_t* tls = esp_tls_init();
        if (tls == nullptr) return;
        esp_tls_cfg_t config{};
        config.timeout_ms = timeout;
        config.crt_bundle_attach = esp_crt_bundle_attach;
        if (esp_tls_conn_new_sync(host.c_str(), host.size(), port, &config, tls) == 1) {
            connection = tls;
            return;
        }
        esp_tls_error_handle_t error = nullptr;
        if (esp_tls_get_error_handle(tls, &error) == ESP_OK) {
            esp_tls_get_and_clear_last_error(error, nullptr, &certificateFlags);
        }
        esp_tls_conn_destroy(tls);
    }

    const std::string host;
    const int port;
    const int timeout;
    esp_tls_t* connection = nullptr;
    int certificateFlags = 0;
    std::atomic<unsigned> owners{2};
    std::atomic<Status> status{Status::RUNNING};
};
