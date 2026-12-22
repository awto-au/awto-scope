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

target_include_directories(app PRIVATE src)
# lv_conf includes aw_lv_font.h (default font), so the LVGL module needs this path too
zephyr_include_directories(src/fonts)

target_sources(app PRIVATE
    src/main.c
    src/scope_acq.c
    src/scope_acq_conv.c
    src/scope_acq_sync.c
    src/scope_acq_hw.c
    src/scope_acq_plan.c
    src/scope_acq_stream.c
    src/scope_acq_capture.c
    src/scope_acq_roll.c
    src/scope_acq_shell.c
    src/meter.c
    src/scope_arena.c
    src/cal_run.c
    src/cal_stage.c
    src/cal_verify.c
    src/cal_text.c
    src/cal_shell.c
    src/scope_cfg.c
    src/scope_view.c
    src/scope_autoset.c
    src/scope_store.c
    src/screens/screen_placeholder.c
    src/screens/screen_splash.c
    src/screens/screen_home.c
    src/screens/awto_wordmark.c
    src/screens/screen_waveform.c
    src/screens/screen_common.c
    src/screens/screen_trace.c
    src/screens/waveform_meas.c
    src/screens/combined_band.c
    src/screens/scope_menus.c
    src/screens/scope_menus_meas.c
    src/screens/scope_menus_store.c
    src/screens/screen_dmm.c
    src/screens/font_dmm_pos.c
    src/screens/font_dmm_neg.c
    src/screens/font_dmm_band.c
    src/screens/screen_combined.c
    src/screens/grid_cell.c
    src/screens/screen_awg.c
    src/screens/screen_menu.c
    src/screens/screen_auto.c
    src/screens/screen_auto_apply.c
    src/auto_presets.c
    src/screens/screen_cal.c
    src/screens/ui_overlay.c
    src/remote/scpi_port.c
    src/remote/scpi_feed.c
    src/remote/scpi_cmds.c
    src/remote/scpi_wave_ring.c
    src/remote/scpi_scope.c
    src/remote/scpi_dmm.c
    src/remote/scpi_awg.c
    src/remote/scpi_misc.c
    src/remote/scpi_sys.c
    src/remote/scpi_curs.c
)
target_sources(app PRIVATE src/fonts/aw_s12.c src/fonts/aw_b16.c src/fonts/aw_u28.c)
target_sources_ifdef(CONFIG_AW2_DIAG_MODE app PRIVATE src/screens/screen_diag.c)
target_sources(app PRIVATE src/remote/scpi_img.c)
if(CONFIG_AW2_DIAG_MODE OR CONFIG_AW2_CAN_MODE)
  target_sources(app PRIVATE src/img_open.c)
endif()
target_sources_ifdef(CONFIG_AW2_CAN_MODE app PRIVATE src/can_mode.c src/can_health.c src/remote/scpi_can.c src/screens/screen_can.c)
target_sources_ifdef(CONFIG_AW2_CAN_TEST app PRIVATE src/can_shell.c)
target_sources_ifdef(CONFIG_AW2_USB_HANTEK app PRIVATE src/remote/hantek_proto.c src/remote/hantek_scope.c)
target_sources_ifdef(CONFIG_AW2_KEY_TEST app PRIVATE src/screens/screen_boot.c src/screens/screen_diagpage.c)
target_sources_ifdef(CONFIG_AW2_FONT_565 app PRIVATE src/screens/screen_fonts.c src/fonts/aw_rfont.c
    src/fonts/aw_fonts_gen.c src/fonts/aw_u28_565.c src/fonts/aw_b16_565.c)

# Firmware id: aw2_version.h is rewritten on every build (not at configure), so *IDN? follows commits.
set(AW2_VERSION_H ${CMAKE_CURRENT_BINARY_DIR}/aw2_version.h)
add_custom_target(aw2_version ALL
    COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_CURRENT_SOURCE_DIR} -DOUT=${AW2_VERSION_H}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/gen_version.cmake
    BYPRODUCTS ${AW2_VERSION_H}
    COMMENT "aw2_version.h")
add_dependencies(app aw2_version)
target_include_directories(app PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_sources(app PRIVATE src/fw_version.c)

# SCPI parser, vendored (third_party/scpi-parser/README.md). USE_FULL_ERROR_LIST: SYST:ERR? text.
set(SCPI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/scpi-parser/libscpi)
file(GLOB SCPI_SRCS ${SCPI_DIR}/src/*.c)
target_sources(app PRIVATE ${SCPI_SRCS})
target_include_directories(app PRIVATE ${SCPI_DIR}/inc)
# SCPI_FLOAT_TO_STR: reals are float and print through a2k_fmt_g (scpi_port.c); no double code or printf %g.
target_compile_definitions(app PRIVATE USE_FULL_ERROR_LIST=0 USE_USER_ERROR_LIST=1 SCPI_FLOAT_TO_STR=a2k_scpi_real_to_str)
target_compile_options(app PRIVATE -include ${CMAKE_CURRENT_SOURCE_DIR}/src/remote/a2k_scpi_errors.h)

# zcheck (UBSan trap): instrument our own code only; LVGL is third party and carried ~64 KB of checks. flash-audit.md
if(CONFIG_UBSAN AND TARGET modules__lvgl)
  get_target_property(_lv_srcs modules__lvgl SOURCES)
  set_source_files_properties(${_lv_srcs} TARGET_DIRECTORY modules__lvgl PROPERTIES COMPILE_FLAGS "-fno-sanitize=undefined")
endif()
