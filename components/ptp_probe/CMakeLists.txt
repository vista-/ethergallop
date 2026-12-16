idf_build_get_property(target IDF_TARGET)

if(target STREQUAL "esp32s3")
    set(ptp_probe_src "ptp_probe_s3.c" "announce.c")
    set(ptp_requires "")
elseif(target STREQUAL "esp32p4" OR target STREQUAL "esp32c6")
    set(ptp_probe_src "ptp_probe.c")
    set(ptp_requires "scrambletools__esp_ptp")
else()
    set(ptp_probe_src "ptp_probe_stub.c")
    set(ptp_requires "")
endif()

idf_component_register(
    SRCS ${ptp_probe_src}
    INCLUDE_DIRS "include"
    PRIV_REQUIRES diag_cmd connect ${ptp_requires} esp_timer esp_netif lwip
)