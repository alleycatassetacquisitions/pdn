#pragma once

enum class DeviceType {
    UNKNOWN = 0,
    PDN = 1,
    FDN = 2,
    RDN = 3,
    // A registration station. Only HELLO frames on its cable carry this.
    LDN = 4,
};