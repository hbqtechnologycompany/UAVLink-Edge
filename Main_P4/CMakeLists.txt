cmake_minimum_required(VERSION 3.22)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

set(PROJECT_VER "1.4.18-edge-preview")
project(uavlink_p4)

# Vo tuong thich esp_h264 voi IDF 6.0, khong sua ma trong managed_components.
idf_component_get_property(h264_lib espressif__esp_h264 COMPONENT_LIB)
target_compile_options(${h264_lib} PRIVATE "SHELL:-include ${CMAKE_CURRENT_LIST_DIR}/compat/esp_h264_idf6.h")
idf_component_get_property(h264_dir espressif__esp_h264 COMPONENT_DIR)
target_sources(${h264_lib} PRIVATE "${CMAKE_CURRENT_LIST_DIR}/compat/h264_ref.c")
set_property(SOURCE "${h264_dir}/hw/src/esp_h264_enc_hw_param.c" TARGET_DIRECTORY ${h264_lib}
             APPEND PROPERTY COMPILE_OPTIONS "-include;${CMAKE_CURRENT_LIST_DIR}/compat/h264_ref_override.h")
