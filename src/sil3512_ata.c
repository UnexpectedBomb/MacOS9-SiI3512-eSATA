/*
 * sil3512_ata.c — ATA command engine (Milestone 3), OS-independent.
 *
 * Drives the per-port taskfile + BMDMA registers (offsets in sil3512_regs.h):
 *   - IDENTIFY DEVICE via PIO (to learn model, LBA48, capacity)
 *   - READ/WRITE via bus-master DMA against a caller-supplied PRD table
 *
 * The SCSI-to-ATA translation layer (sil3512_scsi.c) calls these; the PRD table
 * and buffer wiring are built by the OS layer (sil3512_os.c), which owns
 * LockMemory/GetPhysical. Runtime is untested until hardware bring-up (M5);
 * this milestone delivers the register-level logic and a clean compile.
 *
 * NOTE(hw): the whole engine here is polled. Interrupt-driven completion (using
 * the per-port IRQ unmasked in M2) is the M4/M5 refinement; polling keeps M3
 * self-contained and verifiable step by step on hardware.
 */
#include "sil3512.h"

/* ★ v84: TASKFILE-ACCESS BEACON. Every fault this project has taken is a taskfile access, but we
 * have never known WHICH one (entry ready-poll / register setup / command write / completion status).
 * gTfSite is set immediately before each access class and stashed by the pre-op capture, so a fault
 * names its own site in the next log. Pure store to a global -- costs nothing, cannot fault. */
UInt32 gTfSite = 0;
#define TF_SITE(n)  (gTfSite = (n))

/* ★★★ v97 -- BOUNDED TASKFILE WAITS. These were 5000 ms, and that is a hang generator: tf_r8 returns
 * 0xFF when it refuses an access over a live DMA (v93's safety net), 0xFF has BSY set, so a refused
 * taskfile makes wait_not_busy/wait_drq burn the FULL timeout and then fail -- FIVE SECONDS per
 * sector, per attempt, with the File Manager free to retry. Two runs have now "hung indefinitely" at
 * PBMountVol, and unbounded patience inside a File Manager call is how a slow path becomes an
 * apparent lockup. 600 ms is far beyond any real ATA response (a spec-legal device asserts DRQ in
 * microseconds; the 20 s IDENTIFY patience for SSD garbage-collection stalls is kept separately at
 * its own call site) and it keeps a worst-case 12-sector PIO request inside ~7 s instead of 60. */
#define SIL_TF_WAIT_MS  600UL      /* v98: and this is now REAL ms, not 600 ticks = 10 s */
/* ★★★★★ v114 -- THE WAIT BUDGET IS NOW EXECUTION-LEVEL AWARE, because 600 ms of spinning is the
 * difference between a slow driver and a dead machine.
 * MEASURED: the health block caught the OS delivering a File Manager write at execution level 6
 * (kHardwareInterruptLevel), and it recorded the previous op as ONE BLOCK IN 222 MICROSECONDS. So a
 * small transfer at interrupt level is entirely affordable -- 222 us of blocked interrupts is nothing.
 * What kills the machine is the TIMEOUT PATH: if the device is slow or absent, tf_wait spins for the
 * full 600 ms with interrupts blocked, the VBL stops, the cursor freezes and nothing faults, so MacsBug
 * is never entered. That is precisely the grey screen with no cursor.
 * ⇒ So do the work, but bound it to something that cannot wedge the machine: 10 ms at interrupt level.
 * A healthy op finishes in a few hundred microseconds and never notices; a sick one gives up 60x
 * sooner and returns an honest error. Task level keeps the full 600 ms. */
#define SIL_TF_WAIT_INT_MS  10UL
UInt32 gSilIntLevel = 0;           /* set per-op by disk_io from CurrentExecutionLevel() */
UInt32 gRecovAtLvl2 = 0;           /* v159: recoveries COMPLETED at deferred level -- the proof the
                                    * L2R harness reads; production leaves it as a health telltale */
/* ★★★★★ v166 -- THE FROZEN-REMAIN CONFIRMATION WINDOW WAS 30 ms, AND IT IS MOST OF WHAT A SHORT
 * COSTS. v164 measured a short at ~40 ms (1604 ms / 40 shorts, identical across four FIFO cells).
 * Chasing that into the code: ~30 ms of it is THIS window, and the comment three lines above its own
 * use says a mid-drain race "would resolve in microseconds". A 12 KB chunk drains in ~0.3 ms at
 * realistic 33 MHz PCI rates, so 30 ms was ~100x more patience than the condition needs -- paid
 * 3,117 times in a single 547 MB copy (v162 census). The COMRESET I was about to redesign is only
 * ~10 ms of the 40.
 * ⚠ THE FAILURE MODE OF CUTTING IT IS SLOWNESS, NOT WRONGNESS: too tight a window declares a short
 * on a transfer that would have completed, and the armed PIO fallback then serves that chunk
 * correctly (byte-verified across v128-v158). So the SHORT RATE ITSELF is the self-check -- if it
 * climbs above the 7% v162 measured, the window is too tight. The v166 sweep measures exactly that. */
/* ★★★★★ v167 -- BACK TO 30 ms. v166's 3 ms was a MEASURED REGRESSION, and the reason my own
 * self-check missed it matters more than the number. I cut the window and said "the short rate is
 * its own self-check" -- then measured the rate ONLY in the cap/2 region, which was ALREADY
 * SATURATED at 42%. A change that manufactures extra shorts had no headroom to show itself there.
 * Production had headroom, and the census says what happened: 7.0% -> 23.3%, per-chunk overhead
 * 3.2 -> 6.7 ms (WORSE), and rejCount 0 -> 1 -- a real disk error, the first since v153b.
 * ⇒ RULE: a self-check must be measured where the metric CAN move. A saturated regime is not a
 * control, it is a blindfold. The production regime was the only valid place to test this. */
UInt32 gSilShortConfirmUs = 30000UL;  /* v167: 30 ms restored (v166's 3 ms tripled the short rate) */
/* ★★★★★ v179 -- PATIENCE IS OFF, AND THE MEASUREMENT THAT KILLED IT WAS UNAMBIGUOUS.
 * v178 waited for every starved drain that had BMDMA2.COMPLETE set. Result:
 *     entered the patience path = 525    RESUMED = 0    gave up = 525    mean wasted wait = 192 ms
 * NOT ONE of 525 ever finished. 525 x 192 ms is ~100 seconds of pure waiting added to a single copy,
 * which is exactly the "VERY slow" the user reported.
 * ⇒ SO v167 WAS RIGHT AND MY v177 INFERENCE WAS WRONG. The v177 table was factually correct -- 768 of
 * 770 shorts did have COMPLETE set -- but I read "COMPLETE" as "nearly finished" when it actually
 * means only "the DEVICE has delivered its side". An engine still holding bytes after that is a REAL
 * host-side wedge that never self-clears; the COMRESET is not overhead, it is the only exit.
 * ⚠⚠ AND THIS IS THE CRITICAL FINDING FOR THE INTERRUPT MILESTONE, so it must not be lost: COMPLETE
 * IS NOT A SAFE COMPLETION SIGNAL. An ISR that completed a command on COMPLETE alone -- which is what
 * the reference's ISR triggers on -- would hand the File Manager buffers that are short by ~4,900
 * bytes, silently. Any interrupt-driven completion we build MUST still verify the drain (ACTIVE clear
 * / remain == 0) before completing. That means the interrupt saves us the POLLING, not the DETECTION
 * -- and v170's gap sweep already measured polling as costing nothing (0 us was the fastest of four).
 * ⇒ Interrupt-driven completion is therefore NOT expected to fix the copy case. Recorded here rather
 * than discovered again in three builds' time. */
UInt32 gSilDrainPatienceUs = 0UL;     /* v179: OFF -- 0/525 starved drains ever resumed */
/* ★★★★★ v169 -- WE HAVE BEEN STEALING THE BUS FROM OUR OWN DMA ENGINE.
 * The completion poll below reads BMDMA status in a TIGHT, UNTHROTTLED loop -- and this project
 * measured its own MMIO cost at 1.05 us per access, which is not CPU time but a PCI TRANSACTION
 * occupying the very bus the card is bus-mastering over. A 12 KB chunk at 40 MB/s takes ~307 us, so
 * we issue ~293 competing PCI reads DURING each transfer. Every one forces the bus-mastering engine
 * to arbitrate again, and when it loses often enough its FIFO overruns -- which is precisely the
 * IRQ|ACTIVE + bytes-outstanding signature v167 proved is REAL truncation (mean 4,977 of 12,288
 * bytes lost). We were not observing the truncation; we were partly CAUSING it.
 * THREE THINGS SAY SO, AND TWO OF THEM ARE OURS:
 *   1. Linux sata_sil, OS X and FirmTek all use INTERRUPT-driven completion: ZERO polls during a
 *      transfer. That is the whole difference between their tens of MB/s and our 1.3.
 *   2. OUR OWN USB2 EHCI DRIVER sustains 25-35 MB/s of bus-master DMA on the SAME 33 MHz bus,
 *      because EHCI is descriptor/interrupt-driven and never polls a live transfer. So "the 33 MHz
 *      bus cannot absorb it" -- my v168 conclusion -- is refuted by hardware we built ourselves.
 *   3. QuickBench's 69 MB/s at 512 KB is arithmetically IMPOSSIBLE against a 7% short rate (a 1 MB
 *      read is 85 chunks; 6 shorts x 40 ms is a 239 ms floor = 4.2 MB/s max). Those numbers were the
 *      File Manager CACHE, not our driver, and I cited them as the transport ceiling. Wrong.
 * ⇒ gSilPollGapUs inserts a CPU-ONLY wait between status reads (Microseconds reads the CPU timebase;
 * it costs no PCI transaction). A 50 us gap cuts our in-transfer bus traffic by ~50x. The only cost
 * is up to one gap of completion latency per chunk -- microseconds against a 40 ms short. */
/* ★ v170 -- REFUTED BY ITS OWN SWEEP, AND CHEAPLY. v169 measured {0,10,50,200} us in the mapped
 * region: 400/400 chunks clean at EVERY gap, and throughput fell MONOTONICALLY 75 -> 66 -> 55 -> 45
 * MB/s. So the poll costs completion latency and buys nothing: our MMIO traffic was NOT starving the
 * engine. The knob stays (zero cost at 0, and it is the only way to re-test cheaply) but ships OFF.
 * ⚠ WHAT THE SWEEP FOUND INSTEAD IS THE REAL HEADLINE: 75 MB/s with a 0% SHORT RATE, sustained over
 * 400 chunks. The transport is capable. Every "physical ceiling" claim I made is dead. */
UInt32 gSilPollGapUs = 0UL;           /* v170: OFF -- v169 proved the gap only costs latency */
/* v115: 0 = task level (600 ms), 1 = hardware interrupt (10 ms -- must not block the VBL),
 * 2 = DEFERRED TASK, where interrupts are ENABLED, so a real transfer is affordable (100 ms). */
#define SIL_TF_WAIT_DEF_MS  100UL
#define TF_WAIT_MS  (gSilIntLevel == 0 ? SIL_TF_WAIT_MS \
                   : gSilIntLevel == 2 ? SIL_TF_WAIT_DEF_MS : SIL_TF_WAIT_INT_MS)

/* taskfile byte access relative to a port's tf base.
 * ★ v81: prefer the I/O-space window (BAR0/BAR2, sc->ioTF) over the BAR5 memory window. Every
 * taskfile fault this project has ever taken -- v50-era, v74-boot2 through v80 -- was a READ of the
 * BAR5 taskfile block; the SCR/BMDMA/global blocks in the same BAR never faulted once, and the v80
 * probe read ATA status 0x50 through the I/O window from this driver. Same sil_r8/sil_w8 accessors
 * (byte access needs no swap; keeps the eieio discipline), different base. Falls back to BAR5 if
 * the I/O base is unavailable (unmapped aperture / bit0 refused). */
/* ★★★★★ v93 -- THE CRASH IS STRUCTURALLY IMPOSSIBLE FROM HERE ON.
 * The v92 capture proved the mechanism beyond doubt: at the stall bmdma-st = 0x05, i.e. IRQ AND
 * ACTIVE together, and the very next instruction -- a taskfile STATUS read -- took the bus error.
 * Even writing 0 to both engine control registers first does NOT clear ACTIVE. This is sata_sil.c's
 * erratum exactly: "the controller will not give us access to the taskfile registers while a DMA is
 * in progress." So every taskfile access now checks the engine first, using the BMDMA status byte in
 * the global block -- the one region that has never faulted once, in any build, in any run.
 * Refusing costs one safe MMIO read per access and turns a machine-killing bus error into an honest
 * 0xFF/no-op that our callers already treat as an error. This is a SAFETY NET, not a workaround: in
 * healthy operation ACTIVE is clear at every one of these sites, so it never fires. */
static int tf_blocked(sil_softc *sc, int port)
{
    UInt8 bs = sil_r8(sc->bar5, kSilPort[port].bmdma + SIL_BMDMA_STATUS);
    if (bs & SIL_BMDMA_ACTIVE) { sc->tfRefused++; return 1; }
    return 0;
}
static UInt8 tf_r8(sil_softc *sc, int port, UInt32 reg)
{
    if (tf_blocked(sc, port)) return 0xFF;          /* never touch the taskfile over a live DMA */
    if (sc->ioTF[port])
        return sil_r8((volatile void *)sc->ioTF[port], reg);
    return sil_r8(sc->bar5, kSilPort[port].tf + reg);
}
static void tf_w8(sil_softc *sc, int port, UInt32 reg, UInt8 v)
{
    if (tf_blocked(sc, port)) return;
    if (sc->ioTF[port])
        { sil_w8((volatile void *)sc->ioTF[port], reg, v); return; }
    sil_w8(sc->bar5, kSilPort[port].tf + reg, v);
}

/* ★★★★★ v98 -- THE DATA-PATH WAIT, ON A REAL CLOCK. This is the hang.
 * These loops used sil_delay_ms(1) as their poll delay, and that is Delay(1) = ONE 60 Hz TICK =
 * ~16.7 ms. So every "ms" in the old timeouts was really 16.7 ms, and -- far worse -- any poll that
 * missed DRQ on its first status read paid 16.7 ms of dead time for a signal that arrives in
 * MICROSECONDS. A sequential PIO read of a 112 GiB HFS+ volume's metadata touches thousands of
 * sectors; a 16.7 ms stall on even a fraction of them is minutes of apparent lockup. That is v95,
 * v96 and v97's "indefinite hang" -- and it is also why v94 did NOT hang: its byte-swapped data made
 * the mounter give up after a handful of reads, so the cost never accumulated.
 * A polled driver's data path wants a TIGHT SPIN with a wall-clock deadline: no yielding, no tick
 * granularity. The clock is only consulted every 64 polls so Microseconds() overhead stays negligible
 * against the status reads themselves. Unsigned subtraction handles the counter wrap correctly. */
static int tf_wait(sil_softc *sc, int port, UInt8 mask, UInt8 want, UInt32 usec)
{
    UInt32 t0 = sil_usec_now(), spins = 0;
    for (;;) {
        UInt8 st = tf_r8(sc, port, SIL_TF_STATUS);
        if (st & SIL_ATA_ERR) return 0;
        if ((st & mask) == want) return 1;
        if (++spins >= 64) {
            spins = 0;
            if ((UInt32)(sil_usec_now() - t0) > usec) return 0;
        }
    }
}

/* Spin until BSY clears (or timeout). Returns 1 on ready, 0 on timeout.
 * ⚠ `ms` is now REAL milliseconds, not ticks-pretending-to-be-milliseconds. */
static int wait_not_busy(sil_softc *sc, int port, UInt32 ms)
{
    return tf_wait(sc, port, SIL_ATA_BSY, 0, ms * 1000UL);
}

/* ★★★★★ v124 -- "NOT BUSY" IS NOT "READY", AND THAT IS WHY A RE-SCAN COULD NOT IDENTIFY THE DRIVE.
 * The v123 instrument named the step exactly: "link up, but the device would NOT answer IDENTIFY".
 * Mechanism: sil_port_linkup returns as soon as SStatus DET reads 3, which is when the PHY has linked
 * -- NOT when the device has finished its own reset. Immediately afterwards the taskfile reads either
 * 0x00 (nothing driving it yet) or 0x7F (the floating-bus pattern this project has measured on an empty
 * port), and BOTH OF THOSE HAVE BSY CLEAR. So wait_not_busy() returns success instantly, IDENTIFY is
 * written into a device that is not listening, and the wait_drq() after it times out.
 * ⇒ WHY IT ONLY EVER FAILED ON A RESCAN: on a cold boot the whole remainder of the boot elapses between
 * link-up and IDENTIFY, so the device is genuinely ready by the time we ask. On a rescan, IDENTIFY runs
 * microseconds later. The bug was always there; only the timing exposed it.
 * ⇒ THE FIX IS TO ASK THE RIGHT QUESTION: a device is ready when BSY is CLEAR *and* DRDY is SET, and
 * when the status is not one of the patterns that mean "nobody is driving these lines". The ATA spec
 * allows a device tens of seconds to come ready after a reset, so the caller's generous timeout is
 * exactly right -- it was simply being satisfied by a value that meant nothing. */
static int wait_ready(sil_softc *sc, int port, UInt32 ms)
{
    UInt32 t0 = sil_usec_now(), spins = 0;
    for (;;) {
        UInt8 st = tf_r8(sc, port, SIL_TF_STATUS);
        if (st != 0x00 && st != 0xFF && st != 0x7F &&
            !(st & SIL_ATA_BSY) && (st & SIL_ATA_DRDY)) return 1;
        if (++spins >= 64) {
            spins = 0;
            if ((UInt32)(sil_usec_now() - t0) > ms * 1000UL) return 0;
        }
    }
}

/* ★★★★★ v137 -- AN ENTRY POLL MUST NOT REFUSE A COMMAND BECAUSE THE *PREVIOUS* ONE FAILED.
 * tf_wait() bails the instant ERR is set. For a COMPLETION wait that is right. For an ENTRY poll it is
 * wrong, and it is the phantom-failure engine this project spent five builds chasing:
 *   ATA ERR is status ABOUT THE LAST COMMAND, and the spec clears it when the host writes the Command
 *   register. A drive sitting at 0x51 (BSY=0, DRDY=1, ERR=1 -- the canonical "last command aborted")
 *   is perfectly able to accept a new command; issuing one is what clears ERR.
 * So after one genuine failure, every following op was refused in MICROSECONDS by its own entry poll,
 * each refusal costing a COMRESET: v134's region 2 logged shorts+1 with wedges+12 in ~427 ms. One real
 * failure, eleven phantoms. It is also why v132 showed "PIO=FAIL" at high LBAs -- PIO's entry poll uses
 * the same tf_wait -- which I misreported as a high-LBA addressing defect.
 * ⚠ AND IT IS WHY v136's FIX WAS INSUFFICIENT: wait_ready() requires BSY clear and DRDY set but says
 * NOTHING about ERR, so 0x51 satisfies it. Recovery would declare success and the next entry poll would
 * refuse anyway. Caught by a second verification pass before the run, not after.
 * Floating-bus patterns stay excluded (the v124 lesson): 0x00/0xFF/0x7F all have BSY clear and mean
 * "nobody is driving these lines", not "ready". */
static int wait_entry_ready(sil_softc *sc, int port, UInt32 ms)
{
    UInt32 t0 = sil_usec_now(), spins = 0;
    for (;;) {
        UInt8 st = tf_r8(sc, port, SIL_TF_STATUS);
        if (st != 0x00 && st != 0xFF && st != 0x7F && !(st & SIL_ATA_BSY)) return 1;
        if (++spins >= 64) {
            spins = 0;
            if ((UInt32)(sil_usec_now() - t0) > ms * 1000UL) return 0;
        }
    }
}

/* v137: the taskfile status observed at the last recovery, so a measurement build can PRINT what the
 * device actually came back as instead of anyone inferring it. 0xFFFF = never recovered this session. */
UInt32 gLastRecovStatus = 0xFFFFUL;

/* ★★★★★ v181 -- THE REGISTER v180 WAS MISSING, AND THE FIX'S OWN VERDICT.
 * v180 captured SStatus, SError, BMDMA and BMDMA2 at each failure -- all of which read HEALTHY -- but
 * NOT the ATA status byte, which is the one register that says whether the drive was sitting at 0x51
 * ("last command aborted", ERR latched). So the diagnosis had to be argued from source rather than
 * read off the run. That gap closes here.
 * gLastFailWhere is the discriminator for whether the v181 fix worked:
 *   1 = an ENTRY POLL refused before any command was issued  <- the v137/v181 defect. If failures
 *       STILL report 1 after this build, the fix did not take and the entry poll is not the whole story.
 *   2 = the DRQ wait timed out (command issued, data phase never opened)
 *   3 = the completion wait after the data phase
 *   4 = the explicit ERR|DF check at the end of a PIO op -- a REAL device error, correctly caught
 * ⇒ EXPECTED AFTER v181: the cascade failures vanish entirely, and any surviving failure reports 2, 3
 * or 4 rather than 1. A surviving failure with where==1 would refute this build's whole premise, which
 * is exactly the property a good discriminator has.
 * Pure memory stores plus one taskfile read that tf_wait had just performed anyway -- no new hazard. */
UInt32 gLastFailWhere  = 0;
UInt32 gLastFailStatus = 0;
#define ATA_FAIL(where) do { gLastFailWhere = (UInt32)(where); \
                             gLastFailStatus = (UInt32)tf_r8(sc, port, SIL_TF_STATUS); } while (0)

/* Spin until DRQ sets with BSY clear (data ready), or timeout. */
static int wait_drq(sil_softc *sc, int port, UInt32 ms)
{
    return tf_wait(sc, port, (UInt8)(SIL_ATA_BSY | SIL_ATA_DRQ), SIL_ATA_DRQ, ms * 1000UL);
}

/* IDENTIFY DEVICE (PIO). Fills id256 with 256 16-bit words. Returns 1 on ok. */
int sil_ata_identify(sil_softc *sc, int port, UInt16 *id256)
{
    int i;

    TF_SITE(5);                                   /* v84: IDENTIFY (scan path) */
    tf_w8(sc, port, SIL_TF_DEVICE, SIL_DEV_LBA);      /* select drive 0, LBA   */
    /* ★ v124: wait_READY, not wait_not_busy -- see the long note at wait_ready(). An unready taskfile
     * reads 0x00 or 0x7F, both BSY-clear, so the old check passed instantly on a device that had just
     * been COMRESET and was not listening yet. That is the whole reason a port re-scan could bring the
     * link up and then fail to IDENTIFY the very drive that was sitting there. */
    if (!wait_ready(sc, port, 20000)) return 0;       /* v82: longer patience (GC stalls); the full
                                                       * erratum treatment lives in sil_ata_rw_dma --
                                                       * this PIO path has no DMA engine in flight */
    tf_w8(sc, port, SIL_TF_COMMAND, SIL_CMD_IDENTIFY);
    if (!wait_drq(sc, port, 1000)) return 0;          /* spin-up can be slow   */

    for (i = 0; i < 256; i++)
        id256[i] = sil_r16(sc->bar5, kSilPort[port].tf + SIL_TF_DATA);
    return 1;
}

/* Extract an ATA text field (byte-swapped within each 16-bit word) into dst,
 * trimming trailing spaces and NUL-terminating. wordCount words -> 2*wordCount chars.
 * Exported so the probe app can also pull serial (words 10..19) and firmware
 * revision (words 23..26) for on-hardware read-path verification. */
void sil_ata_string(char *dst, const UInt16 *id, int firstWord, int wordCount)
{
    int i, n = 0;
    for (i = 0; i < wordCount; i++) {
        UInt16 w = id[firstWord + i];
        dst[n++] = (char)(w >> 8);      /* ATA stores the first char in the high byte */
        dst[n++] = (char)(w & 0xFF);
    }
    while (n > 0 && (dst[n - 1] == ' ' || dst[n - 1] == 0)) n--;
    dst[n] = 0;
}

/* Parse the fields the SATL needs out of an IDENTIFY block.
 *
 * Capacity is tracked as a 32-bit sector count, which spans the full range Mac
 * OS 9 can address (2^32 * 512 B = 2 TB — the OS's own block/HFS+ ceiling, not
 * ours). A drive physically larger than 2 TB (nonzero bits 32..47 of the 48-bit
 * count) is clamped and flagged oversize so READ CAPACITY reports the ceiling
 * rather than a wrapped, wrong value. */
void sil_ata_parse_identify(sil_port_state *ps, const UInt16 *id)
{
    sil_ata_string(ps->model, id, 27, 20);            /* words 27..46 = model  */
    ps->lba48 = (id[83] & (1 << 10)) ? 1 : 0;         /* word 83 bit 10        */
    ps->oversize = 0;
    if (ps->lba48) {
        UInt32 lo = ((UInt32)id[101] << 16) | id[100];   /* count bits  0..31  */
        UInt32 hi = ((UInt32)id[103] << 16) | id[102];   /* count bits 32..47  */
        if (hi != 0) {                                /* physically > 2 TB      */
            ps->nSectors = 0xFFFFFFFFUL;
            ps->oversize = 1;
        } else {
            ps->nSectors = lo;
        }
    } else {
        ps->nSectors = ((UInt32)id[61] << 16) | id[60];   /* words 60..61      */
    }
}

/*
 * READ/WRITE via bus-master DMA. prdPhys points at a wired PRD table describing
 * the client buffer; count is in 512-byte sectors. Returns 1 on success.
 *
 * Direction (SFF-8038i RWCON): a disk READ moves device->memory, so the bus
 * master WRITES memory => set SIL_BMDMA_DIR_TOMEM. A disk WRITE clears it.
 */
int sil_ata_rw_dma(sil_softc *sc, int port, UInt32 lba, UInt16 count,
                   UInt32 prdPhys, int isWrite)
{
    UInt32 bm  = kSilPort[port].bmdma;
    UInt32 bm2 = kSilPort[port].bmdma2;
    UInt8  dir = (UInt8)(isWrite ? 0 : SIL_BMDMA_DIR_TOMEM);   /* read => write memory */
    UInt8  st;

    /* ★★★ v82 -- THE sata_sil ERRATUM, verbatim from the prior art: "The controller will not give
     * us access to the taskfile registers while a DMA is in progress". Linux's sil_freeze therefore
     * forces the DMA engine OFF before any taskfile touch. Every crash this project has taken is a
     * taskfile read refused by a port engine still mid-command -- so, before the entry status read,
     * force both engine controls off (global-block writes: always safe, never gated). */
    sil_w8(sc->bar5, bm2, 0);
    sil_w8(sc->bar5, bm + SIL_BMDMA_CMD, 0);

    if (gDmaVerbose) { sil_dbg("phase1-entry lba", lba); sil_dbg("  nsect", (unsigned long)count);
                       sil_dbg("  bmdma-st", (unsigned long)sil_r8(sc->bar5, bm + SIL_BMDMA_STATUS)); }
    TF_SITE(1);                                   /* v84: entry ready-poll */
    /* v137: wait_entry_ready, NOT wait_not_busy -- a stale ERR from the previous command must not
     * refuse this one. See the long note at wait_entry_ready(). */
    if (!wait_entry_ready(sc, port, 20000)) {
        /* ★ v82 -- device still busy at op entry (DRAM-less-SSD GC stalls run for seconds; the TEAM
         * drive only started stalling once its FTL had real state -- which is why the only clean
         * session ever was on the EMPTY volume). Do NOT touch the taskfile again: COMRESET the port
         * (SCR block -- always accessible) to forcibly clear the device's command state, then fail
         * this op softly. The FM gets an error and retries/aborts; the machine does not MacsBug. */
        /* ★★★★★ v101: same rule as the wedge handler below -- RECOVER THE LINK, NEVER DECLARE THE
         * MEDIUM ABSENT. A device that is busy past our patience is not a device that is GONE, and
         * latching present = 0 here strands the entire volume at offLinErr (-65) for the rest of the
         * session, before disk_io records so much as a ring entry. Only ever set the flag. */
        /* v114: same rule as the wedge handler -- no COMRESET at interrupt level, Delay() is task-only. */
        /* ★★★★★ v136 -- WAIT FOR THE DEVICE, NOT JUST THE PHY. This is the root cause of the whole
         * DMA investigation, and it was hiding in plain sight behind an early-out.
         * tf_wait() returns 0 IMMEDIATELY when the taskfile status has ERR set -- it is not a timeout
         * path. sil_port_linkup() returns as soon as SStatus DET reads 3 and clears SError, the
         * SATA-side register; it neither waits for the device to finish its own reset nor clears the
         * ATA device's ERR bit. So after ONE genuine failure the sequence was:
         *     real short/stall -> COMRESET -> "recovered" -> next op reads ERR -> tf_wait returns 0 in
         *     MICROSECONDS -> wedgeResets++ (no dmaShorts++) -> COMRESET -> still ERR -> repeat
         * v134's numbers say exactly that: region 2 logged shorts+1 with wedges+12 in ~427 ms. One real
         * failure and ELEVEN phantoms, each costing only a COMRESET. Eleven 20-second entry-poll
         * timeouts could never fit in 427 ms, and that arithmetic is what exposed the early-out.
         * ⚠ IT ALSO EXPLAINS v132's "PIO FAILS TOO", which I misread as a high-LBA addressing defect:
         * PIO's wait_not_busy uses the SAME tf_wait with the SAME ERR early-out, so once a DMA short
         * latched ERR, BOTH transports failed instantly at every address above it. There was never an
         * addressing boundary. And it explains DFA killing the volume: one short mid-verify, then every
         * read fails instantly and the medium looks gone.
         * ⇒ wait_ready() is the v124 primitive built for precisely this ("link up, but the device would
         * NOT answer IDENTIFY") -- BSY clear AND DRDY set AND not a floating-bus pattern. It existed and
         * was called from exactly one place, the IDENTIFY path. Recovery now uses it too, so a recovery
         * only claims success once the device is genuinely ready, which is also when it has cleared ERR. */
        /* ★★★★★ v159: RECOVERY IS NOW LEGAL AT DEFERRED LEVEL (2), not just task level. The only
         * Delay() in the chain was linkup's 2 ms assert width, now a spin; wait_ready was always a
         * spin. Level 1 (true hardware interrupt) stays excluded -- spinning there blocks the world.
         * The v153b failed copy is exactly what the old `!gSilIntLevel` gate produced: a short at
         * level 2 got NO COMRESET, the device sat ERR-latched, and the copy died. The wait_ready
         * budget shrinks at level 2 (500 ms vs 2000) for the same starves-other-DTs reason as
         * linkup's 250 ms; v158 measured the whole recovery at 86 ms worst, so both have margin. */
        if (gSilIntLevel != 1UL && sil_port_linkup(sc, port)) {
            sc->port[port].present = 1;
            (void)wait_ready(sc, port, gSilIntLevel ? 500 : 2000);
            gLastRecovStatus = (UInt32)tf_r8(sc, port, SIL_TF_STATUS);   /* v137: witness it */
            if (gSilIntLevel == 2UL) gRecovAtLvl2++;    /* v159: the harness's direct witness */
        }
        sc->wedgeResets++;
        return 0;
    }

    /* PRD table pointer at bmdma+4 (SFF), written NATIVE — sil_w32 already
     * byte-reverses to little-endian, so do NOT pre-swap. Then set direction in
     * the command byte (no start yet) and clear stale status (ERR|IRQ are W1C). */
    if (gDmaVerbose) { sil_dbg("phase2-ready-ok, prdPhys", prdPhys); }
    sil_w32(sc->bar5, bm + SIL_BMDMA_PRD, prdPhys);
    sil_w8(sc->bar5, bm + SIL_BMDMA_CMD, dir);
    st = sil_r8(sc->bar5, bm + SIL_BMDMA_STATUS);
    sil_w8(sc->bar5, bm + SIL_BMDMA_STATUS, st | SIL_BMDMA_ERR | SIL_BMDMA_IRQ);

    /* taskfile: LBA + sector count. LBA48 uses the two-write "HOB" scheme —
     * the first write to each register latches the high half. A 32-bit LBA
     * (all Mac OS 9 can address, up to 2 TB) lives entirely in bits 0..31, so
     * the high LBA bytes (bits 32..47) are legitimately zero here. */
    if (gDmaVerbose) { sil_dbg("phase3-prd+cmd written, bmdma-st",
                                (unsigned long)sil_r8(sc->bar5, bm + SIL_BMDMA_STATUS)); }
    TF_SITE(2);                                   /* v84: LBA/count register setup */
    if (sc->port[port].lba48) {
        tf_w8(sc, port, SIL_TF_NSECT, (UInt8)(count >> 8));   /* count bits 8..15 */
        tf_w8(sc, port, SIL_TF_LBAL,  (UInt8)(lba >> 24));    /* LBA bits 24..31  */
        tf_w8(sc, port, SIL_TF_LBAM,  0);                     /* LBA bits 32..39  */
        tf_w8(sc, port, SIL_TF_LBAH,  0);                     /* LBA bits 40..47  */
    }
    tf_w8(sc, port, SIL_TF_NSECT, (UInt8)count);
    tf_w8(sc, port, SIL_TF_LBAL,  (UInt8)(lba));
    tf_w8(sc, port, SIL_TF_LBAM,  (UInt8)(lba >> 8));
    tf_w8(sc, port, SIL_TF_LBAH,  (UInt8)(lba >> 16));
    tf_w8(sc, port, SIL_TF_DEVICE,
          (UInt8)(SIL_DEV_LBA | (sc->port[port].lba48 ? 0 : ((lba >> 24) & 0x0F))));

    if (gDmaVerbose) sil_dbg("phase4-taskfile set, lba48", (unsigned long)sc->port[port].lba48);
    /* ★★★★★ v97 -- NOTHING GOES BETWEEN THE COMMAND WRITE AND THE ENGINE START. NOT ONE INSTRUCTION
     * MORE THAN NECESSARY, AND ABSOLUTELY NO LOGGING.
     * v89 put a phase-trace line in exactly this gap -- `sil_dbg("phase5-cmd issued", tf_r8(STATUS))`
     * between writing the ATA command and setting START -- and every log line in this driver is a
     * SYNCHRONOUS FSWrite + FlushVol on the BOOT VOLUME, which this project has already measured at
     * ~190 ms when that volume is busy. So for the last eight builds the device was told to start
     * delivering 4-16 KB while the bus-master engine was still stopped, for a fifth of a second, and
     * the data piled into the chip's FIFO with nobody draining it.
     * ⇒ THAT is why the truncation looked probabilistic and size-correlated: the random variable was
     * OUR OWN LOG WRITE LATENCY. It explains why 512 bytes never failed (one sector fits the FIFO
     * outright), why the shortfall varied run to run, why SError stayed 0 and the PCI status register
     * showed no abort (nothing errored -- we simply were not listening yet), and why a bigger latency
     * timer helped (the engine recovers the backlog faster once it finally starts).
     * ⇒ AND IT EXPLAINS THE ONE CONTRADICTION IN THE v96 LOG: Phase B, which does NOT set gDmaVerbose,
     * measured cap=12 at 6/6; the ladder, which DOES, failed the very same 12-sector chunk twice in a
     * row moments later. Same size, same latency, same disk -- the only difference was the log write.
     * ⚠ This is the third time this exact disease has bitten this codebase (CLAUDE.md's File-Manager
     * rules; USB2's 30,872 ms -> 32 ms pump body). A log line is not free and it is not neutral. */
    TF_SITE(3);                                   /* v84: command write */
    tf_w8(sc, port, SIL_TF_COMMAND,
          sc->port[port].lba48
              ? (isWrite ? SIL_CMD_WRITE_DMA_EXT : SIL_CMD_READ_DMA_EXT)
              : (isWrite ? SIL_CMD_WRITE_DMA     : SIL_CMD_READ_DMA));
    /* Kick the DMA engine. SiI-specific: START must be written to the bmdma2
     * register (not the standard command byte) or large-block transfers fail. */
    sil_w8(sc->bar5, bm2, (UInt8)(dir | SIL_BMDMA_START));
    if (gDmaVerbose) sil_dbg("phase5-cmd issued + engine STARTED (no gap)", 0);

    /* poll for completion (interrupt-driven path is a later refinement).
     * v82: patience raised ~7s -> ~20s (a GC-stalled DRAM-less SSD can exceed the old cap; a frozen
     * cursor for seconds is miserable but a MacsBug is worse), and the timeout path below NEVER
     * touches the taskfile. */
    {
        UInt32 i;
        /* ★★★★ v84 -- THE COMPLETION GATE. Until now this loop broke when BMDMA ACTIVE cleared, and
         * then read the taskfile. But per SFF-8038i, ACTIVE clearing only means the HOST engine ran
         * out of PRD -- it does NOT mean the DEVICE finished the command. The real "transfer complete"
         * signal is the IRQ latch (SIL_BMDMA_IRQ, bit 2), which our register map has always defined
         * and this driver has never once checked. Reading the taskfile on the ACTIVE-clear proxy is
         * therefore reading it while the command may still be in progress -- EXACTLY what sata_sil.c
         * says the controller refuses ("will not give us access to the taskfile registers while a DMA
         * is in progress"), and exactly the fault we have photographed eight times.
         * This is FirmTek's interrupt discipline made polled: their driver waits for the completion
         * INTERRUPT before touching the taskfile; the IRQ latch is that same signal, readable from the
         * BMDMA status byte -- which lives in the global block that has NEVER faulted, in any run, in
         * any build. So we gate on the truth instead of the proxy, at zero risk. */
        /* ★★★★★ v90 -- THE ACTUAL COMPLETION CONDITION. The v89 phase trace caught this red-handed:
         *   1-block read  -> phase6 bmdma-st = 0x04  (IRQ set, ACTIVE clear)  -> completes cleanly
         *   8-block read  -> phase6 bmdma-st = 0x05  (IRQ set, ACTIVE STILL SET) -> failed, then the
         *                    retry path crashed the machine
         * v84 broke out on IRQ alone. But IRQ means the DEVICE asserted INTRQ (its command is done);
         * ACTIVE stays set until the HOST engine has drained the last of the data. Breaking out on IRQ
         * alone therefore stops the bus-master engine MID-DRAIN, which is both a corrupt transfer and
         * a half-torn-down engine -- and that is a race whose odds grow with transfer size, which is
         * exactly the "probabilistic, size-correlated" behaviour that made this so hard to pin down.
         * The SFF-8038i completion condition is BOTH: interrupt asserted AND the engine no longer
         * active. ERR is the only early exit. */
        /* ★★★★★ v98: ON A REAL CLOCK. This loop's `sil_delay_ms(1)` made it a 1200-TICK = 20-SECOND
         * budget, not the 1.2 s the code reads as, and v94's "confirmed short transfer in ~50 ms"
         * early exit was really 50 ticks = 835 ms. Every failed DMA therefore cost the better part of
         * a second before its COMRESET -- which is where v96's 39 wedgeResets went, and why the
         * diagnostics ran so slowly. Deadline-based now: 3 s total patience for a device that has
         * gone away, and a short-transfer verdict after 30 ms of a frozen remain counter. */
        UInt32 stableFor = 0, prevRem = 0xFFFFFFFFUL, stableUs = 0;
        int drainTried = 0;                 /* v178: this transfer entered the patience path */
        UInt32 t0 = sil_usec_now();
        for (i = 0; ; i++) {
            st = sil_r8(sc->bar5, bm + SIL_BMDMA_STATUS);
            if (st & SIL_BMDMA_ERR) break;                                  /* hard error */
            if ((st & SIL_BMDMA_IRQ) && !(st & SIL_BMDMA_ACTIVE)) break;    /* TRUE completion */
            if ((UInt32)(sil_usec_now() - t0) > 3000000UL) break;           /* 3 s hard deadline */
            /* ★ v94 -- BAIL OUT OF A CONFIRMED SHORT TRANSFER IN ~50 ms, not 1200. IRQ set with
             * ACTIVE still set means the device has finished and the engine is still owed data. If
             * that were a mid-drain race it would resolve in microseconds; persisting for 50 ms is
             * the terminal short-transfer state, full stop. Burning the whole 1200 ms budget on each
             * one is what turned v93's mount into an indefinite hang -- every File Manager read cost
             * 1.2 s plus a COMRESET, and a mount issues dozens. Reads only safe registers. */
            /* ★ v169: back off the bus between polls. CPU-only spin -- no MMIO, no PCI traffic --
             * so the DMA engine gets the bus it is trying to use. See the note at gSilPollGapUs. */
            if (gSilPollGapUs) {
                UInt32 g0 = sil_usec_now();
                while ((UInt32)(sil_usec_now() - g0) < gSilPollGapUs) ;
            }
            if ((st & SIL_BMDMA_IRQ) && (st & SIL_BMDMA_ACTIVE)) {
                UInt32 rem = sil_r32(sc->bar5, bm + 0x24UL);
                if (rem == prevRem) {
                    /* ★★★★★ v178 -- A FROZEN remain WITH BMDMA2.COMPLETE SET IS A STARVED ENGINE,
                     * NOT A FAILED TRANSFER, AND v177 PROVED IT ON HARDWARE.
                     * v177 read BMDMA2 at every completion decision: of 770 "shorts", 768 had
                     * COMPLETE set -- 99.7%. Only TWO were shorts by both measures. COMPLETE means the
                     * DEVICE has delivered everything; ACTIVE still set with ~4,919 bytes outstanding
                     * means our HOST ENGINE is still draining into memory and cannot win the bus.
                     * So for eighty builds the 30 ms rule has been ABORTING NEARLY-FINISHED TRANSFERS,
                     * then paying a COMRESET and re-reading the whole 12 KB chunk by PIO. It also
                     * explains v166 backwards-perfectly: cutting the window to 3 ms tripled the rate
                     * because it aborted even more of them. I never tested LONGER.
                     * ⇒ THE DISTINCTION THE REFERENCE DRAWS, WHICH WE NEVER DID:
                     *     COMPLETE SET   -> the device is done; the engine WILL finish once it gets
                     *                       the bus. Be patient.
                     *     COMPLETE CLEAR -> the device itself is stuck. Time out and recover.
                     * ⚠ BUT PATIENCE IS ONLY CHEAPER IF THE DRAIN ACTUALLY FINISHES SOON, AND WE DO
                     * NOT KNOW THAT YET. Today a false short costs ~46 ms (30 detect + 10 reset + 6
                     * PIO) for 12 KB. If the drain completes in a few ms, waiting is ~9x cheaper; if it
                     * needs hundreds, aborting was right all along. So this MEASURES rather than
                     * assumes: when COMPLETE is set we keep polling to gSilDrainPatienceUs and record
                     * whether it finished and how long the extra wait was. The loop's own 3 s hard
                     * deadline still bounds everything, and the level-aware cap keeps a deferred task
                     * from starving its siblings. Correctness is untouched either way -- we either
                     * complete the DMA or fall back exactly as before. */
                    if (++stableFor == 1) stableUs = sil_usec_now();
                    else {
                        UInt32 frozenUs = (UInt32)(sil_usec_now() - stableUs);
                        if (frozenUs > gSilShortConfirmUs) {
                            UInt32 b2now = sil_r32(sc->bar5, bm2);
                            if ((b2now & SIL_B2_COMPLETE) && gSilDrainPatienceUs) {
                                /* the device is DONE -- give the starved engine room to finish */
                                UInt32 cap = (gSilIntLevel != 0UL) ? (gSilDrainPatienceUs / 3UL)
                                                                  : gSilDrainPatienceUs;
                                if (!drainTried) { drainTried = 1; sc->drainWaited++; }
                                if (frozenUs <= cap) continue;      /* keep waiting, stay in the loop */
                                sc->drainGaveUp++;
                                sc->drainGaveUpSumMs += frozenUs / 1000UL;
                            }
                            break;                                   /* genuine short, or out of patience */
                        }
                    }
                } else {
                    if (drainTried) {   /* it MOVED again after we chose to wait -- the drain resumed */
                        UInt32 el = (UInt32)(sil_usec_now() - stableUs);
                        sc->drainResumed++; sc->drainResumeSumMs += el / 1000UL;
                        if (el / 1000UL > sc->drainResumeMaxMs) sc->drainResumeMaxMs = el / 1000UL;
                        drainTried = 0;
                    }
                    prevRem = rem; stableFor = 0;
                }
            }
        }
        /* v94: record the outcome for the caller's report, before any recovery erases it. */
        /* ★★★★★ v177 -- READ BMDMA2 AT THE DECISION POINT AND SEE IF THE REFERENCE'S SIGNAL AGREES
         * WITH OURS. Our completion test is the 8-bit SFF status byte: IRQ set AND ACTIVE clear.
         * sata_sil.c's ISR instead tests BMDMA2's COMPLETE bit (1<<18), a different signal from a
         * different register that we have never once read. Before restructuring the whole data path
         * around an interrupt derived from that bit, prove on hardware that it means what the
         * reference says it means -- and find out whether it DISAGREES with our 8-bit test, because
         * if COMPLETE is set on transfers we call "short", our detection has been reading the weaker
         * signal all along. Two MMIO reads on a path that already reads two. Read-only, no behaviour
         * change: nothing below consumes these counters. */
        { UInt32 b2 = sil_r32(sc->bar5, bm2);
          int weSayDone = ((st & SIL_BMDMA_IRQ) && !(st & SIL_BMDMA_ACTIVE)) ? 1 : 0;
          int refSaysDone = (b2 & SIL_B2_COMPLETE) ? 1 : 0;
          if (b2 == 0xFFFFFFFFUL) sc->b2Bogus++;
          else {
              if (weSayDone && refSaysDone)   sc->b2Agree++;
              if (weSayDone && !refSaysDone)  sc->b2WeOnly++;
              if (!weSayDone && refSaysDone)  sc->b2RefOnly++;   /* <-- the interesting one */
              if (!weSayDone && !refSaysDone) sc->b2NeitherDone++;
              if (b2 & SIL_B2_ACTIVE)   sc->b2Active++;
              if (b2 & SIL_B2_ERROR)    sc->b2Error++;
              if (b2 & SIL_B2_SATA_IRQ) sc->b2SataIrq++;
          } }
        sc->lastBmSt      = (UInt32)st;
        sc->lastDmaAddr   = sil_r32(sc->bar5, bm + 0x20UL);
        sc->lastDmaRemain = sil_r32(sc->bar5, bm + 0x24UL);
        /* ★★★★ v92 -- CAPTURE THE STALL. v91 proved the FIFO was unprogrammed (real bug, now fixed)
         * but not the cause: an 8-block read still stalls. The global dump decodes the stall exactly --
         * bar5+0x20 = the engine's current DMA address, bar5+0x24 = bytes remaining (bit31 = the PRD's
         * EOT). v91: 0x02038AB8 with 0x548 left, i.e. 2744 of 4096 bytes moved and then STOPPED. The
         * DMA starts fine and dies mid-flow, which points at the one place never yet examined: the SATA
         * link's own error state. SError latches CRC / disparity / internal errors, and a Gen3-capable
         * modern SSD on a Gen1-only 2003 controller is precisely the pairing the community documented as
         * marginal. So before we COMRESET the evidence away, log everything: taskfile status AND error
         * (safe now -- the engine is stopped), the SCR block, and the engine's position. */
        if (gDmaVerbose) {
            /* v93: SAFE REGISTERS ONLY. The v92 run died on the tf-status read here -- ACTIVE was
             * still set, and no engine-register write clears it. BMDMA + SCR are in the always-alive
             * regions; the taskfile is not, and tf_r8 would refuse it now anyway. */
            sil_w8(sc->bar5, bm2, 0);
            sil_w8(sc->bar5, bm + SIL_BMDMA_CMD, 0);
            sil_dbg("STALL bmdma-st",   (unsigned long)st);
            sil_dbg("STALL dma-addr",   sc->lastDmaAddr);
            sil_dbg("STALL dma-remain", sc->lastDmaRemain);
            sil_dbg("STALL SStatus",    sil_scr_read(sc, port, SIL_SCR_STATUS));
            sil_dbg("STALL SError",     sil_scr_read(sc, port, SIL_SCR_ERROR));
            sil_dbg("STALL SControl",   sil_scr_read(sc, port, SIL_SCR_CONTROL));
            sil_dbg("STALL active-after-stop",
                    (unsigned long)(sil_r8(sc->bar5, bm + SIL_BMDMA_STATUS) & SIL_BMDMA_ACTIVE));
        }
        if (!(st & SIL_BMDMA_ERR) && !((st & SIL_BMDMA_IRQ) && !(st & SIL_BMDMA_ACTIVE))) {
            /* ★ v82 -- DMA never completed: the device is stalled mid-command. Stopping the HOST
             * engine does not abort the command the DEVICE is still executing (that was the old
             * code's fatal assumption -- its post-stop taskfile status read is where the machine
             * died). Engines off, COMRESET to clear the device state, fail soft, NO taskfile. */
            sil_w8(sc->bar5, bm2, 0);
            sil_w8(sc->bar5, bm + SIL_BMDMA_CMD, 0);
            /* ★★★★★ v101: RECOVER THE LINK, BUT NEVER DECLARE THE MEDIUM ABSENT FROM HERE. This
             * assignment is what killed every file copy in v100: a slow COMRESET latched
             * present = 0, and disk_io then returned offLinErr (-65) forever, before recording a
             * single ring entry. A failed transfer is not a missing disk. Only ever SET the flag;
             * absence is decided by sil_port_ready() reading SStatus at the time of the question. */
            /* ★★★ v114: sil_port_linkup calls sil_delay_ms -> Delay(), TASK LEVEL ONLY. At interrupt
             * level skip the COMRESET entirely and just fail this op soft -- a hung machine is far worse
             * than an unrecovered link, and the next task-level request will recover it properly. */
            /* v136: same fix as the entry-poll site above -- wait for the DEVICE, not just the PHY,
             * or the next op trips tf_wait's ERR early-out and reports a phantom failure. */
            /* ★ v159: legal at level 2 now (see the long note at the entry-poll site above). This
             * short/wedge handler is THE site whose skipped recovery produced the v153b failed copy. */
            /* ★★★★★ v163/v164 -- A SHORT AND A TIMEOUT ARE DIFFERENT FAILURES, BUT BOTH NEED THE
             * RESET. The v82 comment above says "the device is stalled mid-command". That is exactly
             * right for a TIMEOUT (no IRQ ever asserted) and wrong for a SHORT (IRQ SET with ACTIVE
             * still set: the device ASSERTED INTRQ, so its command COMPLETED; only our host engine
             * was left owed data because the FIFO overran). v162's copy census priced the reset at
             * 3,117 shorts x ~86 ms = 268 s on a 547 MB copy, so v163 tried skipping it for shorts.
             * ⇒ IT CRASHED. PowerPC access exception in sil_r8 reading ATA STATUS through the port-0
             * taskfile I/O window -- the v60/v93 aperture-gating fault. tf_blocked() cannot prevent
             * it: that guard checks BMDMA ACTIVE, and the taskfile aperture is gated SEPARATELY (v60:
             * "at mount everything is healthy EXCEPT the taskfile aperture"). THE COMRESET IS WHAT
             * RE-OPENS THE APERTURE. So ~86 ms is the floor for THIS recovery, the knob is gone, and
             * the two ways forward are: stop needing recovery (drive the short rate down) or find a
             * cheaper reset that also re-opens the aperture (ATA soft reset, which libata tries first).
             * The counters stay: they separate the two failure modes for free, with nothing provoked. */
            /* ★★★★★ v167 -- IS THE SHORT EVEN REAL? THE ASSUMPTION NOBODY TESTED.
             * A "short" is declared on IRQ set + ACTIVE stuck + a frozen remain counter, and from
             * that we conclude DATA WAS LOST. But bar5+0x24 is (EOT<<31 | bytes-remaining): if the
             * byte count reads ZERO the PRD is EXHAUSTED -- every byte was transferred and only the
             * ACTIVE bit is stuck. That is a PHANTOM short: we discard a COMPLETE transfer, re-read
             * it by PIO, and get identical bytes -- which is exactly why every oracle from v128 to
             * v158 reported mismatch=0. The fallback has been masking the distinction for 30 builds.
             * If most shorts are remain==0, the completion test is wrong, not the transfer: the fix
             * is to complete on IRQ + bytes-left==0 regardless of ACTIVE, and the whole 7% short tax
             * disappears. If most are remain>0, truncation is real and this closes the question. */
            /* ★★★★★★★ v183 -- SAMPLE THE FIFO *BEFORE* ANYTHING ELSE TOUCHES IT.
             * 0x40 bits[24:16] = live FIFO byte count (0x000 empty, 0x100 = full at 256 bytes). This
             * MUST be read here, ahead of the engine stop above and the COMRESET below, because both of
             * those change FIFO state -- sampling after them would measure our own cleanup instead of
             * the fault. One MMIO read (~1.05 us) per short; at 2,378 shorts that is ~2.5 ms total.
             * ⚠ SAFE REGISTER: 0x40 is in the low block that preop_stash() has read unconditionally on
             * every op since v83, and the v93 note confirms BMDMA+SCR territory stays alive while ACTIVE
             * is stuck. The taskfile does NOT, and is deliberately not touched here. */
            { UInt32 fifoNow = (sil_r32(sc->bar5, kSilPort[port].fifo_cfg) >> 16) & 0x1FFUL;
              if (sc->fifoSamples == 0UL) sc->fifoMin = fifoNow;
              else if (fifoNow < sc->fifoMin) sc->fifoMin = fifoNow;
              if (fifoNow > sc->fifoMax) sc->fifoMax = fifoNow;
              sc->fifoSamples++;
              sc->fifoSum += fifoNow;
              if (fifoNow >= 224UL) sc->fifoFull++;    /* >= 7/8 of 256: effectively no headroom left */
              if (fifoNow == 0UL)   sc->fifoEmpty++; }
            { int isShort = (st & SIL_BMDMA_IRQ) ? 1 : 0;
              UInt32 remNow = sil_r32(sc->bar5, bm + 0x24UL) & 0x7FFFFFFFUL;
              if (isShort) {
                  sc->shortWithIrq++;
#if SIL_DMA_CSWEEP
                  { extern UInt32 gCSweepBucket, gCSweepShorts[4];
                    gCSweepShorts[gCSweepBucket & 3UL]++; }   /* v174: attribute to the live size */
#endif
                  if (remNow == 0UL) sc->shortRemZero++;
                  else { sc->shortRemNonZero++; sc->shortRemSum += (remNow > 65535UL) ? 65535UL : remNow; }
              } else sc->timeoutNoIrq++;
              if (gSilIntLevel != 1UL && sil_port_linkup(sc, port)) {
                  sc->port[port].present = 1;
                  (void)wait_ready(sc, port, gSilIntLevel ? 500 : 2000);
                  gLastRecovStatus = (UInt32)tf_r8(sc, port, SIL_TF_STATUS);
                  if (gSilIntLevel == 2UL) gRecovAtLvl2++;  /* v159: the harness's direct witness */
              } }
            sc->wedgeResets++;
            sc->dmaShorts++;
            /* v94: a COMRESET may drop the FIFO threshold and the transfer mode. Re-apply both, or
             * every attempt after the first silently runs a DIFFERENT configuration than the one the
             * matrix says it is testing -- which would make the experiment unreadable. */
            sil_program_port_cfg(sc, port);
            if (gDmaVerbose) {
                sil_dbg("after-COMRESET bmdma-st",
                        (unsigned long)sil_r8(sc->bar5, bm + SIL_BMDMA_STATUS));
                sil_dbg("after-COMRESET SError", sil_scr_read(sc, port, SIL_SCR_ERROR));
                sil_dbg("tf-refusals so far",    (unsigned long)sc->tfRefused);
            }
            return 0;
        }
    }

    if (gDmaVerbose) sil_dbg("phase6-poll done, bmdma-st", (unsigned long)st);
    /* stop the engine (clear START on both), then check BMDMA + ATA error status */
    sil_w8(sc->bar5, bm2, 0);
    sil_w8(sc->bar5, bm + SIL_BMDMA_CMD, 0);
    st = sil_r8(sc->bar5, bm + SIL_BMDMA_STATUS);
    /* ★ v76: clear the IRQ|ERR latches at op END too (W1C), not only before the next op. The old
     * pre-op-only clear left IRQ latched after the LAST op of a burst -- with the interrupt then
     * unmasked, INTA stayed asserted indefinitely. Masked now (hw.c), and the latch is dropped. */
    sil_w8(sc->bar5, bm + SIL_BMDMA_STATUS, (UInt8)(st | SIL_BMDMA_ERR | SIL_BMDMA_IRQ));
    if (st & SIL_BMDMA_ERR) return 0;
    if (gDmaVerbose) sil_dbg("phase7-engine stopped, bmdma-st", (unsigned long)st);
    TF_SITE(4);                                   /* v84: post-completion status read */
    if (tf_r8(sc, port, SIL_TF_STATUS) & (SIL_ATA_ERR | SIL_ATA_DF)) { ATA_FAIL(4); return 0; }
    if (gDmaVerbose) sil_dbg("phase8-COMPLETE", 0);
    TF_SITE(0);                                   /* clean exit */
    return 1;
}


/* ★★★ v93 -- THE PIO DISCRIMINATOR. The stall says bmdma-st = IRQ|ACTIVE, which per SFF-8038i means
 * one thing: the device delivered FEWER bytes than the PRD described (a short transfer). That is a
 * disagreement between what we told the DEVICE to send and what we told the ENGINE to expect -- so the
 * next question is which side is wrong. This reads the same sectors with NO DMA at all: READ SECTORS
 * (PIO), one 512-byte burst per sector straight off the data port. IDENTIFY already proves the PIO
 * path moves 256 words correctly, so:
 *   PIO 8 sectors WORKS  => the command/taskfile side is fine and the fault is the DMA engine or our
 *                           PRD -- and a PIO fallback is a legitimate (slow) shipping option.
 *   PIO 8 sectors FAILS  => the device is not delivering 8 sectors for our command at all, and the
 *                           command encoding (LBA48 HOB, sector count) is where to look.
 * Returns 1 on success. Uses only the taskfile, which is safe here: no DMA is ever armed. */
int sil_ata_read_pio(sil_softc *sc, int port, UInt32 lba, UInt16 count, UInt8 *buf)
{
    UInt16 sec;
    /* ★★★★★★★ v181 -- wait_entry_ready, NOT wait_not_busy. THE v137 FIX WAS NEVER APPLIED HERE.
     * v137 diagnosed this exact defect and built wait_entry_ready for it, then wired it into ONE site:
     * the DMA path's entry poll (line ~349). The two PIO entry polls were left on wait_not_busy, which
     * is tf_wait(BSY,0) -- and tf_wait returns 0 THE INSTANT ERR IS SET. The comment at line ~372 in
     * this very file says so out loud: "PIO's wait_not_busy uses the SAME tf_wait with the SAME ERR
     * early-out". The knowledge was here; the fix just stopped one site short.
     * WHY IT IS WRONG, restated from v137 because it is the whole argument: ATA ERR is status ABOUT THE
     * LAST COMMAND, and the spec clears it when the host writes the Command register. A drive sitting at
     * 0x51 (BSY=0, DRDY=1, ERR=1 -- the canonical "last command aborted") is perfectly able to accept a
     * new command; ISSUING ONE IS WHAT CLEARS ERR. Refusing to issue it is refusing the very act that
     * would recover the drive.
     * ⇒ THE v180 CASCADE IS THIS, AND EVERY OBSERVATION FITS: one genuine failure leaves ERR latched,
     * then each following op is refused in MICROSECONDS by its own entry poll before any command is
     * issued -- which is exactly why the v180 snapshots showed dmaShorts/wedgeResets FROZEN at 683
     * across all four failures, SError CLEAR, DET==3 and BMDMA status 0x00. Nothing was wrong with the
     * hardware because nothing was ever sent to it. v134 measured the same shape: "One real failure,
     * eleven phantoms."
     * ⇒ AND IT ANSWERS WHY v126 WAS CLEAN: the seed is a genuine failure, genuine failures track
     * COMRESETs, and v126's DMA request gate meant almost no DMA, almost no shorts, almost no resets.
     * Old latent defect, new exposure -- 686 resets in one copy where v126 had ~none.
     * ⚠ THE COMPLETION WAIT AFTER THE DATA PHASE IS DELIBERATELY LEFT ON wait_not_busy. For a
     * completion wait, bailing on ERR is CORRECT -- that ERR is about the command we just issued. Only
     * ENTRY polls must tolerate it. Changing both would discard real errors. */
    if (!wait_entry_ready(sc, port, TF_WAIT_MS)) { ATA_FAIL(1); return 0; }
    if (sc->port[port].lba48) {
        tf_w8(sc, port, SIL_TF_NSECT, (UInt8)(count >> 8));
        tf_w8(sc, port, SIL_TF_LBAL,  (UInt8)(lba >> 24));
        tf_w8(sc, port, SIL_TF_LBAM,  0);
        tf_w8(sc, port, SIL_TF_LBAH,  0);
    }
    tf_w8(sc, port, SIL_TF_NSECT, (UInt8)count);
    tf_w8(sc, port, SIL_TF_LBAL,  (UInt8)(lba));
    tf_w8(sc, port, SIL_TF_LBAM,  (UInt8)(lba >> 8));
    tf_w8(sc, port, SIL_TF_LBAH,  (UInt8)(lba >> 16));
    tf_w8(sc, port, SIL_TF_DEVICE,
          (UInt8)(SIL_DEV_LBA | (sc->port[port].lba48 ? 0 : ((lba >> 24) & 0x0F))));
    tf_w8(sc, port, SIL_TF_COMMAND,
          (UInt8)(sc->port[port].lba48 ? 0x24 /* READ SECTORS EXT */ : 0x20 /* READ SECTORS */));
    for (sec = 0; sec < count; sec++) {
        int w;
        if (!wait_drq(sc, port, TF_WAIT_MS)) { ATA_FAIL(2); return 0; }
        for (w = 0; w < 256; w++) {
            UInt16 d = sc->ioTF[port]
                     ? sil_r16((volatile void *)sc->ioTF[port], SIL_TF_DATA)
                     : sil_r16(sc->bar5, kSilPort[port].tf + SIL_TF_DATA);
            /* ★★★★★ v95 -- THE BYTE ORDER WAS BACKWARDS, AND IT INVALIDATED v93's HEADLINE.
             * sil_r16 is lhbrx: it ALREADY byte-reverses the little-endian PCI register, so `d` is
             * the ATA data word as a correct host value -- bits 7:0 are the LOW-numbered sector byte.
             * v93/v94 stored (d >> 8) first, swapping every byte pair in every PIO read.
             * Independently proven by IDENTIFY, which reads sil_r16 straight into a UInt16[] and gets
             * capacity 234179424 and readable model strings -- numeric multi-word fields that could
             * not parse if the words were swapped.
             * CONSEQUENCES OF THE BUG, both of which cost a run:
             *  - v93's "PIO SUCCEEDED" only ever meant the FUNCTION RETURNED 1. It never checked a
             *    single byte (DHex was compiled out at log level 1). What it genuinely proved is that
             *    the device delivers N sectors' worth of DRQ blocks -- real, but not "the data is
             *    right", which is how I reported it.
             *  - v94's PBMountVol -58 extFSErr. gDmaBroken had latched, so EVERY mount read went
             *    through this path; the MDB's 'BD' signature arrived as 'DB' and OS 9's built-in HFS
             *    mounter correctly concluded the volume was not its business. */
            *buf++ = (UInt8)d; *buf++ = (UInt8)(d >> 8);
        }
    }
    /* v95: and CHECK THE DEVICE at the end -- a PIO read that ends in ERR/DF returned garbage no
     * matter how many DRQ blocks it counted. No DMA is armed here, so the taskfile is safe. */
    if (tf_r8(sc, port, SIL_TF_STATUS) & (SIL_ATA_ERR | SIL_ATA_DF)) { ATA_FAIL(4); return 0; }
    return 1;
}

/* ★★★★ v97 -- THE PIO WRITE PATH, for symmetry and for data safety.
 * Reads have had a PIO fallback since v94 while writes stayed DMA-only, and that asymmetry is a
 * data-integrity hazard, not just an inconsistency: DMA short-transfers are size-correlated and this
 * card's write path is no less marginal than its read path. A truncated write puts partial data on
 * the platter. We do return an error rather than claiming success, so the File Manager is never lied
 * to -- but "the volume is now inconsistent and the app got an I/O error" is not an acceptable
 * shipping state, and it is a strong candidate for v74's Disk First Aid verdict ("this is not an HFS
 * disk") after the user had copied files onto the volume.
 * WRITE SECTORS EXT (0x34) / WRITE SECTORS (0x30), one 512-byte DRQ block per sector, then wait for
 * BSY to clear and check ERR/DF -- the device reports a write fault here, so this is checked, not
 * assumed. No DMA is ever armed, so the taskfile is safe throughout. */
int sil_ata_write_pio(sil_softc *sc, int port, UInt32 lba, UInt16 count, const UInt8 *buf)
{
    UInt16 sec;
    /* ★ v181: the same one-site-short v137 fix as in sil_ata_read_pio above -- see the full argument
     * there. THIS is the site the v180 snapshots caught: failures #2, #3 and #4 were all nblk=1 WRITES
     * refused here, consecutively, with the hardware reading perfectly healthy at every one. */
    if (!wait_entry_ready(sc, port, TF_WAIT_MS)) { ATA_FAIL(1); return 0; }
    if (sc->port[port].lba48) {
        tf_w8(sc, port, SIL_TF_NSECT, (UInt8)(count >> 8));
        tf_w8(sc, port, SIL_TF_LBAL,  (UInt8)(lba >> 24));
        tf_w8(sc, port, SIL_TF_LBAM,  0);
        tf_w8(sc, port, SIL_TF_LBAH,  0);
    }
    tf_w8(sc, port, SIL_TF_NSECT, (UInt8)count);
    tf_w8(sc, port, SIL_TF_LBAL,  (UInt8)(lba));
    tf_w8(sc, port, SIL_TF_LBAM,  (UInt8)(lba >> 8));
    tf_w8(sc, port, SIL_TF_LBAH,  (UInt8)(lba >> 16));
    tf_w8(sc, port, SIL_TF_DEVICE,
          (UInt8)(SIL_DEV_LBA | (sc->port[port].lba48 ? 0 : ((lba >> 24) & 0x0F))));
    tf_w8(sc, port, SIL_TF_COMMAND,
          (UInt8)(sc->port[port].lba48 ? 0x34 /* WRITE SECTORS EXT */ : 0x30 /* WRITE SECTORS */));
    for (sec = 0; sec < count; sec++) {
        int w;
        if (!wait_drq(sc, port, TF_WAIT_MS)) { ATA_FAIL(2); return 0; }
        for (w = 0; w < 256; w++) {
            /* Mirror of the read path's byte order: the low-numbered sector byte is bits 7:0 of the
             * word, and sil_w16 (sthbrx) byte-reverses on the way out. Getting this backwards is the
             * v93/v94 bug in the opposite direction, and on a WRITE it would corrupt the volume
             * rather than merely fail to mount it. */
            UInt16 d = (UInt16)((UInt16)buf[0] | ((UInt16)buf[1] << 8));
            buf += 2;
            if (sc->ioTF[port]) sil_w16((volatile void *)sc->ioTF[port], SIL_TF_DATA, d);
            else                sil_w16(sc->bar5, kSilPort[port].tf + SIL_TF_DATA, d);
        }
    }
    if (!wait_not_busy(sc, port, TF_WAIT_MS)) { ATA_FAIL(3); return 0; }
    if (tf_r8(sc, port, SIL_TF_STATUS) & (SIL_ATA_ERR | SIL_ATA_DF)) { ATA_FAIL(4); return 0; }
    return 1;
}
