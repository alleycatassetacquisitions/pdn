#pragma once

#include "wireless/wireless-types.hpp"

/** Sends one application TLS record fragment only while its request still has authority. */
class HttpWriteAuthorization {
public:
    /** Binds the front request until its HTTP transfer ends. */
    void begin(const HttpRequest& next) {
        request = &next;
        refused = false;
    }

    /** Forgets the borrowed request before the queue releases it. */
    void clear() { request = nullptr; }

    /** Invokes the nonblocking socket writer only after the final authorization check. */
    template <typename Send> int write(Send&& send, int denied) {
        if (request == nullptr || !request->isDispatchAuthorized()) {
            refused = true;
            return denied;
        }
        return send();
    }

    /** Whether this transfer was stopped at the socket boundary. */
    bool didRefuse() const { return refused; }

private:
    const HttpRequest* request = nullptr;
    bool refused = false;
};
