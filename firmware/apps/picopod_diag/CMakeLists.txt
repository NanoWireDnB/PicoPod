# Phase 1/2 firmware: iPod emulation, USB/iAP logger, simulator, WLAN diagnostics.
set(SRC ${PROJECT_SOURCE_DIR}/src)

add_executable(picopod_diag
    main.c
    ${SRC}/board/board.c
    ${SRC}/common/flash_io.c
    ${SRC}/common/xip_guard.c
    ${SRC}/config/config.c
    ${SRC}/diag/eventfmt.c
    ${SRC}/diag/wifi_diag.c
    ${SRC}/iap/iap.c
    ${SRC}/iap/iap_link.c
    ${SRC}/log/flashlog.c
    ${SRC}/sim/player.c
    ${SRC}/usb/usb_desc.c
    ${SRC}/usb/usb_dev.c
    ${PROJECT_SOURCE_DIR}/third_party/dhcpserver/dhcpserver.c
)

target_include_directories(picopod_diag PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}       # lwipopts.h
    ${CMAKE_CURRENT_LIST_DIR}/../common   # tusb_config.h (shared with picopod)
    ${SRC}
    ${PROJECT_SOURCE_DIR}/third_party/dhcpserver
)

target_compile_definitions(picopod_diag PRIVATE
    WIFI_AP_PASSWORD="${WIFI_AP_PASSWORD}"
    # Stacks: one 4 KiB scratch bank per core, stack guards (SDK: MSPLIM), see apps/picopod/CMakeLists.txt.
    PICO_STACK_SIZE=0x1000
    PICO_CORE1_STACK_SIZE=0x1000
    PICO_USE_STACK_GUARDS=1
)
pico_configure_ip4_address(picopod_diag PRIVATE CYW43_DEFAULT_IP_AP_ADDRESS 192.168.4.1)

# Run from RAM so that flash writes (core 0) never stall core 1 / USB audio (src/common/flash_io.h).
pico_set_binary_type(picopod_diag copy_to_ram)
# SHELL: keeps "-include <file>" together; CMake would otherwise de-duplicate the second -include.
target_compile_options(picopod_diag PRIVATE "SHELL:-include ${CMAKE_CURRENT_LIST_DIR}/../common/cyw43_flashdata.h")

target_link_libraries(picopod_diag
    pico_stdlib
    pico_multicore
    pico_unique_id
    pico_rand
    pico_util
    hardware_flash
    hardware_watchdog
    tinyusb_device
    pico_cyw43_arch_lwip_poll
)

# Instrument TinyUSB: every DCD event passes usb_dev.c __wrap_dcd_event_handler first.
target_link_options(picopod_diag PRIVATE -Wl,--wrap=dcd_event_handler)

pico_enable_stdio_usb(picopod_diag 0)
pico_enable_stdio_uart(picopod_diag 0)
fw_add_version(picopod_diag)
pico_add_extra_outputs(picopod_diag)

# The image must not reach into the log region (src/common/flash_layout.h).
add_custom_command(TARGET picopod_diag POST_BUILD
    COMMAND ${CMAKE_COMMAND} -DBIN=$<TARGET_FILE_DIR:picopod_diag>/picopod_diag.bin -DMAX=2097152
            -P ${PROJECT_SOURCE_DIR}/cmake/check_size.cmake
    VERBATIM)
