idf_component_register(
    SRCS "app_main.c" "board_eth_init.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES connect lldp netdiag esp_eth espressif__ip101 rfc2544
)
