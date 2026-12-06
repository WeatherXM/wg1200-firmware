# WG1200 virtual LCD firmware for Espressif QEMU. QEMU-ONLY - see README.md.
#
# Compiles the production UI sources of ../main unmodified (by path) together
# with the vendored ../components/lvgl, a QEMU board shim and a mock data feeder.
cmake_minimum_required(VERSION 3.16)

get_filename_component(WXM_FW_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

# Only the vendored LVGL is pulled in as a component. bsp / lora / wifi-manager
# and every other hardware component of the real firmware are deliberately NOT
# part of this build (list(APPEND) keeps the dirs PlatformIO passes in).
list(APPEND EXTRA_COMPONENT_DIRS "${WXM_FW_ROOT}/components/lvgl")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# Build main + what it requires, not every IDF component (no Wi-Fi/BT/...).
idf_build_set_property(MINIMAL_BUILD ON)
project(wg1200_qemu_ui)
