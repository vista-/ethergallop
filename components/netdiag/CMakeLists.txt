idf_component_register(
    SRCS "netdiag.c" "captive_portal.c" "ping.c" "route_probe.c" "stun.c" "tcp.c" "ext_ip.c" "pmtud.c"
    INCLUDE_DIRS "include"
    REQUIRES lwip esp_timer esp_netif esp_http_client connect net_headers diag_cmd
)
