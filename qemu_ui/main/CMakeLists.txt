# QEMU-only virtual LCD + Web Server Console firmware: the production UI + LVGL
# port + HTTP Web Server Console, a QEMU board & openeth shim, stubs for the
# non-UI/non-HTTP hardware/cloud symbols, and a mock weather "director".
# Production files under ../../main are compiled by path without QEMU mocks.
get_filename_component(WXM_FW_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(WXM_MAIN "${WXM_FW_ROOT}/main")
set(WXM_COMPONENTS "${WXM_FW_ROOT}/components")

# Production sources: every UI view, theme, component types, fonts and icons,
# LVGL display/input port, unit conversions, Open Edition runtime eFuse helper,
# WsFields, uPlot static assets, and the live HTTP Web Server Console.
file(GLOB_RECURSE wxm_ui_sources
    "${WXM_MAIN}/ui/*.cpp"
    "${WXM_MAIN}/ui/*.c"
)
set(wxm_production_sources
    ${wxm_ui_sources}
    "${WXM_MAIN}/lv_port.c"
    "${WXM_MAIN}/units.cpp"
    "${WXM_MAIN}/ws/ws_fields.cpp"
    "${WXM_MAIN}/ws/web_server.cpp"
    "${WXM_MAIN}/uPlot.iife.min.js.S"
    "${WXM_MAIN}/uPlot.min.css.S"
)
if(EXISTS "${WXM_MAIN}/open_edition.cpp")
    list(APPEND wxm_production_sources "${WXM_MAIN}/open_edition.cpp")
endif()

# Private mbedtls header directories for mbedtls v4.x low-level AES/MD APIs in web_server.cpp
set(mbedtls_priv_include
    "${IDF_PATH}/components/mbedtls/mbedtls/tf-psa-crypto/drivers/builtin/include"
    "${IDF_PATH}/components/mbedtls/mbedtls/tf-psa-crypto/include"
    "${IDF_PATH}/components/mbedtls/mbedtls/tf-psa-crypto/core"
)

idf_component_register(
    SRCS
        "qemu_main.cpp"
        "qemu_board.c"
        "qemu_net.cpp"
        "qemu_stubs.cpp"
        "qemu_director.cpp"
        "qemu_cli.cpp"
        ${wxm_production_sources}
    INCLUDE_DIRS
        "."
        # Production headers (so stub signatures cannot drift from the firmware).
        "${WXM_MAIN}/include"
        "${WXM_MAIN}"
        # Header-only use of hardware components that are NOT built here.
        "${WXM_COMPONENTS}/bsp/include"
        "${WXM_COMPONENTS}/bsp/src"
        "${WXM_COMPONENTS}/h3/include"
        "${WXM_COMPONENTS}/esp_secure_cert_mgr_2.2.0_patched/include"
        ${mbedtls_priv_include}
    PRIV_REQUIRES
        lvgl
        driver esp_driver_uart esp_driver_gpio esp_driver_spi esp_driver_i2c
        esp_lcd esp_timer esp_mm esp_psram heap
        nvs_flash mbedtls esp_security esp_event esp_system esp_rom soc hal
        efuse esp_eth esp_wifi esp_netif lwip esp_http_server app_update cjson mqtt
)

# lv_port.c (direct mode) calls esp_cache_msync() on the frame buffers. Under
# QEMU they live in the emulator's VRAM window, which is plain RAM with no cache
# behind it, so the call is intercepted for that address range only (see
# qemu_board.c). platformio.ini passes the same flag for PlatformIO's linker.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_cache_msync")
