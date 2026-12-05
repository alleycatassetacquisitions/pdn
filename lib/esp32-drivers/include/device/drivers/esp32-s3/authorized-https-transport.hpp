#pragma once

#include <cerrno>
#include <cstring>

#include <esp_crt_bundle.h>
#include <esp_tls.h>
#include <esp_transport.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>

#include "wireless/http-write-authorization.hpp"

/** ESP-IDF HTTP transport using verified ESP-TLS and a nonblocking application BIO. */
class AuthorizedHttpsTransport {
public:
    /** Borrows the authorization bound to the HTTP queue's current request. */
    explicit AuthorizedHttpsTransport(HttpWriteAuthorization& authorization)
        : authorization(authorization) {}

    /** Destroys the caller-owned custom transport after the HTTP handle. */
    ~AuthorizedHttpsTransport() { destroy(); }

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

    /** Begins one SDK pump, whose close callback can invalidate an EAGAIN result. */
    void beginPump() { closedDuringPump = false; }

    /** False if ESP-IDF closed the connection while reporting backpressure. */
    bool canContinuePump() const { return !closedDuringPump; }

private:
    static AuthorizedHttpsTransport& owner(esp_transport_handle_t handle) {
        return *static_cast<AuthorizedHttpsTransport*>(esp_transport_get_context_data(handle));
    }

    int connect(const char* host, int port, int timeout) {
        if (tls == nullptr) {
            tls = esp_tls_init();
            if (tls == nullptr) return -1;
            config = {};
            config.non_block = true;
            config.timeout_ms = timeout;
            config.crt_bundle_attach = esp_crt_bundle_attach;
            certificateFlags = 0;
        }
        const int result = esp_tls_conn_new_async(host, std::strlen(host), port, &config, tls);
        if (result < 0) {
            esp_tls_error_handle_t error = nullptr;
            if (esp_tls_get_error_handle(tls, &error) == ESP_OK) {
                esp_tls_get_and_clear_last_error(error, nullptr, &certificateFlags);
            }
            close();
        } else if (result == 1) {
            if (esp_tls_get_conn_sockfd(tls, &socket.fd) != ESP_OK) {
                close();
                return -1;
            }
            mbedtls_ssl_context* ssl =
            static_cast<mbedtls_ssl_context*>(esp_tls_get_ssl_context(tls));
            // ESP-TLS completed the CA, hostname and date checks with its normal BIO.
            // No application traffic can be written until this guarded BIO is installed.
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
                return mbedtls_net_recv(&self.socket, bytes, length);
            },
            nullptr);
        }
        return result;
    }

    int read(char* bytes, int length) {
        const int result = esp_tls_conn_read(tls, bytes, length);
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
    }

    HttpWriteAuthorization& authorization;
    esp_transport_handle_t handle = nullptr;
    esp_tls_t* tls = nullptr;
    esp_tls_cfg_t config{};
    mbedtls_net_context socket{-1};
    int certificateFlags = 0;
    bool closedDuringPump = false;
};
