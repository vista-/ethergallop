idf_component_register(
    SRCS "ble_gatt.c"
    INCLUDE_DIRS "include"
    REQUIRES bt connect netdiag lldp diag_cmd capture ptp_probe espressif__cjson nvs_flash
)
