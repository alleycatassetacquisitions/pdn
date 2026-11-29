#pragma once

#include <gtest/gtest.h>
#include <string>

#include "wireless/http-url.hpp"
#include "wireless/wireless-types.hpp"

inline void httpUrlJoinsWithExactlyOneSlash() {
    EXPECT_EQ(joinHttpUrl("http://host:8000", "/v1/session"), "http://host:8000/v1/session");
    EXPECT_EQ(joinHttpUrl("http://host:8000/", "/v1/session"), "http://host:8000/v1/session");
    EXPECT_EQ(joinHttpUrl("http://host:8000/", "v1/session"), "http://host:8000/v1/session");
    EXPECT_EQ(joinHttpUrl("http://host:8000", "v1/session"), "http://host:8000/v1/session");
}

inline void httpUrlKeepsBasePathPrefix() {
    EXPECT_EQ(joinHttpUrl("https://api.example.com/api/v1", "/device/players"),
              "https://api.example.com/api/v1/device/players");
}

inline void httpUrlAddsSchemeOnlyWhenMissing() {
    EXPECT_EQ(joinHttpUrl("10.0.0.5:8730", "/health"), "http://10.0.0.5:8730/health");
    EXPECT_EQ(joinHttpUrl("https://secure.example.com", "/health"), "https://secure.example.com/health");
}

inline void httpUrlEmptyPathLeavesBase() {
    EXPECT_EQ(joinHttpUrl("http://host", ""), "http://host");
}

inline void httpRequestDefaultsToConfiguredServer() {
    HttpRequest request("/health", "GET", "", "", nullptr, nullptr);
    EXPECT_TRUE(request.baseUrl.empty());
}
