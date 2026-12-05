cmake_minimum_required(VERSION 3.13)

set(PICO_BOARD pico2_w CACHE STRING "Board type")
include(pico_sdk_import.cmake)

project(picopod C CXX ASM)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

pico_sdk_init()

# Firmware version: generated on every build (cmake/gen_version.cmake), force-included.
set(FW_VERSION_H ${CMAKE_BINARY_DIR}/generated/fw_version.h)
add_custom_target(fw_version ALL
    COMMAND ${CMAKE_COMMAND} -DSRC_DIR=${CMAKE_CURRENT_SOURCE_DIR} -DOUT=${FW_VERSION_H}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/gen_version.cmake
    BYPRODUCTS ${FW_VERSION_H})

# Adds the version header to a firmware target.
function(fw_add_version target)
    add_dependencies(${target} fw_version)
    target_compile_options(${target} PRIVATE -include ${FW_VERSION_H})
endfunction()

add_subdirectory(apps/hello)
add_subdirectory(apps/picopod)
# Diagnostic firmware with WLAN access point: needs the AP password at configure time
# (-DWIFI_AP_PASSWORD=..., scripts/build.ps1 provides it from a local file).
if(WIFI_AP_PASSWORD)
    add_subdirectory(apps/picopod_diag)
else()
    message(STATUS "WIFI_AP_PASSWORD not set: picopod_diag is not built")
endif()
