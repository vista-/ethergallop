idf_component_register(
    SRCS "netdiag.c" "targets.c" "captive_portal.c" "ping.c" "route_probe.c" "stun.c" "tcp.c" "ext_ip.c" "pmtud.c" "mtu_search.c" "probe_packet.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES lwip esp_timer esp_netif esp_http_client connect net_headers diag_cmd nvs_flash
)
