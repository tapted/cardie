set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

file(GLOB_RECURSE DEPS_SRCS
    ${CMAKE_CURRENT_SOURCE_DIR}/../deps/halpp/src/halpp/audio/audio_sink.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../deps/halpp/src/halpp/audio/i2s_master.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../deps/halpp/src/halpp/audio/speaker.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../deps/halpp/src/halpp/audio/microphone.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../deps/halpp/src/halpp/audio/es8311.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../deps/halpp/src/halpp/audio/es8311_mic.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../deps/halpp/src/halpp/audio/ogg_reader.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../deps/halpp/src/halpp/audio/ogg_writer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../deps/halpp/src/halpp/audio/tts.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../deps/halpp/src/halpp/battery/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../deps/halpp/src/halpp/display/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../deps/halpp/src/halpp/gpio/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../deps/halpp/src/halpp/i2c/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../deps/halpp/src/halpp/ledc/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../deps/halpp/src/halpp/network/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../deps/halpp/src/halpp/rtc/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../deps/halpp/src/halpp/sensors/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../deps/halpp/src/halpp/system/*.cpp
)

file(GLOB_RECURSE MAIN_SRCS
    ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/*.cpp
)

set(PROJECT_SOURCES ${MAIN_SRCS} ${DEPS_SRCS})
set(PROJECT_INCLUDE_DIRS
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
    ${CMAKE_CURRENT_SOURCE_DIR}/../deps/halpp/src)

idf_component_register(
    SRCS ${PROJECT_SOURCES}
    INCLUDE_DIRS "." ${PROJECT_INCLUDE_DIRS}
    REQUIRES
        espbase
        happy
        lvly
        sanotts
        esp_adc
        esp_driver_gpio
        esp_driver_i2c
        esp_driver_i2s
        esp_driver_ledc
        esp_driver_spi
        esp_driver_usb_serial_jtag
        esp_http_server
        esp_https_ota
        esp_hw_support
        esp_lcd
        esp_netif
        esp_wifi
        wpa_supplicant
    LDFRAGMENTS
        "${CMAKE_CURRENT_SOURCE_DIR}/../deps/halpp/src/halpp/audio/sanotts.lf"
)

target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -W -Wextra -Wunused -fno-use-cxa-atexit)
