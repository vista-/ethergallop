idf_component_register(
    SRCS "netdiag.c"
    INCLUDE_DIRS "include"
    REQUIRES lwip esp_timer esp_netif
)
