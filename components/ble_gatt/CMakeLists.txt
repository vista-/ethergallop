idf_component_register(
    SRCS "ble_gatt.c" "report_encode.c" "generated/report.pb.c"
         "nanopb/pb_common.c" "nanopb/pb_encode.c" "report_frame.c" "identity.c" "capture_stream.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "nanopb" "generated"
    PRIV_REQUIRES bt ble_ota connect netdiag lldp diag_cmd capture ptp_probe nvs_flash board_profile lwip
)
