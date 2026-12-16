idf_build_get_property(target IDF_TARGET)
if(target STREQUAL "esp32p4")
    set(board_eth_src "board_eth_init_esp32p4.c")
    set(board_eth_requires "espressif__ip101")
elseif(target STREQUAL "esp32s3")
    set(board_eth_src "board_eth_init_esp32s3_w5500.c")
    set(board_eth_requires "espressif__w5500")
    set(ble_requires "ble_gatt;app_update;esp_partition;esp_driver_spi;esp_driver_gpio")
    set(capture_requires "capture")
else()
    message(FATAL_ERROR "ethergallop: no board_eth_init implementation for this target -- "
                         "add one alongside board_eth_init_esp32p4.c/board_eth_init_esp32s3_w5500.c")
endif()

idf_component_register(
    SRCS "app_main.c" "${board_eth_src}"
    INCLUDE_DIRS "."
    PRIV_REQUIRES board_profile connect lldp netdiag ptp_probe diag_console esp_eth esp_timer esp_netif esp_event "${board_eth_requires}" ${ble_requires} ${capture_requires}
)

idf_component_get_property(lwip lwip COMPONENT_LIB)
target_compile_options(${lwip} PRIVATE "-I${PROJECT_DIR}/main")
target_compile_definitions(${lwip} PRIVATE "-DESP_IDF_LWIP_HOOK_FILENAME=\"lwip_hook_compat.h\"")
