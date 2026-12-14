idf_component_register(
    SRCS "ble_ota.c"
    INCLUDE_DIRS "include"
    REQUIRES bt app_update esp_partition mbedtls board_profile
)
