zephyr_library()
zephyr_library_sources_ifdef(CONFIG_MCUBOOT mcuboot_f1.c)

# IRQs off around each flash program/erase, both images (awto-2000#378)
zephyr_library_sources(flash_irqmask.c)
zephyr_ld_options(-Wl,--wrap=flash_stm32_write_range -Wl,--wrap=flash_stm32_block_erase_loop)
# LTO inlines the callee into flash_stm32.c and skips --wrap. Deferred: the flash driver
# directory is processed after the board directory.
function(_hantek_flash_nolto)
  if(TARGET drivers__flash)
    set_property(SOURCE ${ZEPHYR_BASE}/drivers/flash/flash_stm32.c
                 TARGET_DIRECTORY drivers__flash APPEND PROPERTY COMPILE_OPTIONS -fno-lto)
  endif()
endfunction()
cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL _hantek_flash_nolto)
