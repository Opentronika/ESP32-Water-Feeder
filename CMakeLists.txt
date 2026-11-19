# The following lines of boilerplate have to be in your project's CMakeLists
# in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.22)

# Firmware version reported to Home Assistant and embedded in the app image.
# Bump this for every OTA release (for example 1.1.0, 1.2.0, ...).
set(PROJECT_VER "1.1.0")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# "Trim" the build. Include the minimal set of components, main, and anything it depends on.
idf_build_set_property(MINIMAL_BUILD ON)
project(water_feeder)

# ---------------------------------------------------------------------------
# Generate main/wifi_config.h from .env.
#
# Copy .env.example to .env and edit WIFI_SSID / WIFI_PASSWORD. The values are
# compiled into the firmware. .env is listed in .gitignore.
# ---------------------------------------------------------------------------
set(WF_ENV_FILE "${CMAKE_CURRENT_LIST_DIR}/.env")
set(WF_WIFI_SCRIPT "${CMAKE_CURRENT_LIST_DIR}/tools/generate_wifi_config.py")
set(WF_WIFI_TEMPLATE "${CMAKE_CURRENT_LIST_DIR}/main/wifi_config.h.in")
set(WF_WIFI_HEADER "${CMAKE_CURRENT_LIST_DIR}/main/wifi_config.h")

set(WF_ENV_ARGS)
if(EXISTS "${WF_ENV_FILE}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${WF_ENV_FILE}")
    set(WF_ENV_ARGS "${WF_ENV_FILE}")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${WF_WIFI_SCRIPT}")

find_package(Python3 COMPONENTS Interpreter REQUIRED)
execute_process(
    COMMAND "${Python3_EXECUTABLE}" "${WF_WIFI_SCRIPT}"
            --template "${WF_WIFI_TEMPLATE}"
            --output "${WF_WIFI_HEADER}"
            ${WF_ENV_ARGS}
    RESULT_VARIABLE WF_WIFI_RESULT
    OUTPUT_VARIABLE WF_WIFI_OUTPUT
    ERROR_VARIABLE WF_WIFI_ERROR
)
if(NOT WF_WIFI_RESULT EQUAL 0)
    message(FATAL_ERROR
        "Could not generate Wi-Fi configuration:\n"
        "${WF_WIFI_ERROR}${WF_WIFI_OUTPUT}")
endif()

# ---------------------------------------------------------------------------
# Generate main/firmware_version.h from PROJECT_VER so the version reported to
# Home Assistant and the version stored in the application image never drift.
# ---------------------------------------------------------------------------
set(WF_VERSION_TEMPLATE "${CMAKE_CURRENT_LIST_DIR}/main/firmware_version.h.in")
set(WF_VERSION_HEADER "${CMAKE_CURRENT_LIST_DIR}/main/firmware_version.h")
configure_file("${WF_VERSION_TEMPLATE}" "${WF_VERSION_HEADER}" @ONLY)

# TODO IDF-15784: remove
# mqtt upstream sets locals without reading them; silence -Wunused-but-set-variable
idf_component_get_property(mqtt_lib espressif__mqtt COMPONENT_LIB)
target_compile_options(${mqtt_lib} PRIVATE -Wno-unused-but-set-variable)
