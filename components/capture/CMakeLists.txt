idf_component_register(
    SRCS "capture.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_eth esp_netif diag_cmd esp_timer
)
