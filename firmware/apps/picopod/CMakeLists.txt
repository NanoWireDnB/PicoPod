# Product firmware (Phase 3): iPod emulation over USB, audio from Bluetooth A2DP. No WLAN.
set(SRC ${PROJECT_SOURCE_DIR}/src)

add_executable(picopod
    main.c
    ${SRC}/board/board.c
    ${SRC}/bt/bt_audio.c
    ${SRC}/bt/bt_flash_bank.c
    ${SRC}/bt/bt_player.c
    ${SRC}/common/flash_io.c
    ${SRC}/common/xip_guard.c
    ${SRC}/config/config.c
    ${SRC}/iap/iap.c
    ${SRC}/iap/iap_link.c
    ${SRC}/log/flashlog.c
    ${SRC}/usb/usb_desc.c
    ${SRC}/usb/usb_dev.c
)

target_include_directories(picopod PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}       # btstack_config.h
    ${CMAKE_CURRENT_LIST_DIR}/../common   # tusb_config.h (shared with picopod_diag)
    ${SRC}
)

# Run from RAM so that flash writes (core 0) never stall core 1 / USB audio (src/common/flash_io.h).
pico_set_binary_type(picopod copy_to_ram)
# Keep the CYW43 WLAN/BT firmware blobs in flash (see cyw43_flashdata.h).
target_compile_options(picopod PRIVATE "SHELL:-include ${CMAKE_CURRENT_LIST_DIR}/../common/cyw43_flashdata.h")

target_link_libraries(picopod
    pico_stdlib
    pico_multicore
    pico_unique_id
    pico_rand
    pico_util
    hardware_flash
    hardware_watchdog
    tinyusb_device
    pico_cyw43_arch_poll
    pico_btstack_cyw43
    pico_btstack_classic
    pico_btstack_sbc_decoder
)

# Poll mode without lwIP: pico_cyw43_arch_poll leaves CYW43_LWIP at the driver default (1).
target_compile_definitions(picopod PRIVATE CYW43_LWIP=0)
# Stacks: each core owns one 4 KiB scratch bank (core 0 SCRATCH_Y, core 1 SCRATCH_X); core 1 needs more than
# 2 KiB (2.5 KiB measured, 2026-12-06). Stack guards (SDK: MSPLIM) stop a core at the end of its bank instead of
# letting it overwrite other memory; the watchdog then restarts the Pico.
target_compile_definitions(picopod PRIVATE PICO_STACK_SIZE=0x1000 PICO_CORE1_STACK_SIZE=0x1000 PICO_USE_STACK_GUARDS=1)

# Instrument TinyUSB: every DCD event passes usb_dev.c __wrap_dcd_event_handler first.
target_link_options(picopod PRIVATE -Wl,--wrap=dcd_event_handler)

pico_enable_stdio_usb(picopod 0)
pico_enable_stdio_uart(picopod 0)
fw_add_version(picopod)
pico_add_extra_outputs(picopod)

# The image must not reach into the log region (src/common/flash_layout.h).
add_custom_command(TARGET picopod POST_BUILD
    COMMAND ${CMAKE_COMMAND} -DBIN=$<TARGET_FILE_DIR:picopod>/picopod.bin -DMAX=2097152
            -P ${PROJECT_SOURCE_DIR}/cmake/check_size.cmake
    VERBATIM)
