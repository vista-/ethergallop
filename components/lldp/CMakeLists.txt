idf_component_register(
    SRCS "lldp.c" "lldp_tlv.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_eth esp_netif
    PRIV_REQUIRES esp_timer lwip connect net_headers
)
