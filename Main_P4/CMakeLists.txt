cmake_minimum_required(VERSION 3.22)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

set(PROJECT_VER "1.2.0")
project(uavlink_p4)

# Vo tuong thich esp_h264 voi IDF 6.0, khong sua ma trong managed_components.
idf_component_get_property(h264_lib espressif__esp_h264 COMPONENT_LIB)
target_compile_options(${h264_lib} PRIVATE "SHELL:-include ${CMAKE_CURRENT_LIST_DIR}/compat/esp_h264_idf6.h")
