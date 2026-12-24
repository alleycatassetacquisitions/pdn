cmake_minimum_required(VERSION 3.16.0)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# The PDN application name is the signed marker for the custody storage ABI.
# PDN_DEVICE still selects source files independently of this name.
if(NOT DEFINED PDN_DEVICE)
    message(FATAL_ERROR
        "PDN_DEVICE is not set. Add -DPDN_DEVICE=pdn, fdn or rdn to "
        "board_build.cmake_extra_args for this environment.")
endif()

# u8g2 only enables its user pointer for unix and ARM-Linux builds, so on
# ESP-IDF the field is absent and a HAL has to reach its context some other
# way. Set globally rather than per-component on purpose: the field changes
# u8x8_t's layout, so u8g2's own sources and ours must agree or the offsets
# diverge silently.
idf_build_set_property(COMPILE_OPTIONS "-DU8X8_WITH_USER_PTR" APPEND)

if(PDN_DEVICE STREQUAL "pdn")
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.defaults.pdn")
    project(pdn-custody-v3p)
elseif(PDN_DEVICE STREQUAL "rdn")
    set(SDKCONFIG_DEFAULTS "sdkconfig.defaults;sdkconfig.defaults.rdn")
    project(rdn)
else()
    project(${PDN_DEVICE})
endif()
