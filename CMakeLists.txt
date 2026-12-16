cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(DEPENDENCIES_LOCK dependencies.lock.${IDF_TARGET})
if(IDF_TARGET STREQUAL "esp32p4")
    set(EXCLUDE_COMPONENTS ble_gatt ble_ota capture)
endif()
project(ethergallop)

set(firmware_version_header "${CMAKE_CURRENT_BINARY_DIR}/ethergallop_version.h")
add_custom_target(ethergallop_firmware_version
    COMMAND "${CMAKE_COMMAND}" "-DVERSION_HEADER=${firmware_version_header}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/firmware_version.cmake"
    BYPRODUCTS "${firmware_version_header}"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    VERBATIM)

idf_build_get_property(build_components BUILD_COMPONENTS)
foreach(component IN ITEMS main ble_gatt)
    if(component IN_LIST build_components)
        idf_component_get_property(component_lib ${component} COMPONENT_LIB)
        add_dependencies(${component_lib} ethergallop_firmware_version)
        target_include_directories(${component_lib} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    endif()
endforeach()
