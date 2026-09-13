idf_component_register(
    SRCS "lldp.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_eth esp_netif lwip connect net_headers
)
