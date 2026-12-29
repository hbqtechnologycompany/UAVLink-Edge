idf_component_register(SRCS "app_main.c" "net_eth.c" "net_wifi.c"
                            "imu.cpp" "env_sensors.cpp" "vibration.cpp" "estimator.cpp"
                            "settings.cpp" "calibration.cpp" "console.cpp" "telemetry.cpp"
                            "board_i2c.cpp" "camera.cpp" "rtsp.cpp" "cloud.cpp" "web.cpp" "netmon.cpp" "tbinfo.cpp" "ble_app.cpp" "orient.cpp" "camctl.cpp"
                       INCLUDE_DIRS "."
                       EMBED_FILES "web/logo.png"
                       PRIV_REQUIRES hbq_ble espressif__cjson esp_http_client esp_app_format px4_ekf2 mavlink console lwip esp_partition espressif__esp_hosted
                                     espressif__esp_video esphome__wireguard esphome__libsodium nvs_flash esp_netif esp_http_server esp_driver_spi esp_driver_i2c esp_driver_gpio
                                     esp_eth esp_netif esp_event esp_wifi esp_timer nvs_flash)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-missing-field-initializers)

# Dem so lan TCP phai gui lai (netmon.cpp).
target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=tcp_rexmit_fast" "-Wl,--wrap=tcp_rexmit_rto_prepare")

# Trang web: nen gzip luc build, gui thang tu flash.
idf_build_get_property(python PYTHON)
foreach(page index.html camera.html imu.html connect.html tokens.html settings.html log.html orient.html)
    set(src "${CMAKE_CURRENT_SOURCE_DIR}/web/${page}")
    set(gz "${CMAKE_CURRENT_BINARY_DIR}/${page}.gz")
    add_custom_command(OUTPUT "${gz}"
        COMMAND ${python} "${CMAKE_CURRENT_SOURCE_DIR}/../tools/gz.py" "${src}" "${gz}"
        DEPENDS "${src}" "${CMAKE_CURRENT_SOURCE_DIR}/web/style.css" "${CMAKE_CURRENT_SOURCE_DIR}/web/app.js"
                "${CMAKE_CURRENT_SOURCE_DIR}/../tools/gz.py" VERBATIM)
    target_add_binary_data(${COMPONENT_LIB} "${gz}" BINARY)
endforeach()
