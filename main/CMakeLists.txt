idf_component_register(
    SRCS main.cpp sleep_manager.c meshcore_manager.c mc_s5_core_test.c mc_s6_sd_test.c mc_s6_stage6_test.c meshcore_storage.c mc_diag.c mc_sd_backup.c mc_store_filefmt.c mc_selftest.c mc_client_selftest.c mc_ui_selftest.cpp mc_s4_store_test.c
         meshcore/mc_client_os.c meshcore/mc_client_core.c meshcore/mc_client.c
         meshcore/mc_store_fs.c meshcore/mc_store_chat_v2.c
         meshcore/mc_protocol.c meshcore/mc_core_logic.c meshcore/mc_lp_gateway.c meshcore/mc_crypto_esp.c
         meshcore/mc_repository.c meshcore/mc_core_service.c meshcore/mc_client_service.c meshcore/mc_client_backend_select.c
         meshcore/mc_sd_power.c meshcore/mc_sleep_coordinator.c
         fonts/lv_font_montserrat_cyrillic_10.c
         fonts/lv_font_montserrat_cyrillic_12.c
         fonts/lv_font_montserrat_cyrillic_14.c
         fonts/lv_font_montserrat_cyrillic_16.c
         fonts/lv_font_montserrat_cyrillic_18.c
         fonts/lv_font_montserrat_cyrillic_20.c
         fonts/lv_font_montserrat_cyrillic_22.c
         fonts/lv_font_montserrat_cyrillic_24.c
         fonts/lv_font_montserrat_cyrillic_28.c
         fonts/lv_font_montserrat_cyrillic_32.c
         fonts/lv_font_montserrat_cyrillic_40.c
         fonts/lv_font_montserrat_cyrillic_48.c
            fonts/lv_font_fa_regular_star_14.c
            fonts/lv_font_fa_solid_star_14.c
    INCLUDE_DIRS . include meshcore )

# ---------------------------------------------------------------------------
# LP-core (ULP RISC-V): MeshCore LoRa receiver + sleep button
# ---------------------------------------------------------------------------
set(ulp_app_name ulp_meshcore)
set(ulp_riscv_sources
    "${CMAKE_CURRENT_LIST_DIR}/lp_core/lp_core_meshcore.c"
    "${CMAKE_CURRENT_LIST_DIR}/lp_core/lp_core_sx1262.c"
    "${CMAKE_CURRENT_LIST_DIR}/lp_core/lp_core_fram.c"
    "${CMAKE_CURRENT_LIST_DIR}/lp_core/lp_core_acl.c"
    "${CMAKE_CURRENT_LIST_DIR}/lp_core/lp_uart_debug.c"
    "${CMAKE_CURRENT_LIST_DIR}/lp_core/axp202_driver.c"
    "${CMAKE_CURRENT_LIST_DIR}/lp_core/ds3231m_driver.c"
    "${CMAKE_CURRENT_LIST_DIR}/lp_core/lp_crypto.c"
    "${CMAKE_CURRENT_LIST_DIR}/mc_ring_proto.c")
set(ulp_exp_dep_srcs  "${CMAKE_CURRENT_LIST_DIR}/meshcore_manager.c")
ulp_embed_binary(${ulp_app_name} "${ulp_riscv_sources}" "${ulp_exp_dep_srcs}")

# Пост-билд проверка памяти/стека LP (без HP ELF на этапе линковки main; HP ELF сверяется в скриптах после build)
idf_build_get_property(mc_python PYTHON)
add_custom_command(TARGET ${COMPONENT_LIB} POST_BUILD
    COMMAND ${mc_python} "${CMAKE_CURRENT_SOURCE_DIR}/../tools/check_lp_memory.py"
        --elf "${CMAKE_BINARY_DIR}/esp-idf/main/ulp_meshcore/ulp_meshcore.elf"
        --skip-hp-check
        --sdkconfig "${CMAKE_SOURCE_DIR}/sdkconfig"
    COMMENT "Checking LP memory and stack budget"
)

idf_component_get_property(LVGL_LIB lvgl__lvgl COMPONENT_LIB)
target_compile_options(
    ${LVGL_LIB} 
    PRIVATE 
        -DLV_LVGL_H_INCLUDE_SIMPLE
        -DLV_USE_DEMO_MUSIC
)

if(CONFIG_ESP_BROOKESIA_MEMORY_USE_CUSTOM)
    idf_build_get_property(build_components BUILD_COMPONENTS)
    foreach(COMPONENT ${build_components})
        if(COMPONENT MATCHES "esp-brookesia" OR COMPONENT MATCHES "espressif__esp-brookesia")
            set(TARGET_COMPONENT ${COMPONENT})
            break()
        endif()
    endforeach()

    if(TARGET_COMPONENT STREQUAL "")
        message(FATAL_ERROR "Component 'esp-brookesia' not found.")
    else()
        idf_component_get_property(ESP_BROOKESIA_LIB ${TARGET_COMPONENT} COMPONENT_LIB)
    endif()

    target_compile_options(
        ${ESP_BROOKESIA_LIB}
        PUBLIC
            "-DESP_BROOKESIA_MEMORY_CUSTOM_MALLOC(x)=heap_caps_aligned_alloc(1, x, MALLOC_CAP_SPIRAM)"  "-DESP_BROOKESIA_MEMORY_CUSTOM_FREE=free"
    )
endif()

if(CONFIG_LV_MEM_CUSTOM)
    target_compile_options(
        ${LVGL_LIB} 
        PRIVATE 
            "-DLV_MEM_CUSTOM_ALLOC(x)=heap_caps_malloc(x, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)"
    )
endif()

spiffs_create_partition_image(storage ../spiffs FLASH_IN_PROJECT)