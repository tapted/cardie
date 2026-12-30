# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.22)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Place sdkconfig inside each build directory for CMake Presets support.
set(SDKCONFIG "${CMAKE_BINARY_DIR}/sdkconfig")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

list(APPEND EXTRA_COMPONENT_DIRS "deps")

project(cardie)

# --- Local Network OTA Target ---

if(NOT PROJECT_VER)
    set(PROJECT_VER "1.0.0")
endif()

if(DEFINED PYTHON AND NOT PYTHON STREQUAL "")
    set(_OTA_PYTHON "${PYTHON}")
else()
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(_OTA_PYTHON "${Python3_EXECUTABLE}")
endif()

add_custom_target(ota
    DEPENDS app
    COMMAND "${_OTA_PYTHON}" -u "${CMAKE_SOURCE_DIR}/deps/happy/scripts/ota_push.py"
        --bin "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.bin"
        --project "${CMAKE_PROJECT_NAME}"
        --base-version "${PROJECT_VER}"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    COMMENT "Building and pushing OTA update to ESP32..."
    USES_TERMINAL
)
