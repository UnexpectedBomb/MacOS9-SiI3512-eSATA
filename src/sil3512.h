/*
 * sil3512.h — shared driver state + prototypes for the SiI3512 NDRV.
 *
 * Split like ../usb2-ehci: sil3512_driver.c is the header-light dispatch
 * container; sil3512_os.c is the only file that pulls in the OS 9 driver
 * headers (PCI/NameRegistry/DriverServices); sil3512_hw.c is OS-independent
 * controller logic driving the registers in sil3512_regs.h.
 */
#ifndef SIL3512_H
#define SIL3512_H

#include "sil3512_regs.h"

typedef long OSStatus;

/* Layout-identical to the OS RegEntryID (struct { UInt32 contents[4]; }); kept
 * opaque here so only sil3512_os.c needs <NameRegistry.h>. Same trick the EHCI
 * driver uses for EHCIRegEntryID. */
typedef struct { UInt32 contents[4]; } SilRegEntryID;

typedef struct {
    UInt8         present;      /* device detected on this port (SStatus DET)   */
    UInt8         atapi;        /* 0 = ATA disk; ATAPI handling is later         */
    UInt8         lba48;        /* supports 48-bit LBA (from IDENTIFY)           */
    UInt8         oversize;     /* true capacity exceeds OS 9's 2 TB addressing  */
    UInt32        nSectors;     /* capacity in 512-byte sectors (clamped to 2 TB)*/
    char          model[41];    /* IDENTIFY model string (for SCSI INQUIRY)      */
} sil_port_state;

typedef struct {
    SilRegEntryID    node;              /* the card's Name Registry node          */
    volatile void   *bar5;              /* mapped MMIO register base              */
    UInt32           bar5cfg;           /* v53: init-time PCI config-0x24 BAR5 value (restore after a card reset) */
    UInt32           snapSeq;           /* v54: teardown diagnostic — `dm` &gSil.snapSeq in MacsBug at the crash */
    UInt32           snapCmd;           /* v54:   PCI config 0x04 (command) as-found at the last sil_pci_reassert */
    UInt32           snapBar;           /* v54:   PCI config 0x24 (BAR5) as-found                                */
    UInt32           snapPmcsr;         /* v54:   PMCSR as-found (0xFFFFFFFF if the card has no PM capability)    */
    UInt32           reinitCount;       /* v55: # of post-wake controller re-inits (dm right after snapPmcsr)    */
    UInt8            pmCap;             /* v54: PCI Power-Mgmt capability config offset (0 = none)                */
    UInt8            inited;
    UInt8            opened;
    UInt8            nPorts;            /* SIL3512_N_PORTS                        */
    sil_port_state   port[SIL3512_N_PORTS];
    /* ★ v81: per-port I/O-space taskfile base (BAR0/BAR2 logicals, e.g. 0xF2000440/0xF2000420).
     * Nonzero => tf_r8/tf_w8 use the I/O window; zero => legacy BAR5 memory window. The v80 probe
     * read ATA status 0x50 through BAR0+7 from the driver -- the I/O path is proven live. The gate
     * has only ever been observed killing the BAR5 taskfile window; rebasing onto the I/O window is
     * the fix-by-construction candidate, and the run itself answers gate-survival. */
    UInt32           ioTF[SIL3512_N_PORTS];
    UInt8            fifoCls, fifoRaw;   /* v91: FIFO cls actually programmed + the raw cache-line reg */
    UInt32           tfRefused;          /* v93: taskfile accesses refused because ACTIVE was set */
    UInt32           wedgeResets;        /* v82: engine-wedge COMRESETs (timeout path) -- the GC-stall count */
    /* ★★★★★ v94 -- THE TRANSFER MODE. kSilPort[].xfer_mode (0xB4/0xF4) has been in the register table
     * since M2 and was NEVER READ OR WRITTEN in 93 builds. sata_sil.c's sil_set_mode programs it per
     * port: bits[1:0] = device 0's mode, bits[5:4] = device 1's, where 0 = PIO0/1/2, 1 = PIO3/4,
     * 2 = MDMA, 3 = UDMA. Left as the card's FCode set it, the port can be in a PIO mode while we arm
     * the bus-master engine -- which delivers SOME data, truncates at a non-deterministic point, and
     * reports IRQ|ACTIVE with bytes remaining. That is the v92/v93 signature exactly, and it is why
     * 1 sector (one DRQ block) always worked while 8 never did, and why PIO of the SAME 8 sectors
     * succeeded: PIO is the mode the port was actually in. */
    UInt8            xferAsFound;        /* xfer_mode as the FCode left it (the smoking gun, logged)  */
    UInt8            xferNow;            /* what we programmed it to                                  */
    UInt32           lastBmSt;           /* last DMA's final BMDMA status                             */
    UInt32           lastDmaAddr;        /* last DMA's engine address (bar5+0x20)                     */
    UInt32           lastDmaRemain;      /* last DMA's bytes-remaining (bar5+0x24, bit31 = EOT)       */
    UInt32           sfisBefore[SIL3512_N_PORTS];  /* v153: sfis_cfg as found when the quirk ran   */
    UInt32           sfisAfter[SIL3512_N_PORTS];   /* v153: and the READBACK, so it is provable     */
    UInt32           dmaShorts;          /* short-transfer failures                                   */
    UInt32           pioFallbacks;       /* reads served by the PIO fallback instead of DMA            */
    UInt32           shortWithIrq;       /* v163: failures WITH IRQ set (device finished; FIFO overran) */
    UInt32           timeoutNoIrq;       /* v163: failures with NO IRQ (device genuinely stalled)       */
    UInt32           shortRemZero;       /* v167: shorts whose byte-count was ZERO = PHANTOM (data all in) */
    UInt32           shortRemNonZero;    /* v167: shorts with bytes genuinely outstanding = REAL truncation */
    UInt32           shortRemSum;        /* v167: sum of outstanding bytes (capped per event) -> mean       */
    /* v177: does BMDMA2's COMPLETE bit -- the signal sata_sil.c's ISR uses -- agree with our 8-bit
     * SFF completion test? b2RefOnly > 0 would mean the reference calls a transfer DONE that we call
     * SHORT, i.e. we have been reading the weaker signal. Prerequisite for interrupt completion. */
    UInt32           b2Agree, b2WeOnly, b2RefOnly, b2NeitherDone;
    UInt32           b2Active, b2Error, b2SataIrq, b2Bogus;
    /* v178: the patience experiment. drainResumed/drainResumeSumMs give the MEAN extra wait a starved
     * engine needed to finish; drainGaveUp counts the ones that never did. If resumed >> gaveUp and
     * the mean is small, waiting is strictly cheaper than the ~46 ms abort we have been paying. */
    UInt32           drainWaited, drainResumed, drainGaveUp;
    UInt32           drainResumeSumMs, drainResumeMaxMs, drainGaveUpSumMs;
    /* ★★★★★★★ v183 -- FIFO OCCUPANCY SAMPLED AT THE MOMENT OF A SHORT. THE MEASUREMENT THAT ENDS THE
     * ARGUMENT. v167, v177, v178 and v179 all reasoned about where the missing ~4,957 bytes were, from
     * inference over correlated bits, and one of those inferences (v177 -> v178's patience) cost a
     * whole build and was flat wrong. Register 0x40 bits[24:16] is a LIVE FIFO BYTE COUNT -- "0x000
     * indicates empty, 0x100 indicates a full FIFO with 256 bytes" -- and in 182 builds nobody read it.
     * ⚠ AND THE HEADLINE FROM THE DATASHEET: THE FIFO IS ONLY 256 BYTES. We push 12,288-byte chunks
     * through it. At SATA-150 that is ~1.7 us of bus-grant latency the card can absorb before it loses
     * data, which is nothing against a second bus master and 1.05 us MMIO. That is very likely the whole
     * truncation story, and this counter set is how we confirm or kill it.
     * READING THE RESULT: FULL at the short => the card held data it could not drain, i.e. a PCI-side
     * starvation and the 256-byte ceiling is the cause. EMPTY => the bytes never arrived from the drive
     * and the fault is SATA-side, not PCI-side. Those two demand opposite fixes, which is exactly why
     * guessing has been expensive. */
    UInt32           fifoSamples, fifoSum, fifoMax, fifoMin, fifoFull, fifoEmpty;
} sil_softc;

/* single controller instance (one card); generalise to a list if needed later */
extern sil_softc gSil;

/* --- sil3512_os.c (OS 9 glue) --- */
OSStatus sil_os_initialize(void *initInfo);   /* from DoDriverIO kInitializeCommand */
OSStatus sil_os_init_stash(void *initInfo);   /* v69: kInitialize -- stash init info only (boot-safe) */
OSStatus sil_os_open_bringup(void *openPB);   /* v69/v74: kOpen -- bring-up + AddDrive; openPB = the open
                                               * ParamBlock (its ioParam.ioRefNum is the TRUE refNum; the
                                               * USL passes NO refNum in DriverInitInfo at kInitialize) */
/* v71: finish the parcel-claimed unit-table entry's dispatch chain (DCE+0x1E) so the driver can be
 * OPENED at all -- the v64/v69 garbage-UPP crash. Idempotent, latches on success; safe to call from
 * kInitialize. sil_dce_arm_retry() schedules a post-boot task-level retry (the USL registers the
 * unit entry only AFTER kInitialize returns). See the long note in sil3512_os.c. */
void     sil_os_fix_native_dce(void);
void     sil_dce_arm_retry(void);
/* v72: the shared unit-table repair. v71 proved the in-driver call can never fire (the Device
 * Manager dispatches every command through the very fragMain that is broken), so the walk now takes
 * its TARGET as a parameter and the HOST APP drives it with the healthy fragMain that
 * GetDriverForDevice hands back. Compiled into both the driver and the app -- one implementation. */
typedef struct {
    long          found;    /* unit entries whose driver name is ours            */
    long          planted;  /* entries actually patched                          */
    unsigned long dce;      /* first matching DCE                                */
    unsigned long before;   /* its dCtlWindow before the plant (the broken vector)*/
    unsigned long after;    /* its dCtlWindow after  (our RoutineDescriptor)     */
    /* ★★★★★ v127 -- THE DRIVER'S OWN refNum, read from the matched DCE's dCtlRefNum (+0x18). Added
     * because the node's 'driver-ref' property IS NOT TRUSTWORTHY once anything else installs onto the
     * same Name Registry node: the activator extension's InstallDriverFromMemory OVERWROTE it with the
     * activator's refNum (-74 over -52), so the extension opened ITSELF and the drive never mounted.
     * The unit-table walk matches on the DRIVER NAME, so this value cannot be confused that way.
     * Offset verified against v125b's hardware DCE dump: dCtlDriver(+0), dCtlFlags(+4) and
     * dCtlWindow(+0x1E) all cross-check, and +0x18 read 0xFFCC = -52. */
    short         refNum;   /* dCtlRefNum of the first matching entry, 0 if none  */
} sil_dce_result;
int      sil_dce_plant(void *tvector, sil_dce_result *out);
/* v72: 'Si3I' Gestalt, published by kInitialize. Its PRESENCE is the only direct evidence that the
 * driver's code ever ran; v71 had to infer that from openCount and missing logs. */
#define kSilInitGestalt   'Si3I'
/* v73: kOpen progress beacon, (step<<16)|err. Exists because v72's bring-up died at its FIRST call
 * and wrote no log at all -- the driver log is only opened later, inside sil_disk_scan_and_add.
 * steps: 1 entered, 2 stashed node rejected (trying fresh find), 3 bring-up failed, 4 PCI+BAR5 ok,
 *        5 hc_init failed, 6 controller+link up, 7 scan/AddDrive failed, 9 fully up. */
#define kSilOpenGestalt   'Si3O'
/* v74: ONE version string for the driver (banner). The v73 run's driver log still said "v71" --
 * the same drift disease the app had. steps 8 (no plausible refNum) added to the beacon. */
#define SIL_DRIVER_VER    "v183fifo"
/* ★★★ v110 -- A NUMERIC VERSION THAT THE HEALTH BLOCK ACTUALLY REPORTS. gHealth.ver was hard-coded to
 * the literal 104 in v104 and never bumped, so a v109 driver still reported 104 -- and when a MacsBug
 * dump of the health block arrived, I COULD NOT TELL WHICH BUILD HAD PRODUCED IT. The struct had grown
 * a csCode tail in v109, so the same bytes were consistent with two different layouts and the run's
 * central question stayed unanswered. ⚠ BUMP BOTH OF THESE TOGETHER. An instrument that cannot
 * identify its own build is only as trustworthy as my memory of what the user installed. */
#define SIL_DRIVER_VERNUM 183
typedef struct { UInt32 cfgReg, space, phys, logical; } SilBarInfo;   /* v79 */
long     sil_bar_table(void *nodeArg, SilBarInfo *out, long maxOut);  /* v79: all BARs' pairings */
OSStatus sil_bringup(void *regEntryID);       /* enable+map+PRD (no reset); RegEntryIDPtr */
OSStatus sil_find_node(void *outRegEntryID);  /* find node by vendor/device ID; RegEntryIDPtr */
OSStatus sil_os_open(void);
OSStatus sil_os_close(void);
OSStatus sil_os_finalize(void);
void     sil_delay_ms(UInt32 ms);            /* ⚠ 16.7 ms GRANULARITY (Delay); TASK LEVEL ONLY */
extern UInt32 gSilShortConfirmUs;            /* v166: short-confirm window, see sil3512_ata.c */
extern UInt32 gSilPollGapUs;                 /* v169: CPU-only gap between completion polls */
extern UInt32 gSilDrainPatienceUs;           /* v178: patience once BMDMA2.COMPLETE is set */
void     sil_spin_ms(UInt32 ms);             /* v159: bounded Microseconds spin; legal at ANY level */
UInt32   sil_usec_now(void);                 /* v98: wrapping microsecond counter; use DIFFERENCES */
/* v113: CurrentExecutionLevel(). 0 = kTaskLevel. Anything else means this driver MUST NOT SPIN -- its
 * tf_wait poll has a 600 ms budget, which below task level stops the machine outright (no fault, so no
 * MacsBug; no VBL, so no cursor). See the long note at the definition. */
UInt32   sil_exec_level(void);
/* ★ v114: 1 while servicing a request that arrived BELOW task level. Shortens the taskfile wait budget
 * (600 ms -> 10 ms) and forbids every recovery path, because those reach Delay(), which is task level
 * only. Set per-op by disk_io; read by sil3512_ata.c. */
extern UInt32 gSilIntLevel;      /* 0 = task, 1 = interrupt (10 ms), 2 = deferred task (100 ms) */
/* ★ v115: deferred-task completion (sil3512_os.c). sil_defer_request() stashes an ASYNC request that
 * arrived below task level, installs a Deferred Task and returns 1; the task later performs the
 * transfer with INTERRUPTS ENABLED and calls IOCommandIsComplete. gSilDeferred tells the DoDriverIO
 * epilogue not to complete the command itself. gSilInDeferred is 1 while the task is running, so
 * disk_io serves inline instead of trying to defer again. */
void     sil_defer_init(void);
int      sil_defer_request(void *pb, int isWrite, void *cmdID);
extern UInt32 gSilInDeferred, gSilDeferred, gSilDeferQueued, gSilDeferBusyDrops;
UInt16   sil_pci_reassert(void);              /* v52/v53/v54: snapshot + wake(D0) + re-establish PCI decode; returns cmd pre-value */
void     sil_pci_snapshot(void);              /* v57: pure config-space capture -> snap* fields (NO MMIO, never bus-errors) */
UInt32   sil_remount_recover(void);           /* v57: one-shot pre-mount full recovery (wake/decode/BAR/re-map/re-init); returns findings mask */
UInt16   sil_pci_cmd_read(void);              /* v80: config cmd reg (I/O-probe arm check)  */
UInt8    sil_pci_cacheline(void);             /* raw PCI cache-line reg (dwords)  */
UInt8    sil_pci_set_cacheline(UInt8 dwords); /* v94: write PCI cfg 0x0C; returns the READBACK */
UInt16   sil_pci_status(void);                /* v95: PCI cfg 0x06 -- why a bus master stopped early */
void     sil_pci_status_clear(UInt16 bits);   /* v95: W1C the latched error bits                    */
UInt8    sil_pci_latency(void);               /* v95: PCI cfg 0x0D master latency timer              */
UInt8    sil_pci_set_latency(UInt8 clocks);   /* v95: write it; returns the READBACK                 */
/* wire a client buffer + build the PRD table; pair with sil_dma_complete */
int      sil_dma_prepare(void *buf, UInt32 len, int isWrite,
                         UInt32 *prdPhysOut, void **cookieOut);
void     sil_dma_complete(void *cookie, UInt32 len);
UInt8   *sil_stage_buf(void);                 /* v88: wired, page-aligned, contiguous DMA staging  */
UInt32   sil_stage_bytes(void);
UInt32   sil_stage_segs(void);                /* 1 = contiguous (required for the 1-entry PRD)     */
UInt32   sil_stage_phys(void);
UInt32   sil_dma_max_sectors(void);           /* max sectors one PRD table covers */

/* --- sil3512_hw.c (controller bring-up; OS-independent) --- */
/* v89: phase trace for the DMA engine. Implemented in sil3512_disk.c (which owns the log); called
 * from sil3512_ata.c only while gDmaVerbose is set, i.e. during the size ladder in the SAFE scan
 * context. Each line is flushed, so the LAST line before a fault names the exact phase that died. */
extern int gDmaVerbose;
void     sil_dbg(const char *tag, unsigned long v);
OSStatus sil_hc_init(sil_softc *sc);          /* per-port FIFO/quirk/link-up      */
/* ★ v94: the two knobs the 2x2 matrix sweeps. gSilXferMode 0..3 = program that mode (3 = UDMA),
 * 0xFF = leave the register exactly as found. gSilFifoCfg nonzero = write it verbatim, 0 = derive
 * from the PCI cache-line register (the v91 behaviour, which yielded 0x0101 from a raw CLS of 1).
 * sil_program_port_cfg re-applies BOTH -- call it after any COMRESET, which may clear them. */
extern UInt32 gSilXferMode;
extern UInt32 gSilFifoCfg;
void     sil_program_port_cfg(sil_softc *sc, int port);
/* ★★★★★ v96 -- THE PER-COMMAND SECTOR CAP, which is the actual fix for the whole 30-build hunt.
 * v95 MEASURED the root cause: the truncation ceiling scales monotonically with the PCI latency
 * timer (0 -> 2556 bytes, 16(as found) -> ~3300, 32 -> 3324, 128 -> 4096 complete and ~7800 at a
 * 16-block request). The SATA link (150 MB/s at Gen1) is simply faster than this card can drain to
 * a shared 33 MHz PCI bus, so the FIFO overruns on any command long enough to outlast the card's
 * bus-hold budget -- and how far it gets depends on who else is using the bus, which is why the stop
 * offset was always random inside a band. It is not a bug we can fix; it is a hardware limit we must
 * stay under. Linux reached the same conclusion for this exact chip family and shipped the same
 * remedy: sata_sil.c's sil_dev_config() sets dev->max_sectors = 15. 15 sectors = 7680 bytes, and our
 * independently measured ceiling at latency 128 was 7164-7932 bytes. Same number, from hardware, 20
 * years apart. So: cap the per-COMMAND transfer, which lets the FIFO drain between commands, and let
 * disk_rw's existing chunk loop stitch large File Manager requests together. */
extern UInt32 gSilMaxSect;
int      sil_port_linkup(sil_softc *sc, int port);   /* COMRESET + wait DET==3    */
/* ★ v101: is the medium THERE, right now, per SStatus? Use this instead of softc.port[].present for
 * any absence decision -- the cached flag can be zeroed by a transfer-level COMRESET, which stranded
 * the whole volume at offLinErr in v100. Asking also repairs the cache, so a stale 0 cannot persist. */
int      sil_port_ready(sil_softc *sc, int port);
UInt32   sil_scr_read(sil_softc *sc, int port, UInt32 scrOff);
void     sil_scr_write(sil_softc *sc, int port, UInt32 scrOff, UInt32 val);

/* --- sil3512_ata.c (ATA command engine; OS-independent) --- */
int      sil_ata_identify(sil_softc *sc, int port, UInt16 *id256);
int      sil_ata_read_pio(sil_softc *sc, int port, UInt32 lba, UInt16 count, UInt8 *buf); /* v93 */
int      sil_ata_write_pio(sil_softc *sc, int port, UInt32 lba, UInt16 count, const UInt8 *buf); /* v97 */
/* ★★★★★ v97 -- PIO IS THE DEFAULT TRANSFER PATH. Not a fallback, the default, in both directions.
 * The case for it is now entirely evidence-based:
 *   - PIO is PROVEN BYTE-CORRECT: v96's oracle read the HFS+ volume header by PIO and by DMA and
 *     compared all 512 bytes -- IDENTICAL -- and Phase B repeated that on 6144-byte transfers.
 *   - PIO has NEVER truncated. Not once, at any size, in any run.
 *   - Bus-master DMA on this card in this machine is MARGINAL AT EVERY MULTI-SECTOR SIZE: v96 Phase B
 *     measured 5/6 at 8 sectors, 6/6 at 12, 1/6 at 15, 0/6 at 16 and 24 -- and the ladder then failed
 *     the same 12-sector chunk twice in a row. Some of that noise was our own log write in the
 *     command-to-START gap (fixed this build), but "some" is not "all", and shipping a storage driver
 *     on a transfer path that fails a sixth of the time is not defensible at any speed.
 *   - Cost: roughly 1-4 MB/s instead of DMA's potential. A correct volume at 2 MB/s beats an
 *     unreliable one at 10, and the user has already seen the DMA path drag (v74's transfer lag).
 * DMA stays fully built and one flag away, so re-enabling it is a measurement, not a rewrite. The
 * proper long-term fix is interrupt-driven completion, which this driver has always deferred. */
extern int gSilUsePio;
void     sil_ata_string(char *dst, const UInt16 *id256, int firstWord, int wordCount);
void     sil_ata_parse_identify(sil_port_state *ps, const UInt16 *id256);
int      sil_ata_rw_dma(sil_softc *sc, int port, UInt32 lba, UInt16 count,
                        UInt32 prdPhys, int isWrite);

/* --- sil3512_scsi.c (SCSI Manager 4.3 SIM + SATL; OS glue) --- */
OSStatus sil_scsi_register(void);

/* --- sil3512_disk.c (drive-queue + block I/O; resident-driver path) --- */
OSStatus sil_disk_scan_and_add(short refNum);   /* AddDrive HFS partitions (kOpen path) */
/* v108: release the driver log file and silence all logging. Called from kClose/kFinalize -- the boot
 * volume is being unmounted at that point and we were holding a file open on it. Idempotent. */
void     sil_disk_shutdown(void);
/* ★ v122: re-scan both ports and REBIND the existing drive-queue entries to whatever is found, so a
 * drive can be moved between ports (or attached after boot) without rebooting. The port scan otherwise
 * happens only inside kOpen, and the v96 stale-instance guard prevents a second install -- which is
 * exactly why port 1 looked unsupported. Returns controlErr if any registered drive still has a live
 * link (nothing to do, and the only way this could disturb a mounted volume), offLinErr if nothing was
 * found. Issue it from an application with PBControl csCode kSilRescanControl; csParam comes back as
 * [0]=partitions found, [1]=drives rebound, [2]=port0 present, [3]=port1 present. */
#define kSilRescanControl 21000
OSStatus sil_disk_rescan(short refNum);
long     sil_disk_drive_count(void);            /* v74: how many drives AddDrive'd (beacon step 9 payload) */
OSStatus sil_disk_read(void *pb);               /* kRead:  ParmBlkPtr                    */
OSStatus sil_disk_write(void *pb);              /* kWrite: ParmBlkPtr                    */
OSStatus sil_disk_status(void *pb);             /* kStatus  (logs csCode)                */
OSStatus sil_disk_control(void *pb);            /* kControl (logs csCode)                */
UInt16   sil_scsi_busid(void);         /* XPT-assigned bus number after register  */
extern int gSilWriteEnabled;           /* 0 = WRITE(10) refused (data-safety lock) */

#endif /* SIL3512_H */
