cmake_minimum_required(VERSION 3.19)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT DEFINED BOARD)
    set(BOARD "arcs_mini3")
    message(STATUS "Using default BOARD: ${BOARD}")
endif()

list(APPEND CONFIG_FILES ${CMAKE_CURRENT_SOURCE_DIR}/arcs_mini3_override.conf)
find_package(listenai-cmake REQUIRED HINTS $ENV{ARCS_BASE})

project(arcs-mini3-herdr)

add_definitions(-DCONFIG_EXT_RAM)

listenai_include_directories(
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/firmware
    ${CMAKE_CURRENT_SOURCE_DIR}/firmware/audio
    ${CMAKE_CURRENT_SOURCE_DIR}/firmware/usb
    ${CMAKE_CURRENT_SOURCE_DIR}/firmware/ui
    ${CMAKE_CURRENT_SOURCE_DIR}/firmware/sys
)

listenai_add_executable(${PROJECT_NAME})

target_sources(${PROJECT_NAME} PRIVATE
    firmware/main.c
    firmware/audio/audio_hw.c
    firmware/usb/usb_device.c
    firmware/usb/usb_descriptors.c
    firmware/usb/usb_audio.c
    firmware/ui/pet_assets.c
    firmware/ui/ui_herdr.c
    firmware/sys/sys_cmds.c
)
