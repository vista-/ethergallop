idf_component_register(
    SRCS "ble_ota.c" "ota_block.c"
    INCLUDE_DIRS "include"
    REQUIRES bt
    PRIV_REQUIRES app_update esp_partition esp_rom mbedtls board_profile
)
