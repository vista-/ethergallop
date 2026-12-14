idf_component_register(
    SRCS "ble_gatt.c"
    INCLUDE_DIRS "include"
    REQUIRES bt ble_ota connect netdiag lldp diag_cmd capture ptp_probe espressif__cjson nvs_flash board_profile
)

execute_process(COMMAND ${CMAKE_COMMAND} -E env GIT_CONFIG_GLOBAL= git rev-parse --short=7 HEAD
    WORKING_DIRECTORY ${PROJECT_DIR}
    OUTPUT_VARIABLE ETHERGALLOP_GIT_SHORT_ID
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
if(NOT ETHERGALLOP_GIT_SHORT_ID)
    message(FATAL_ERROR "Could not determine firmware Git short commit ID")
endif()
target_compile_definitions(${COMPONENT_LIB} PRIVATE ETHERGALLOP_GIT_SHORT_ID=\"${ETHERGALLOP_GIT_SHORT_ID}\")
