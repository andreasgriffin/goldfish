# RP2350 (Cortex-M33) build of the int8 networks: a test program that generates a picture and ink strips as
# hw8_selftest does, with the weights in flash, and prints the hashes of hw8_selftest and the time of each step over
# USB serial. Build only:
#   cmake -B build -G Ninja -DPICO_SDK_PATH=... -DHW8_WEIGHTS=/path/haller-2-int8.bin && ninja -C build
# (the weights blob is written by ../hw8_ref.py pack, then widen --group 2; the picture is generated on the board, as hw8_selftest does).
cmake_minimum_required(VERSION 3.13)
set(PICO_BOARD pico2 CACHE STRING "")
set(PICO_PLATFORM rp2350-arm-s CACHE STRING "")
include(${PICO_SDK_PATH}/external/pico_sdk_import.cmake)
project(hw8_board C CXX ASM)
pico_sdk_init()

if(NOT HW8_WEIGHTS)
  message(FATAL_ERROR "set HW8_WEIGHTS to the int8 weights blob")
endif()

add_executable(hw8_board main.c weights.S ../hw8.c)
target_include_directories(hw8_board PRIVATE ..)
set_source_files_properties(weights.S PROPERTIES COMPILE_DEFINITIONS "HW8_WEIGHTS_FILE=\"${HW8_WEIGHTS}\"")
set_property(SOURCE weights.S APPEND PROPERTY OBJECT_DEPENDS ${HW8_WEIGHTS})
# same bits on every target: no contraction of the float products of the output layers
target_compile_options(hw8_board PRIVATE -O2 -ffp-contract=off)
# hot kernels in SRAM (section .time_critical.*, copied at start by the SDK): no instruction fetch from flash in loops
target_compile_definitions(hw8_board PRIVATE HW8_GROUP=2 "HW8_HOT=__attribute__((section(\".time_critical.hw8\")))")
target_link_libraries(hw8_board pico_stdlib pico_multicore)
pico_enable_stdio_usb(hw8_board 1)
pico_enable_stdio_uart(hw8_board 0)
pico_add_extra_outputs(hw8_board)
