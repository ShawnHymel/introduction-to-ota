cmake_minimum_required(VERSION 3.20.0)

# Add Golioth SDK as an extra Zephyr module (before find_package(Zephyr ...))
if(NOT DEFINED GOLIOTH_SDK_DIR)
    set(GOLIOTH_SDK_DIR $ENV{GOLIOTH_SDK_DIR})
endif()
list(APPEND EXTRA_ZEPHYR_MODULES ${GOLIOTH_SDK_DIR})

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(golioth_ota)

target_sources(app PRIVATE
    src/main.c
    src/wifi.c
    ${GOLIOTH_SDK_DIR}/examples/zephyr/fw_update/src/fw_update.c
)
target_include_directories(app PRIVATE
    ${GOLIOTH_SDK_DIR}/examples/zephyr/fw_update/src
)
