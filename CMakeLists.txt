cmake_minimum_required(VERSION 3.13)
project(SiI3512SATA C)

# ★★★★ v71 — THE LOG LEVEL LIVES HERE, IN ONE PLACE, AND RELEASE BUILDS SHIP AT 0.
#   0 = banner only (SHIPPING)     1 = "!!" findings + mount outcomes     2 = full per-I/O trace
#
# WHY A COMPILE-TIME SWITCH AND NOT A SMARTER FLUSH POLICY. Every log line in this driver is
# FSWrite + FSWrite + FlushVol on the BOOT volume, synchronously. The sibling USB2 project MEASURED
# that at ~190 ms PER LINE once the boot volume is busy, and a 160-line drain therefore held the
# Finder's own thread for 30.7 seconds -- twice, to within 2%. Its mount path was never at fault;
# the instrument was the disease. Its worst pump body went 30,872 ms -> 32 ms by compiling the
# logging out, and only then did it get 5/5 clean boots after ~20 builds at a ~50% failure rate.
# ⚠ It first tried NARROWING the window instead (cut the drain 384->6 lines AND stood it down 30 s
# from AddDrive) -- that passed three runs and failed on the fourth. At level 0 the code is not
# there, so a pass cannot be a coincidence of timing. Do not "tune" this back into a runtime gate.
#
# ⚠ THIS DRIVER'S OWN VERSION OF THE TRAP: gLogQuiet (sil3512_disk.c) is exactly a narrowed window
# -- a RUNTIME flag set at the end of kInitialize. It stays (it is still the right thing during a
# mount), but it is not the protection; the compile-time level is. And note WHY it matters here:
# sil_disk_status/control/read/write are called BY THE FILE MANAGER, so any logging reachable from
# DoDriverIO is inside an FM call chain, not merely "at task level".
#
# The banner is deliberately EXEMPT at every level: a run whose log has no banner is void, so run
# validation must survive the shipping configuration.
# ⚠ THE DEFAULT IS 1, NOT 2 -- a deliberate change from this driver's history. Level 2 is the OLD
# behaviour (a synchronous FSWrite+FlushVol per I/O), and it is now a thing you must ASK for. The
# next hardware run needs level 1 anyway: it is the level at which the DCE fix reports whether it
# landed, and USB2 lost a run to exactly that being invisible. Release builds pass 0.
set(SIL_LOG_LEVEL 1 CACHE STRING "0=banner only (ship), 1=!! findings + mount outcomes, 2=full trace")
add_compile_definitions(SIL_LOG_LEVEL=${SIL_LOG_LEVEL})

# ★ v115: SIL_NO_DEVT=1 builds the DriverGestalt 'devt' (kdgDeviceType) answer OUT. One-variable bisect:
# answering it fixed the Disk First Aid launch crash and stopped the CD plugin claiming our volume, but it
# is also what made the OS treat us as a CACHED fixed disk -- the source of the interrupt-level writes that
# grey-screened the machine. A =1 build is the usable-if-DFA-less fallback; everything else is identical.
set(SIL_NO_DEVT 0 CACHE STRING "1 = do not answer DriverGestalt kdgDeviceType (bisect/fallback build)")
add_compile_definitions(SIL_NO_DEVT=${SIL_NO_DEVT})
# v126: 0 = shipping (no boot stall; keeps the TEST 1/TEST 2 write interlock), 1 = full dev suite.
# The suite cost 25-30 s at every kOpen, which the app-less extension turned into a boot stall.
set(SIL_SELFTEST 0 CACHE STRING "1 = run the full boot-time diagnostic suite (dev builds only)")
add_compile_definitions(SIL_SELFTEST=${SIL_SELFTEST})
# v127: 1 = run the PIO-vs-DMA A/B soak (4 passes, content-compared, fallback disabled for the DMA
# passes, shipping PIO path restored before the mount). A MEASUREMENT build -- it never changes the
# data path the File Manager sees. Implies the soak, so it does not need SIL_SELFTEST=1.
set(SIL_DMA_MEASURE 0 CACHE STRING "1 = PIO-vs-DMA A/B throughput + content measurement")
add_compile_definitions(SIL_DMA_MEASURE=${SIL_DMA_MEASURE})
# v128: 1 = sweep the SINGLE-CHUNK DMA size up to the staging buffer's 128 sectors, under UDMA, with a
# byte-compare oracle against PIO and the fallback disabled. Answers whether the v96 cap of 24 -- found
# while the port was still in MDMA -- is still the real ceiling. Measurement only; PIO restored.
set(SIL_DMA_SWEEP 0 CACHE STRING "1 = UDMA single-chunk ceiling sweep")
add_compile_definitions(SIL_DMA_SWEEP=${SIL_DMA_SWEEP})
# v132: 1 = read-only high-LBA ladder (PIO vs DMA, byte-compared) from the last proven LBA out to the
# final sectors. Exists because the highest LBA ever proven is 4,460,608 on a 234,179,424-block disk,
# and HFS+ keeps its wrapper structures at the very end -- where DFA fails and nothing else ever reads.
set(SIL_HIGH_LBA 0 CACHE STRING "1 = high-LBA read ladder (read-only, safe)")
add_compile_definitions(SIL_HIGH_LBA=${SIL_HIGH_LBA})
# v134: 1 = DMA reliability at cap=24 -- sustained ops across five LBA regions, fallback disabled,
# sampled content oracle, and RECOVERY MEASURED after every failure (the piece v132's ladder lacked,
# which is why its cascade read as an addressing boundary). Read-only; PIO restored before the mount.
set(SIL_DMA_RELY 0 CACHE STRING "1 = sustained DMA reliability + recovery measurement at cap=24")
add_compile_definitions(SIL_DMA_RELY=${SIL_DMA_RELY})
# v135: 1 = bisect the DMA address boundary between 4,460,608 (proven good) and 58,610,412 (proven
# bad), with a per-failure autopsy (tfSite, elapsed us, SStatus, SError, BMDMA status). Read-only.
set(SIL_DMA_BISECT 0 CACHE STRING "1 = bisect the DMA address boundary + autopsy failures")
add_compile_definitions(SIL_DMA_BISECT=${SIL_DMA_BISECT})
# v138: 1 = address-vs-mapping discriminator. Writes a KNOWN-FAILING high LBA via the proven PIO path
# and then DMA-reads it. DMA succeeding at the same address means the boundary is mapped/unmapped (an
# SSD FTL effect that moves as the disk fills), not addressing -- in which case a bisect is meaningless.
# Target is BEYOND the partition end so no filesystem data is at risk; save/restore via PIO, verified.
set(SIL_DMA_MAPTEST 0 CACHE STRING "1 = address-vs-mapping test (+ bisect when address survives)")
add_compile_definitions(SIL_DMA_MAPTEST=${SIL_DMA_MAPTEST})
# v140: 1 = sweep cap x PCI-latency x FIFO-threshold at an LBA KNOWN to fail, read-only, content-checked
# against an undisturbed PIO reference. v96 tuned these knobs at low MAPPED LBAs (slow delivery); the
# fast-delivery case that actually truncates was never in its test set.
set(SIL_DMA_TUNE 0 CACHE STRING "1 = dataflow tuning sweep at a known-failing LBA")
add_compile_definitions(SIL_DMA_TUNE=${SIL_DMA_TUNE})
message(STATUS "SiI3512: SIL_DMA_TUNE = ${SIL_DMA_TUNE}")
# v147: 1 = validate the SHIPPING candidate -- DMA reads primary, cap 24, latency 128, PIO fallback
# ARMED -- in both the mapped and unmapped regimes, byte-compared. A pass means "ship it".
set(SIL_DMA_SHIP 0 CACHE STRING "1 = shipping-candidate validation, fallback armed")
add_compile_definitions(SIL_DMA_SHIP=${SIL_DMA_SHIP})
message(STATUS "SiI3512: SIL_DMA_SHIP = ${SIL_DMA_SHIP}")

# v156: single 128-blk DMA command with the 31-bit PRD length Linux's sata_sil.c uses
# (Large Block Transfer). Control phase reproduces v128's 16-bit-encoding failure first.
set(SIL_DMA_PRD32 0 CACHE STRING "1 = 31-bit PRD length experiment (control + oracle)")
add_compile_definitions(SIL_DMA_PRD32=${SIL_DMA_PRD32})
message(STATUS "SiI3512: SIL_DMA_PRD32 = ${SIL_DMA_PRD32}")

# v157: single-command size ladder (24/48/96/128 blk) x mapped/unmapped, 31-bit PRD.
set(SIL_DMA_CURVE 0 CACHE STRING "1 = single-command size curve, both regimes")
add_compile_definitions(SIL_DMA_CURVE=${SIL_DMA_CURVE})
message(STATUS "SiI3512: SIL_DMA_CURVE = ${SIL_DMA_CURVE}")

# v158: DMA-only throughput (oracle outside the timed window), fallback armed.
set(SIL_DMA_THRU 0 CACHE STRING "1 = honest throughput: M1/M2/M3 mapped + U unmapped cost")
add_compile_definitions(SIL_DMA_THRU=${SIL_DMA_THRU})
message(STATUS "SiI3512: SIL_DMA_THRU = ${SIL_DMA_THRU}")

# v159: forced shorts at deferred level; recovery must complete AT level 2 (the v154 contract).
set(SIL_DMA_L2R 0 CACHE STRING "1 = level-2 recovery harness + latch time-bound proof")
add_compile_definitions(SIL_DMA_L2R=${SIL_DMA_L2R})
message(STATUS "SiI3512: SIL_DMA_L2R = ${SIL_DMA_L2R}")

# v163: sustained-stream short rate vs FIFO threshold, + the no-reset-after-short oracle.
set(SIL_DMA_STREAM 0 CACHE STRING "1 = streaming short-rate sweep + no-reset oracle")
add_compile_definitions(SIL_DMA_STREAM=${SIL_DMA_STREAM})
message(STATUS "SiI3512: SIL_DMA_STREAM = ${SIL_DMA_STREAM}")

# v166: short rate AND cost vs the frozen-remain confirmation window (30/10/3/1 ms).
set(SIL_DMA_CONF 0 CACHE STRING "1 = confirmation-window sweep (rate + ms/short)")
add_compile_definitions(SIL_DMA_CONF=${SIL_DMA_CONF})
message(STATUS "SiI3512: SIL_DMA_CONF = ${SIL_DMA_CONF}")

# v169: poll-gap sweep -- is our own MMIO polling starving the DMA engine?
set(SIL_DMA_POLL 0 CACHE STRING "1 = completion-poll throttle sweep (bus-contention hypothesis)")
add_compile_definitions(SIL_DMA_POLL=${SIL_DMA_POLL})
message(STATUS "SiI3512: SIL_DMA_POLL = ${SIL_DMA_POLL}")

# v174: production-embedded chunk-size sweep -- the only valid regime (rule 9).
set(SIL_DMA_CSWEEP 0 CACHE STRING "1 = rotate DMA command size per request, count shorts per size")
add_compile_definitions(SIL_DMA_CSWEEP=${SIL_DMA_CSWEEP})
message(STATUS "SiI3512: SIL_DMA_CSWEEP = ${SIL_DMA_CSWEEP}")
message(STATUS "SiI3512: SIL_DMA_MAPTEST = ${SIL_DMA_MAPTEST}")
message(STATUS "SiI3512: SIL_DMA_BISECT = ${SIL_DMA_BISECT}")
message(STATUS "SiI3512: SIL_DMA_RELY = ${SIL_DMA_RELY}")
message(STATUS "SiI3512: SIL_HIGH_LBA = ${SIL_HIGH_LBA}")
message(STATUS "SiI3512: SIL_DMA_SWEEP = ${SIL_DMA_SWEEP}")
message(STATUS "SiI3512: SIL_DMA_MEASURE = ${SIL_DMA_MEASURE}")
message(STATUS "SiI3512: SIL_SELFTEST = ${SIL_SELFTEST}")
message(STATUS "SiI3512: SIL_LOG_LEVEL = ${SIL_LOG_LEVEL}")
# NOTE: no PAINT axis yet -- this driver has no framebuffer watchdog. When the USB2 screen painter
# is ported over (a log cannot be written by the thing whose death it reports), add SIL_PAINT here
# in the same one-place style, never as a per-source #define.

# Native PCI driver for the SiI3512 (LaCie 130823). Pipeline mirrors ../usb2-ehci:
# SHARED lib -> MakePEF -> Rez wrap as file type 'ndrv'. M2 adds the bring-up/
# command-engine sources and links the OS import libs.
add_library(SiI3512SATA SHARED
    src/sil3512_driver.c   # DriverDescription + DoDriverIO dispatch
    src/sil3512_os.c       # OS 9 glue: PCI enable, BAR5 map, DMA/PRD, handlers
    src/sil3512_dce.c      # the shared unit-table DCE repair (driver + probe + extension)
    src/sil3512_hw.c       # controller bring-up (register programming)
    src/sil3512_ata.c      # ATA command engine (IDENTIFY, READ/WRITE DMA)
    src/sil3512_scsi.c     # SCSI Manager 4.3 SIM + SCSI-to-ATA translation
    src/sil3512_disk.c)    # drive-queue + block I/O (resident-driver mount path)
# Export DoDriverIO + TheDriverDescription. A native driver must have DoDriverIO
# BOTH exported AND as the fragment `main` (confirmed by diffing Apple's shipping
# NVIDIA ndrv). We don't use -e (it drops the symbol from exports); instead the
# post-MakePEF patch step below points `main` at the DoDriverIO export.
set_target_properties(SiI3512SATA PROPERTIES
    LINK_FLAGS "-Wl,-bE:${CMAKE_CURRENT_SOURCE_DIR}/src/sil3512_driver.exp")

# CFM import libraries the OS glue calls into (all present in the toolchain),
# same set ../usb2-ehci links.
target_link_libraries(SiI3512SATA
    PCILib DriverServicesLib NameRegistryLib DriverLoaderLib InterfaceLib)

add_custom_command(OUTPUT SiI3512SATA.pef
    COMMAND ${MAKE_PEF} libSiI3512SATA.so -o SiI3512SATA.pef
    COMMAND /usr/bin/env python3 ${CMAKE_CURRENT_SOURCE_DIR}/patch-pef-main.py
            SiI3512SATA.pef DoDriverIO
    DEPENDS SiI3512SATA ${CMAKE_CURRENT_SOURCE_DIR}/patch-pef-main.py)

if (REZ_INCLUDE_PATH)
    set(REZ_INCLUDE_FLAG -I${REZ_INCLUDE_PATH})
endif()

add_custom_command(OUTPUT SiI3512SATA.ndrv
    COMMAND ${REZ} ${REZ_FLAGS} ${CMAKE_CURRENT_SOURCE_DIR}/sil3512.r
            ${REZ_INCLUDE_FLAG}
            -o SiI3512SATA.ndrv --cc SiI3512SATA.bin
            -t "ndrv" -c "????"
            --data SiI3512SATA.pef
    DEPENDS SiI3512SATA.pef)

add_custom_target(ndrv ALL DEPENDS SiI3512SATA.ndrv)

# ---- THE APP-LESS ACTIVATOR (v126). The PowerPC payload of the system extension: a small CFM
#      fragment shaped as a native driver (main == DoDriverIO, three exports) so the Device Manager can
#      own the resident copy. Mirrors usb2-ehci's BootMainActivate target, which is the shipped model.
#
# WHY IT IS A DRIVER AND NOT A PLAIN FRAGMENT. USB2 shipped the obvious version first -- a 68K INIT
# holding its CFM connection open forever -- and it is the boot-window crash family: an INIT's context
# does not survive boot, so the NM later calls into recycled memory (they watched the descriptor come
# back as Helvetica font bytes). InstallDriverFromMemory makes the Device Manager own the copy, which
# is why this target gets patch-pef-main.py exactly like the driver itself.
#
# It links NO driver sources except sil3512_dce.c -- the shared DCE repair, which is the entire reason
# that file was extracted from sil3512_os.c. The extension therefore carries ~none of the PCI/DMA/disk
# engine: it plants a vector, opens the ROM-claimed driver and mounts, and the driver does the rest.
add_library(SiI3512Activate SHARED
    resident/sil_activate.c
    src/sil3512_dce.c)
set_target_properties(SiI3512Activate PROPERTIES
    LINK_FLAGS "-Wl,-bE:${CMAKE_CURRENT_SOURCE_DIR}/resident/sil_activate_dm.exp")
target_include_directories(SiI3512Activate PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(SiI3512Activate
    NameRegistryLib InterfaceLib DriverLoaderLib DriverServicesLib)
add_custom_command(OUTPUT SiI3512Activate.pef
    COMMAND ${MAKE_PEF} libSiI3512Activate.so -o SiI3512Activate.pef
    COMMAND /usr/bin/env python3 ${CMAKE_CURRENT_SOURCE_DIR}/patch-pef-main.py
            SiI3512Activate.pef DoDriverIO
    DEPENDS SiI3512Activate ${CMAKE_CURRENT_SOURCE_DIR}/patch-pef-main.py)
add_custom_target(activate_pef ALL DEPENDS SiI3512Activate.pef)
