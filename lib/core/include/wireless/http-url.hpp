#pragma once

#include <string>

/**
 * Joins a server base URL and a request path with exactly one '/' between them.
 * A base without an http:// or https:// scheme gets "http://" prepended.
 */
inline std::string joinHttpUrl(const std::string& baseUrl, const std::string& path) {
    std::string fullUrl = baseUrl;

    if (fullUrl.find("http://") == std::string::npos &&
        fullUrl.find("https://") == std::string::npos) {
        fullUrl = "http://" + fullUrl;
    }

    if (!path.empty()) {
        if (fullUrl.back() == '/' && path.front() == '/') {
            fullUrl += path.substr(1);
        } else if (fullUrl.back() != '/' && path.front() != '/') {
            fullUrl += "/" + path;
        } else {
            fullUrl += path;
        }
    }
    return fullUrl;
}
