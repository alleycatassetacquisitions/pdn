#pragma once

#include <functional>
#include <string>

#include "apps/data-pet/data-pet-config.hpp"
#include "data-pet/data-pet-codec.hpp"
#include "device/drivers/http-client-interface.hpp"
#include "utils/uuid-bytes.hpp"

/**
 * The FDN's calls to the DataPet server, in plain protobuf (data_pet.proto). States hand
 * it ids and get decoded structs back; they never see protobuf or HTTP.
 *
 * A non-2xx reply, a transport failure or a body that won't decode all arrive as a
 * failure. Game outcomes (not registered, event closed) arrive as a 200 SessionStatus.
 * Hatch and action are idempotent on request_id, so the driver's own retries are safe.
 */
class DataPetClient {
public:
    using SessionHandler = std::function<void(const DataPetWire::Session&)>;
    using OutcomeHandler = std::function<void(const DataPetWire::ActionOutcome&)>;
    using HealthHandler = std::function<void(const DataPetWire::Health&)>;
    using FailureHandler = std::function<void(const std::string& reason)>;

    explicit DataPetClient(const DataPetServerConfig& config);

    void attach(HttpClientInterface* http, const std::string& deviceId);

    /** POST /v1/session, on plug-in. */
    void startSession(const UUIDBytes& playerId, SessionHandler onSession, FailureHandler onFailure);
    /** POST /v1/hatch. */
    void hatch(const UUIDBytes& playerId, const UUIDBytes& requestId, OutcomeHandler onOutcome,
               FailureHandler onFailure);
    /** POST /v1/action; @p result is NONE except for TIMING_GAME actions. */
    void act(const UUIDBytes& playerId, const char* actionId, DataPetWire::Result result,
             const UUIDBytes& requestId, OutcomeHandler onOutcome, FailureHandler onFailure);
    /** GET /health (no auth). */
    void health(HealthHandler onHealth, FailureHandler onFailure);

    /** Drops the replies of every request sent so far; they still finish in the driver. */
    void cancelPending();

    /** True while a request sent since the last cancelPending() hasn't answered. */
    bool busy() const { return pending > 0; }

private:
    void send(const char* path, const char* method, std::string body,
              std::function<bool(const std::string&)> onBody, FailureHandler onFailure);

    DataPetServerConfig config;
    HttpClientInterface* http = nullptr;
    std::string deviceId;
    // Bumped by cancelPending(); a reply whose generation is stale is ignored. The client
    // lives as long as the app, so the driver's callbacks may hold `this`.
    unsigned generation = 0;
    int pending = 0;
};
