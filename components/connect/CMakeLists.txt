idf_component_register(
    SRCS "connect.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_eth
    PRIV_REQUIRES esp_netif esp_event lwip esp_pm net_headers esp_timer
)
