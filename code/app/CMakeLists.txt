cmake_minimum_required(VERSION 3.20.0)

# Out-of-tree board: hantek_2d82 lives in ./boards/hantek_2d82/. BOARD_ROOT = app dir
# so Zephyr finds boards/<name>/board.yml here.
list(APPEND BOARD_ROOT ${CMAKE_CURRENT_SOURCE_DIR})

# Out-of-tree snippet: mcuboot-hantek_2d82 (Option C flash layout) lives in
# ./snippets/. SNIPPET_ROOT = app dir so Zephyr/sysbuild finds it without
# needing to be added to any west manifest. See
# snippets/mcuboot-hantek_2d82/snippet.yml and docs/hantek/flash-layout.md.
list(APPEND SNIPPET_ROOT ${CMAKE_CURRENT_SOURCE_DIR})

list(APPEND EXTRA_ZEPHYR_MODULES ${CMAKE_CURRENT_SOURCE_DIR}/../a2k_board)
list(APPEND EXTRA_ZEPHYR_MODULES ${CMAKE_CURRENT_SOURCE_DIR}/../lib)
# awto_board excluded: contains ESP32-specific headers (soc/rtc_cntl_reg.h) that break STM32 build.
# lib/ is a Zephyr module (lib/zephyr/module.yml) — builds pure C + STM32 + Zephyr glue in one pass.

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(a2k_app VERSION 0.1 LANGUAGES C)

# uart_stm32 override: drivers/uart_stm32/ is the in-tree driver + a reload-first RX DMA fix (awto-2000#250).
# Copied from zephyr v4.4.0-18653-g02a337c21da (blob a4311ac831b); diff = uart_stm32_dma_rx_cb/replace_buffer only.
get_target_property(_serial_srcs drivers__serial SOURCES)
list(FILTER _serial_srcs EXCLUDE REGEX "uart_stm32\\.c$")
set_property(TARGET drivers__serial PROPERTY SOURCES ${_serial_srcs})
target_sources_ifdef(CONFIG_UART_STM32 app PRIVATE drivers/uart_stm32/uart_stm32.c)

target_include_directories(app PRIVATE src)

target_sources(app PRIVATE
    src/main.c
    src/scope_acq.c
    src/screens/screen_placeholder.c
    src/screens/screen_splash.c
    src/screens/screen_home.c
    src/screens/awto_logo.c
    src/screens/screen_waveform.c
    src/screens/screen_dmm.c
    src/screens/font_dmm_pos.c
    src/screens/font_dmm_neg.c
    src/screens/font_dmm_small.c
    src/screens/screen_awg.c
    src/screens/screen_menu.c
    src/screens/screen_cal.c
    src/remote/scpi_port.c
    src/remote/scpi_cmds.c
)
target_sources_ifdef(CONFIG_AW2_KEY_TEST app PRIVATE src/screens/screen_boot.c src/screens/screen_diagpage.c)

# SCPI parser, vendored (third_party/scpi-parser/README.md). USE_FULL_ERROR_LIST: SYST:ERR? text.
set(SCPI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/scpi-parser/libscpi)
file(GLOB SCPI_SRCS ${SCPI_DIR}/src/*.c)
target_sources(app PRIVATE ${SCPI_SRCS})
target_include_directories(app PRIVATE ${SCPI_DIR}/inc)
# USE_CUSTOM_DTOSTRE: the library formats floats itself; picolibc printf here has no %g.
target_compile_definitions(app PRIVATE USE_FULL_ERROR_LIST=1 USE_CUSTOM_DTOSTRE=1)
