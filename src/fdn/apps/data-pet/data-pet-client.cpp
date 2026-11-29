#include "apps/data-pet/data-pet-client.hpp"
#include "device/drivers/logger.hpp"
#include "wireless/wireless-types.hpp"

#include <utility>

#define TAG "DATA_PET_CLIENT"

namespace {
constexpr const char* PROTOBUF = "application/protobuf";
}

DataPetClient::DataPetClient(const DataPetServerConfig& config) : config(config) {}

void DataPetClient::attach(HttpClientInterface* http, const std::string& deviceId) {
    this->http = http;
    this->deviceId = deviceId;
}

void DataPetClient::cancelPending() {
    ++generation;
    pending = 0;
}

void DataPetClient::send(const char* path, const char* method, std::string body,
                         std::function<bool(const std::string&)> onBody, FailureHandler onFailure) {
    if (http == nullptr) {
        onFailure("no HTTP client");
        return;
    }
    const unsigned sentGeneration = generation;
    const std::string requestPath = path;
    ++pending;

    HttpRequest request(
        path, method, PROTOBUF, std::move(body),
        [this, sentGeneration, requestPath, onBody, onFailure](const std::string& response) {
            if (sentGeneration != generation) {
                return;
            }
            --pending;
            if (!onBody(response)) {
                LOG_W(TAG, "%s: reply did not decode (%u bytes)", requestPath.c_str(),
                      static_cast<unsigned>(response.size()));
                onFailure("bad reply");
            }
        },
        [this, sentGeneration, requestPath, onFailure](const WirelessErrorInfo& error) {
            if (sentGeneration != generation) {
                return;
            }
            --pending;
            LOG_W(TAG, "%s failed: %s", requestPath.c_str(), error.message.c_str());
            onFailure(error.message);
        });
    request.baseUrl = config.baseUrl;
    request.requestHeaders.push_back({"Accept", PROTOBUF});
    if (!config.deviceToken.empty()) {
        request.requestHeaders.push_back({"Authorization", "Bearer " + config.deviceToken});
    }

    if (!http->queueRequest(std::move(request))) {
        --pending;
        onFailure("HTTP queue full");
    }
}

void DataPetClient::startSession(const UUIDBytes& playerId, SessionHandler onSession,
                                 FailureHandler onFailure) {
    std::string body = DataPetWire::encodeSessionRequest(playerId, deviceId);
    if (body.empty()) {
        onFailure("could not encode session");
        return;
    }
    send("/v1/session", "POST", std::move(body),
         [onSession](const std::string& response) {
             DataPetWire::Session session;
             if (!DataPetWire::decodeSession(response, session)) {
                 return false;
             }
             onSession(session);
             return true;
         },
         std::move(onFailure));
}

void DataPetClient::hatch(const UUIDBytes& playerId, const UUIDBytes& requestId,
                          OutcomeHandler onOutcome, FailureHandler onFailure) {
    std::string body = DataPetWire::encodeHatchRequest(playerId, deviceId, requestId);
    if (body.empty()) {
        onFailure("could not encode hatch");
        return;
    }
    send("/v1/hatch", "POST", std::move(body),
         [onOutcome](const std::string& response) {
             DataPetWire::ActionOutcome outcome;
             if (!DataPetWire::decodeActionOutcome(response, outcome)) {
                 return false;
             }
             onOutcome(outcome);
             return true;
         },
         std::move(onFailure));
}

void DataPetClient::act(const UUIDBytes& playerId, const char* actionId, DataPetWire::Result result,
                        const UUIDBytes& requestId, OutcomeHandler onOutcome, FailureHandler onFailure) {
    std::string body = DataPetWire::encodeActionRequest(playerId, deviceId, actionId, result, requestId);
    if (body.empty()) {
        onFailure("could not encode action");
        return;
    }
    send("/v1/action", "POST", std::move(body),
         [onOutcome](const std::string& response) {
             DataPetWire::ActionOutcome outcome;
             if (!DataPetWire::decodeActionOutcome(response, outcome)) {
                 return false;
             }
             onOutcome(outcome);
             return true;
         },
         std::move(onFailure));
}

void DataPetClient::health(HealthHandler onHealth, FailureHandler onFailure) {
    send("/health", "GET", std::string(),
         [onHealth](const std::string& response) {
             DataPetWire::Health health;
             if (!DataPetWire::decodeHealth(response, health)) {
                 return false;
             }
             onHealth(health);
             return true;
         },
         std::move(onFailure));
}
