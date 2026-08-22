cmake_minimum_required(VERSION 3.13)
project(SiI3512Probe C)

# On-hardware probe/loader for the SiI3512 driver, as a double-clickable PPC app
# (Retro68 can't build an auto-loading PPC INIT; an app is the validation path).
# Reuses the real driver sources unchanged.
#   cmake -B build -DCMAKE_TOOLCHAIN_FILE=$HOME/Retro68-build/toolchain/powerpc-apple-macos/cmake/retroppc.toolchain.cmake
#   cmake --build build
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED TRUE)
add_compile_options(-Wno-multichar -Wall)

add_application(SiI3512Probe
    sil_probe_app.c
    sil_probe.r             # SIZE partition + vers
    driver_pef.r            # embedded driver PEF ('sPEF' 128) for InstallDriverFromMemory
    ../src/sil3512_os.c      # PCI enable / BAR5 map / DMA / find-node / bring-up
    ../src/sil3512_dce.c     # the shared DCE repair -- [2d] plants the ROM claim's vector with it
    ../src/sil3512_hw.c      # reset + SATA link-up
    ../src/sil3512_ata.c     # IDENTIFY + DMA read
    ../src/sil3512_scsi.c    # linked so sil_os_open resolves; not exercised here
    ../src/sil3512_disk.c    # linked so sil_os_initialize's disk-scan ref resolves
    TYPE "APPL" CREATOR "Si35")

target_include_directories(SiI3512Probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src)

# SIL_HOST_APP: this is an APP linking the driver's sources, not the driver. It compiles
# ../src/sil3512_os.c but NOT sil3512_driver.c, so the v71 DCE dispatch fix (which takes
# DoDriverIO's address) has nothing to reference -- and repairing a unit-table entry from an app
# would be meaningless anyway, besides planting a RoutineDescriptor into an application heap.
# The gate compiles it to no-ops here. SIL_LOG_LEVEL is set explicitly rather than left to default,
# so the app's copy of the driver sources logs at a known level instead of an accidental one.
set(SIL_LOG_LEVEL 1 CACHE STRING "0=banner only, 1=!! findings + mount outcomes, 2=full trace")
target_compile_definitions(SiI3512Probe PRIVATE SIL_HOST_APP=1 SIL_LOG_LEVEL=${SIL_LOG_LEVEL})

# Same CFM import libs the driver uses, plus DriverLoaderLib for InstallDriverFromMemory.
target_link_libraries(SiI3512Probe
    PCILib DriverServicesLib NameRegistryLib DriverLoaderLib InterfaceLib)

if(TARGET retrocrt)
    add_dependencies(SiI3512Probe retrocrt)
endif()

# ★★★ THE BOOT-FLASH PROBE -- a SECOND, DELIBERATELY MINIMAL app in this directory.
#
# ⚠ IT LINKS NO DRIVER SOURCES, and that is the property that makes it safe to run against a working
# mount. SiI3512Probe above links sil3512_os/hw/ata/disk/scsi so it can install and bring up the card;
# this one walks the Name Registry for the node, takes BAR5's OF-mapped logical address, and reads two
# registers. There is no code path in the binary that can install a driver, mount a volume, issue an
# ATA command -- or write the flash: no function in it ever clears bit 24 of BAR5+0x50.
#
# NameRegistryLib for the node walk and the assigned-addresses / AAPL,address properties; InterfaceLib
# for NewPtr, Microseconds and the File Manager. PCILib, DriverServicesLib and DriverLoaderLib are
# deliberately ABSENT -- an app has no business holding driver-loader imports.
add_application(SiI3512FlashProbe
    sil_flash_probe.c
    sil_flash_probe.r
    TYPE "APPL" CREATOR "Si3F")

target_link_libraries(SiI3512FlashProbe NameRegistryLib InterfaceLib)

if(TARGET retrocrt)
    add_dependencies(SiI3512FlashProbe retrocrt)
endif()

add_custom_command(
    OUTPUT  ${CMAKE_CURRENT_BINARY_DIR}/SiI3512FlashProbe.img
    COMMAND /usr/bin/env python3 ${CMAKE_CURRENT_SOURCE_DIR}/../../client/scripts/wrap-apm.py
            ${CMAKE_CURRENT_BINARY_DIR}/SiI3512FlashProbe.dsk
            ${CMAKE_CURRENT_BINARY_DIR}/SiI3512FlashProbe.img SiI3512FlashProbe
    DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/SiI3512FlashProbe.dsk
            ${CMAKE_CURRENT_SOURCE_DIR}/../../client/scripts/wrap-apm.py
    COMMENT "Wrapping SiI3512FlashProbe.dsk -> SiI3512FlashProbe.img" VERBATIM)
add_custom_target(SiI3512FlashProbe_disk ALL DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/SiI3512FlashProbe.img)
add_dependencies(SiI3512FlashProbe_disk SiI3512FlashProbe_APPL)

# Wrap the HFS .dsk into an APM .img so OS 9 will mount it (raw HFS won't).
set(WRAP_APM ${CMAKE_CURRENT_SOURCE_DIR}/../../client/scripts/wrap-apm.py)
add_custom_command(
    OUTPUT  ${CMAKE_CURRENT_BINARY_DIR}/SiI3512Probe.img
    COMMAND /usr/bin/env python3 ${WRAP_APM}
            ${CMAKE_CURRENT_BINARY_DIR}/SiI3512Probe.dsk
            ${CMAKE_CURRENT_BINARY_DIR}/SiI3512Probe.img SiI3512Probe
    DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/SiI3512Probe.dsk ${WRAP_APM}
    COMMENT "Wrapping SiI3512Probe.dsk -> SiI3512Probe.img" VERBATIM)
add_custom_target(SiI3512Probe_disk ALL DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/SiI3512Probe.img)
add_dependencies(SiI3512Probe_disk SiI3512Probe_APPL)
