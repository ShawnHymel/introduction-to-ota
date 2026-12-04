cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(wifi_ota_pull)

target_sources(app PRIVATE
    src/main.c
    src/https_get.c
    src/wifi.c
)

# Embed the root CA certificates (DER files) as byte arrays: each certs/X.der
# becomes X.der.inc, which main.c #includes inside an array initializer
set(gen_dir ${ZEPHYR_BINARY_DIR}/include/generated)
foreach(cert usertrust_ecc sectigo_e46 isrg_x1 isrg_x2 digicert_g2)
    generate_inc_file_for_target(app certs/${cert}.der ${gen_dir}/${cert}.der.inc)
endforeach()

# Optional CA for a local test server (created by tools/make_local_certs.sh)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/certs/local_ca.der)
    generate_inc_file_for_target(app certs/local_ca.der ${gen_dir}/local_ca.der.inc)
    target_compile_definitions(app PRIVATE HAVE_LOCAL_CA)
    message(STATUS "Including local test CA: certs/local_ca.der")
endif()
