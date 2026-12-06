cmake_minimum_required(VERSION 3.20.0)

# Pull in the Golioth Firmware SDK as an extra Zephyr module. The dev container
# image has it (patched for Zephyr 4.5) and sets GOLIOTH_SDK_DIR. Override with:
#   west build ... -- -DGOLIOTH_SDK_DIR=/path/to/golioth-firmware-sdk
if(NOT DEFINED GOLIOTH_SDK_DIR)
    set(GOLIOTH_SDK_DIR $ENV{GOLIOTH_SDK_DIR})
endif()
if(NOT EXISTS "${GOLIOTH_SDK_DIR}/zephyr/module.yml")
    message(FATAL_ERROR "Golioth SDK not found (GOLIOTH_SDK_DIR='${GOLIOTH_SDK_DIR}'). "
                        "Rebuild the dev container image (see README).")
endif()
list(APPEND EXTRA_ZEPHYR_MODULES ${GOLIOTH_SDK_DIR})

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(golioth_ota)

target_sources(app PRIVATE
    src/main.c
    src/wifi.c
    # Golioth's OTA state machine from their fw_update sample: watches for new
    # releases, downloads into slot 1, checks SHA-256, reports progress to the
    # cloud, reboots, then confirms (or rolls back) the new image.
    ${GOLIOTH_SDK_DIR}/examples/zephyr/fw_update/src/fw_update.c
)
target_include_directories(app PRIVATE
    ${GOLIOTH_SDK_DIR}/examples/zephyr/fw_update/src
)
