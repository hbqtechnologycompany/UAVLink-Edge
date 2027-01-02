idf_component_register(SRCS "app_main.c" "net_eth.c" "net_wifi.c"
                            "imu.cpp" "env_sensors.cpp" "vibration.cpp" "estimator.cpp" "ekf_lite.cpp" "gnss.cpp" "gnss_nav.cpp"
                            "settings.cpp" "calibration.cpp" "console.cpp" "telemetry.cpp" "control_preview.cpp"
                            "mission_planner.cpp" "mission_service.cpp"
                            "edge_control.cpp" "edge_control_service.cpp" "edge_safety.cpp" "edge_replay.cpp"
                            "rover_controller.cpp" "drone_controller.cpp"
                            "board_i2c.cpp" "camera.cpp" "video_adapt.cpp" "rtsp.cpp" "cloud.cpp" "cloud_fsm.cpp" "web.cpp" "web_auth.cpp" "netmon.cpp" "wifi_qos.cpp" "tbinfo.cpp" "ble_app.cpp" "orient.cpp" "camctl.cpp"
                       INCLUDE_DIRS "."
                       EMBED_FILES "web/logo.png"
                       PRIV_REQUIRES hbq_ble espressif__cjson esp_http_client esp_app_format px4_ekf2 mavlink console lwip esp_partition espressif__esp_hosted
                                     espressif__esp_video espressif__esp_ipa esphome__wireguard esphome__libsodium nvs_flash esp_netif esp_http_server esp_driver_spi esp_driver_i2c esp_driver_gpio
                                     esp_eth esp_netif esp_event esp_wifi esp_timer esp_driver_uart esp_driver_ppa nvs_flash mbedtls bootloader_support)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-missing-field-initializers)

# The managed libsodium package builds a curated WireGuard subset. Reuse its
# upstream software PBKDF2 and HMAC sources for the Web password verifier.
idf_component_get_property(sodium_dir esphome__libsodium COMPONENT_DIR)
idf_component_get_property(sodium_lib esphome__libsodium COMPONENT_LIB)
set(sodium_src "${sodium_dir}/libsodium/src/libsodium")
set(web_kdf_sources
    "${sodium_src}/crypto_pwhash/scryptsalsa208sha256/pbkdf2-sha256.c"
    "${sodium_src}/crypto_auth/hmacsha256/auth_hmacsha256.c")
target_sources(${COMPONENT_LIB} PRIVATE ${web_kdf_sources})
target_include_directories(${COMPONENT_LIB} PRIVATE "${sodium_src}/include/sodium"
                                                   "${sodium_src}/crypto_pwhash/scryptsalsa208sha256")
set_source_files_properties(${web_kdf_sources} PROPERTIES COMPILE_OPTIONS "-O2")
set_source_files_properties("${sodium_src}/crypto_hash/sha256/cp/hash_sha256_cp.c"
                            TARGET_DIRECTORY ${sodium_lib} PROPERTIES COMPILE_OPTIONS "-O3")

# Dem so lan TCP phai gui lai (netmon.cpp).
target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=tcp_rexmit_fast" "-Wl,--wrap=tcp_rexmit_rto_prepare")
if(CONFIG_ESP_VIDEO_ENABLE_ISP_PIPELINE_CONTROLLER)
    target_sources(${COMPONENT_LIB} PRIVATE "camera_isp.cpp")
    target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_ipa_pipeline_process"
                                                "-Wl,--undefined=__wrap_esp_ipa_pipeline_process")
endif()

# Trang web: nen gzip luc build, gui thang tu flash.
idf_build_get_property(python PYTHON)
foreach(page index.html camera.html imu.html connect.html tokens.html settings.html log.html orient.html login.html)
    set(src "${CMAKE_CURRENT_SOURCE_DIR}/web/${page}")
    set(gz "${CMAKE_CURRENT_BINARY_DIR}/${page}.gz")
    add_custom_command(OUTPUT "${gz}"
        COMMAND ${python} "${CMAKE_CURRENT_SOURCE_DIR}/../tools/gz.py" "${src}" "${gz}"
        DEPENDS "${src}" "${CMAKE_CURRENT_SOURCE_DIR}/web/style.css" "${CMAKE_CURRENT_SOURCE_DIR}/web/app.js"
                "${CMAKE_CURRENT_SOURCE_DIR}/../tools/gz.py" VERBATIM)
    target_add_binary_data(${COMPONENT_LIB} "${gz}" BINARY)
endforeach()
