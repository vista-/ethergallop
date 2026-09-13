idf_component_register(
    SRCS "rfc2544.c" "rfc2544_engine.c" "oam.c" "probe.c" "throughput.c" "latency.c" "frameloss.c" "backtoback.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_eth esp_netif lwip esp_timer esp_rom connect net_headers diag_cmd
)
