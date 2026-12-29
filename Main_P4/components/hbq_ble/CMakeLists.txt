# Lay tu eNode32_S3 (giao thuc app HBQ). IDF 6 bo component "json": dung espressif/cjson.
idf_component_register(SRCS "src/hbq_ble_nimble.c" "src/hbq_ble_protocol.c"
                       INCLUDE_DIRS "include"
                       REQUIRES bt espressif__cjson freertos log esp_common)
