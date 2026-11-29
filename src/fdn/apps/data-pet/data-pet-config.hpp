#pragma once

#include <string>

/** Where the DataPet server lives and how this FDN authenticates to it. */
struct DataPetServerConfig {
    std::string baseUrl;      // server root, e.g. http://10.0.0.20:8730
    std::string deviceToken;  // Bearer token for the /v1 device paths
};
