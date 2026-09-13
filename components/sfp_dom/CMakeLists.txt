idf_component_register(
    SRCS "sfp_dom.c"
    INCLUDE_DIRS "include"
    REQUIRES driver esp_timer diag_cmd net_headers esp_driver_i2c
)
