cmake_minimum_required(VERSION 3.13)
project(SiI3512Startup C)

# Faceless Startup-Items auto-mount app for the SiI3512 driver (Goal-2 shipping vehicle).
# The proven v56 probe, automated: waits for the system to settle after login, then
# installs the driver (kInitialize brings up the card + AddDrive) and PBMountVol's the
# eSATA HFS volume(s). No window; auto-runs from the System Folder's "Startup Items".
# Reuses the real driver sources unchanged; embeds the driver PEF as 'sPEF' 128.
#   cmake -B build -DCMAKE_TOOLCHAIN_FILE=$HOME/Retro68-build/toolchain/powerpc-apple-macos/cmake/retroppc.toolchain.cmake
#   cmake --build build
# NOTE: regenerate driver_pef.r whenever the driver changes:
#   ../probe/embed-pef.sh ../build/SiI3512SATA.pef driver_pef.r sPEF 128
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED TRUE)
add_compile_options(-Wno-multichar -Wall)

add_application(SiI3512Startup
    sil_startup_app.c
    sil_startup.r            # SIZE (onlyBackground = faceless) + vers
    driver_pef.r             # embedded driver PEF ('sPEF' 128) for InstallDriverFromMemory
    ../src/sil3512_os.c      # PCI enable / BAR5 map / DMA / find-node / bring-up
    ../src/sil3512_dce.c     # the shared DCE repair (unused here, but keeps the link identical)
    ../src/sil3512_hw.c      # reset + SATA link-up
    ../src/sil3512_ata.c     # IDENTIFY + DMA read/write
    ../src/sil3512_scsi.c    # linked so sil_os_open resolves; not exercised here
    ../src/sil3512_disk.c    # drive-queue + block I/O (kInitialize scan + AddDrive)
    TYPE "APPL" CREATOR "Si3S")

target_include_directories(SiI3512Startup PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src)

# ★ v125: SIL_HOST_APP=1, exactly as ../probe does. This is an APPLICATION linking the driver's
# sources, not the driver itself, so sil3512_driver.c is deliberately NOT compiled in -- which leaves
# the v71/v72 DCE plant with no DoDriverIO to take the address of (the link error that exposed this).
# Gating it out is also correct on its own terms: repairing a unit-table entry from an app would plant a
# RoutineDescriptor into an APPLICATION HEAP, which is precisely the class of bug v118 tracked down.
# SIL_LOG_LEVEL is set explicitly so this app's copy of the driver sources logs at a known level.
set(SIL_LOG_LEVEL 1 CACHE STRING "0=banner only, 1=!! findings + mount outcomes, 2=full trace")
target_compile_definitions(SiI3512Startup PRIVATE SIL_HOST_APP=1 SIL_LOG_LEVEL=${SIL_LOG_LEVEL})

# Same CFM import libs as the probe, incl. DriverLoaderLib for InstallDriverFromMemory.
target_link_libraries(SiI3512Startup
    PCILib DriverServicesLib NameRegistryLib DriverLoaderLib InterfaceLib)

if(TARGET retrocrt)
    add_dependencies(SiI3512Startup retrocrt)
endif()
