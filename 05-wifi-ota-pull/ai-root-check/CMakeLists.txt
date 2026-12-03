cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(root_check)

target_sources(app PRIVATE
    src/main.c
    src/https_get.c
    src/wifi.c
)

# Embed every candidate root CA (certs/X.der -> X.der.inc)
set(gen_dir ${ZEPHYR_BINARY_DIR}/include/generated)
foreach(cert usertrust_ecc usertrust_rsa sectigo_e46 sectigo_r46
             digicert_g2 digicert_g3 isrg_x1 isrg_x2
             gts_r1 gts_r4 globalsign_r3 globalsign_e46)
    generate_inc_file_for_target(app certs/${cert}.der ${gen_dir}/${cert}.der.inc)
endforeach()
