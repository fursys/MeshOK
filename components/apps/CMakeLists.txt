set(APPS_DIR ./)
file(GLOB_RECURSE APPS_C_SRCS ${APPS_DIR}/*.c)
file(GLOB_RECURSE APPS_CPP_SRCS ${APPS_DIR}/*.cpp)
list(APPEND APPS_CPP_SRCS ${APPS_DIR}/meshcore/PathWindow.cpp)
list(APPEND APPS_CPP_SRCS
    ${APPS_DIR}/meshcore/ContactSource.cpp
    ${APPS_DIR}/meshcore/ContactRenderer.cpp
    ${APPS_DIR}/meshcore/ChannelSource.cpp
    ${APPS_DIR}/meshcore/ChannelRenderer.cpp
    ${APPS_DIR}/meshcore/ChannelsListModule.cpp)

idf_component_register(
    SRCS ${APPS_C_SRCS} ${APPS_CPP_SRCS}
    INCLUDE_DIRS ${APPS_DIR}
    REQUIRES lvgl__lvgl esp_adc esp_event esp_wifi nvs_flash esp_mm esp-brookesia bsp_extra esp32_p4_function_ev_board espressif__esp_lcd_touch_gt911 main)

target_compile_options(
    ${COMPONENT_LIB}
    PRIVATE
    $<$<COMPILE_LANGUAGE:C>:
        -Wno-format
        -Wno-incompatible-pointer-types
        -Wno-int-conversion
    >
    $<$<COMPILE_LANGUAGE:CXX>:
        -Wno-format
        -Wno-conversion-null
        -Wno-attributes
        -Wno-write-strings
    >
    -DLV_LVGL_H_INCLUDE_SIMPLE
)