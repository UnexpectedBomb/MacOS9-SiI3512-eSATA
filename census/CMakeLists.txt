cmake_minimum_required(VERSION 3.13)
project(SiI3512Census C)

# Live I/O census reader for the SiI3512 driver.
#   cmake -B build -DCMAKE_TOOLCHAIN_FILE=$HOME/Retro68-build/toolchain/powerpc-apple-macos/cmake/retroppc.toolchain.cmake
#   cmake --build build
#
# ⚠ DELIBERATELY LINKS NO DRIVER SOURCES. The probe app links sil3512_os.c/hw/ata/disk so it can
# install and bring up the card; that makes it a heavyweight thing to run against a WORKING mount.
# This app only reads two Gestalt selectors, so it needs InterfaceLib and nothing else. Keeping the
# driver sources out is the property that makes it safe to run at any time: there is no code path in
# the binary that can touch the card, install a driver, or mount a volume.
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED TRUE)
add_compile_options(-Wno-multichar -Wall)

add_application(SiI3512Census
    sil_census_app.c
    sil_census.r
    TYPE "APPL" CREATOR "Si3C")

target_link_libraries(SiI3512Census InterfaceLib)

if(TARGET retrocrt)
    add_dependencies(SiI3512Census retrocrt)
endif()

# Wrap the HFS .dsk into an APM .img so OS 9 will mount it (raw HFS won't).
set(WRAP_APM ${CMAKE_CURRENT_SOURCE_DIR}/../../client/scripts/wrap-apm.py)
add_custom_command(
    OUTPUT  ${CMAKE_CURRENT_BINARY_DIR}/SiI3512Census.img
    COMMAND /usr/bin/env python3 ${WRAP_APM}
            ${CMAKE_CURRENT_BINARY_DIR}/SiI3512Census.dsk
            ${CMAKE_CURRENT_BINARY_DIR}/SiI3512Census.img SiI3512Census
    DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/SiI3512Census.dsk ${WRAP_APM}
    COMMENT "Wrapping SiI3512Census.dsk -> SiI3512Census.img" VERBATIM)
add_custom_target(SiI3512Census_disk ALL DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/SiI3512Census.img)
add_dependencies(SiI3512Census_disk SiI3512Census_APPL)
