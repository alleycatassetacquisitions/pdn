#pragma once

#include <algorithm>
#include <cerrno>

#include <esp_tls.h>
#include <esp_transport.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>

#include "device/drivers/esp32-s3/https-connection-job.hpp"
#include "wireless/http-write-authorization.hpp"

/** ESP-IDF HTTP transport using verified ESP-TLS and a nonblocking application BIO. */
class AuthorizedHttpsTransport {
public:
    /** Borrows the authorization bound to the HTTP queue's current request. */
    explicit AuthorizedHttpsTransport(HttpWriteAuthorization& authorization)
        : authorization(authorization) {}

    /** Destroys the caller-owned custom transport after the HTTP handle. */
    ~AuthorizedHttpsTransport() {
        destroy();
        if (job != nullptr) job->release();
    }

    /** Builds the custom transport handle accepted by the SDK HTTP client. */
    esp_transport_handle_t initialize() {
        handle = esp_transport_init();
        if (handle == nullptr) return nullptr;
        esp_transport_set_context_data(handle, this);
        esp_transport_set_default_port(handle, 443);
        esp_transport_set_func(
        handle, nullptr,
        [](esp_transport_handle_t transport, char* bytes, int length, int) {
            return owner(transport).read(bytes, length);
        },
        [](esp_transport_handle_t transport, const char* bytes, int length, int) {
            return owner(transport).write(bytes, length);
        },
        [](esp_transport_handle_t transport) {
            AuthorizedHttpsTransport& self = owner(transport);
            self.closedDuringPump = true;
            self.close();
            return 0;
        },
        nullptr, nullptr, nullptr);
        // The general setter clears the async slot in ESP-IDF.
        esp_transport_set_async_connect_func(
        handle, [](esp_transport_handle_t transport, const char* host, int port, int timeout) {
            return owner(transport).connect(host, port, timeout);
        });
        return handle;
    }

    /** Closes even a handshake that failed before HTTP marked its state connected. */
    void destroy() {
        close();
        if (handle != nullptr) esp_transport_destroy(handle);
        handle = nullptr;
        certificateFlags = 0;
    }

    /** TLS verification flags captured before the transport is reset. */
    int getCertificateFlags() const { return certificateFlags; }

    /** Starts one SDK pump with bounded response reads, including the socket BIO. */
    void beginPump() {
        closedDuringPump = false;
        stopResponse = false;
        responseReadsLeft = RESPONSE_READS_PER_PUMP;
        socketReadsLeft = SOCKET_READS_PER_PUMP;
    }

    /** Stops further SDK reads in this pump after the body overflow callback. */
    void abortResponse() { stopResponse = true; }

    /** False if ESP-IDF closed the connection while reporting backpressure. */
    bool canContinuePump() const { return !closedDuringPump; }

private:
    static constexpr unsigned RESPONSE_READS_PER_PUMP = 2;
    static constexpr unsigned SOCKET_READS_PER_PUMP = 4;
    static constexpr int RESPONSE_READ_SIZE = 512;
    static constexpr size_t SOCKET_READ_SIZE = 1024;

    static AuthorizedHttpsTransport& owner(esp_transport_handle_t handle) {
        return *static_cast<AuthorizedHttpsTransport*>(esp_transport_get_context_data(handle));
    }

    int connect(const char* host, int port, int timeout) {
        if (job != nullptr && discardConnection) {
            // DNS cannot be interrupted. Do not start overlapping workers or
            // reuse a connection from a cancelled HTTP attempt.
            if (!job->isFinished()) return 0;
            job->release();
            job = nullptr;
        }
        if (job == nullptr) {
            certificateFlags = 0;
            discardConnection = false;
            job = HttpsConnectionJob::start(host, port, timeout);
            return job == nullptr ? -1 : 0;
        }
        if (!job->isFinished()) return 0;
        tls = job->takeConnection(certificateFlags);
        job->release();
        job = nullptr;
        if (tls == nullptr) return -1;
        if (esp_tls_get_conn_sockfd(tls, &socket.fd) != ESP_OK ||
            mbedtls_net_set_nonblock(&socket) != 0) {
            close();
            return -1;
        }
        mbedtls_ssl_context* ssl = static_cast<mbedtls_ssl_context*>(esp_tls_get_ssl_context(tls));
        // The worker finished normal certificate verification. Install the
        // main-loop authorization callback before allowing application writes.
        mbedtls_ssl_set_bio(
        ssl, this,
        [](void* context, const unsigned char* bytes, size_t length) {
            AuthorizedHttpsTransport& self = *static_cast<AuthorizedHttpsTransport*>(context);
            return self.authorization.write(
            [&]() { return mbedtls_net_send(&self.socket, bytes, length); },
            MBEDTLS_ERR_NET_SEND_FAILED);
        },
        [](void* context, unsigned char* bytes, size_t length) {
            AuthorizedHttpsTransport& self = *static_cast<AuthorizedHttpsTransport*>(context);
            if (self.socketReadsLeft == 0) return ESP_TLS_ERR_SSL_WANT_READ;
            --self.socketReadsLeft;
            return mbedtls_net_recv(&self.socket, bytes, std::min(length, SOCKET_READ_SIZE));
        },
        nullptr);
        return 1;
    }

    int read(char* bytes, int length) {
        if (stopResponse) {
            errno = 0;
            return -1;
        }
        if (responseReadsLeft == 0) {
            errno = EAGAIN;
            return ERR_TCP_TRANSPORT_CONNECTION_TIMEOUT;
        }
        --responseReadsLeft;
        const int result = esp_tls_conn_read(tls, bytes, std::min(length, RESPONSE_READ_SIZE));
        if (result == ESP_TLS_ERR_SSL_WANT_READ || result == ESP_TLS_ERR_SSL_WANT_WRITE ||
            result == ESP_TLS_ERR_SSL_TIMEOUT) {
            // HTTP checks the transport code for headers and errno for body continuations.
            errno = EAGAIN;
            return ERR_TCP_TRANSPORT_CONNECTION_TIMEOUT;
        }
        return result == 0 ? ERR_TCP_TRANSPORT_CONNECTION_CLOSED_BY_FIN : result;
    }

    int write(const char* bytes, int length) {
        const int result = esp_tls_conn_write(tls, bytes, length);
        if (result == ESP_TLS_ERR_SSL_WANT_WRITE || result == ESP_TLS_ERR_SSL_WANT_READ)
            errno = EAGAIN;
        return result;
    }

    void close() {
        if (tls != nullptr) esp_tls_conn_destroy(tls);
        tls = nullptr;
        socket.fd = -1;
        discardConnection = job != nullptr;
        if (discardConnection) job->cancel();
    }

    HttpWriteAuthorization& authorization;
    esp_transport_handle_t handle = nullptr;
    esp_tls_t* tls = nullptr;
    HttpsConnectionJob* job = nullptr;
    mbedtls_net_context socket{-1};
    int certificateFlags = 0;
    bool closedDuringPump = false;
    bool discardConnection = false;
    bool stopResponse = false;
    unsigned responseReadsLeft = 0;
    unsigned socketReadsLeft = 0;
};
