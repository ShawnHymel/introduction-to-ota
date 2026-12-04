cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(https_test)

target_sources(app PRIVATE
    src/main.c
    src/https_get.c
    src/wifi.c
)

# Include the root CA certificates as byte arrays (each becomes X.der.inc)
set(gen_dir ${ZEPHYR_BINARY_DIR}/include/generated)
foreach(cert usertrust_ecc sectigo_e46 isrg_x1 isrg_x2 digicert_g2)
    generate_inc_file_for_target(app certs/${cert}.der ${gen_dir}/${cert}.der.inc)
endforeach()
