/*
 * sil3512_disk.c — block-storage / drive-queue layer for the resident driver
 * (M6.1b). Runs INSIDE the installed native driver (not the app).
 *
 *   sil_disk_scan_and_add(refNum) — called from kInitialize after bring-up:
 *       read the Apple Partition Map, and for each Apple_HFS partition AddDrive
 *       a drive-queue entry bound to this driver (drive# -> port,partStart).
 *   sil_disk_read/sil_disk_write(pb) — kRead/kWrite: partition-offset block I/O
 *       via the validated ATA DMA engine.
 *
 * Writes a flushed "SiI3512 Driver Log" (System Folder) so the partition scan +
 * AddDrive are visible even though this code runs during InstallDriverFromMemory.
 */
#include <MacTypes.h>
#include <Devices.h>
#include <Disks.h>
#include <Files.h>
#include <Folders.h>
#include <MacMemory.h>
#include <NameRegistry.h>
#include <DriverServices.h>
#include <DriverGestalt.h>  /* kDriverGestaltCode (csCode 43) */
#include <Notification.h>  /* M6.2b: deferred auto-mount NM */
#include <Gestalt.h>        /* NewGestaltValue — publish the probe ring (v44) */
#include <Errors.h>         /* controlErr */
#include <TextUtils.h>      /* NumToString */
#include <Script.h>         /* smSystemScript */
#include "sil3512.h"
#include "sil3512_icns_blob.h"   /* v112: the user's colour icon, returned via kdgMediaIconSuite */

/* v57 (2026-07-09): the mount vehicle is now the faceless Startup-Items app
 * (probe/../startup/sil_startup_app.c), which owns PBMountVol post-settle. The
 * driver's own boot-time NM auto-mount (M6.2b/c) is compiled OUT here: it fired too
 * early (the desktop-load window that knocks out the card's PCI decode — see m62c),
 * AND its sil_hc_init COMRESET would reset the SATA link AFTER the app already
 * mounted. Flip to 1 to restore the self-mounting INIT vehicle for the v2.0 "true
 * extension". */
#ifndef SIL_DRIVER_SELF_MOUNTS
#define SIL_DRIVER_SELF_MOUNTS 0
#endif

/* v39 FAT PIVOT: the DIZero proof-cap (SIL_PROOF_MAX_BLOCKS) is gone — we no longer
 * format through the driver. The SSD is FAT32/MBR-formatted externally and we present
 * the FULL FAT partition (dQDrvSz low word + dQDrvSz2 high word carry the whole
 * 32-bit block count). */

/* ---- driver-side flushed log ---- */
static short gDLog = 0, gDVol = 0;
static int   gLogQuiet = 0;   /* v41: set at the END of kInitialize. Once set, DWrite is a
   * no-op, so kRead/kWrite/kControl/kStatus do ZERO File Manager calls during the mount
   * (no FSWrite/FlushVol re-entry) — matching the proven USB2 FAT-mount driver. */
/* ★★★★★ v164 -- THE LOG APPENDS NOW, BECAUSE TRUNCATING IT DESTROYED A CRASHED RUN'S EVIDENCE.
 * This function used to FSpDelete + FSpCreate on every open, so every boot erased the previous
 * boot's log. On 2026-08-21 that cost the entire v163 result: the run crashed to MacsBug in Phase B
 * AFTER Phase A had written its four FIFO-sweep lines, and the very next boot -- taken to get the
 * machine back and copy the log off -- ran kOpen, truncated the file, and deleted the measurement.
 * The crash was recoverable; losing the data was not, and it was structural: a crashed run can only
 * be read by rebooting, and rebooting was what erased it.
 * The sibling USB2 driver already had this right (CLAUDE.md: "the driver APPENDS across loads --
 * delete it first, and read from the LAST banner"), so this driver was the odd one out.
 * ⇒ Append, and read from the last banner. Bounded at 256 KB so decades of boots cannot fill a
 * volume: past that we start fresh, which is safe because the interesting run is always the last. */
static void DLogOpen(void)
{
    long d, eof; FSSpec sp; OSErr e;
    if (FindFolder(kOnSystemDisk, kSystemFolderType, kDontCreateFolder, &gDVol, &d) != noErr) return;
    e = FSMakeFSSpec(gDVol, d, "\pSiI3512 Driver Log", &sp);
    if (e == fnfErr) {
        if (FSpCreate(&sp, 'ttxt', 'TEXT', smSystemScript) != noErr) return;
    } else if (e != noErr) return;
    if (FSpOpenDF(&sp, fsRdWrPerm, &gDLog) != noErr) { gDLog = 0; return; }
    if (GetEOF(gDLog, &eof) == noErr) {
        if (eof > 262144L) {                 /* runaway guard: start over, keep the newest run */
            (void)SetEOF(gDLog, 0);
            (void)SetFPos(gDLog, fsFromStart, 0);
        } else {
            (void)SetFPos(gDLog, fsFromStart, eof);   /* APPEND: the previous run survives */
        }
    }
}
/* v71 LOG LEVELS (set in ONE place -- CMakeLists.txt, SIL_LOG_LEVEL; see the long note there).
 * DWriteRaw is the actual File Manager write and is ALWAYS compiled, because the banner must
 * survive the shipping level-0 configuration ("expected banner, or the run is void"). Everything
 * else routes through the gated wrappers, so at level 0 the FSWrite/FlushVol calls -- the ~190 ms
 * per line that held USB2's Finder thread for 30 seconds -- are simply not in the binary. */
/* ★★★★★ v126 -- SIL_SELFTEST: THE BOOT-TIME DIAGNOSTIC SUITE IS NOT A SHIPPING FEATURE.
 * The app-less extension made this visible for the first time. Every kOpen ran the config-discovery
 * sweep, the size ladder and a 48 MB two-pass soak, and with the extension mounting at BOOT that
 * became a 25-30 second stall with the Keychain dialog on screen -- measured, from the run 3 log:
 * pass 1 11968 ms + pass 2 11963 ms = 23.9 s of soak alone. This is precisely the symptom class the
 * sister project's release notes were written to retire ("could hold the Finder's thread for 30
 * seconds at a stretch"), and it was ours both times.
 * ⚠ THE SUITE CANNOT SIMPLY BE DELETED. TEST 1 (wide positioning) and TEST 2 (the PIO write path) are
 * the INTERLOCK that sets gSilWriteEnabled -- drop them and the volume silently mounts READ-ONLY.
 * So the split is by PURPOSE, not by cost:
 *   SIL_SELFTEST=0 (ship)  skip the discovery sweep + size ladder + soak; APPLY the config the sweep
 *                          would have found (cap 24 / latency 16); KEEP TEST 1 + TEST 2.
 *   SIL_SELFTEST=1 (dev)   everything, exactly as v98-v125 ran it. Keep this path working: it is how
 *                          every timing/DMA question in this project has ever been answered. */
#ifndef SIL_SELFTEST
#define SIL_SELFTEST 0
#endif

/* ★★★★★ v127 -- SIL_DMA_MEASURE: THE PIO-vs-DMA A/B, WITH AN ORACLE AND A RESTORE.
 * THE QUESTION: PIO is not slow, it is AT ITS CEILING. v126 measured 2053 KB/s = ~4000 sectors/s
 * x 256 words = ~1.02M MMIO/s = 0.98 us per access, which IS this project's measured 1.05 us/MMIO
 * PCI floor. Programmed I/O cannot go faster here, so DMA is the only lever that exists.
 * THE PRIOR EVIDENCE: DMA already passed on hardware. The v96 matrix logged "cap=24 sect (12288 B):
 * 6/6 by DMA  content=MATCHES PIO" -- six for six at the very cap the shipping config now uses. And
 * the v92/v93 short-transfer signature was root-caused to xfer_mode: the FCode leaves the port in
 * MDMA (as-found 0x22, dev0-mode 2) while we arm the bus-master engine. We now program mode 3
 * (UDMA) -- v126's log shows "now=0x00000003" -- but gSilUsePio was set to 1 in v97, BEFORE that
 * fix was trusted, and has never been revisited. This run revisits it.
 * ⚠ THE FALLBACK IS DISABLED FOR THE DMA PASSES, deliberately. disk_rw silently retries a failed DMA
 * as PIO, so with it armed a broken DMA path would report a slow SUCCESS and the number would be
 * meaningless -- the v94 disease exactly ([[feedback_test_content_not_return_codes]]: never ship a
 * fallback in the same build as the experiment it can rescue). Each pass also reports its fallback
 * count, so a pass that needed rescuing is visible rather than inferred.
 * ⚠ AND THE MODE IS RESTORED BEFORE THE MOUNT. This build MEASURES; it does not change the shipping
 * data path. Turning DMA on for real is a separate, evidence-led decision -- not a side effect of
 * measuring it. If the machine dies mid-measurement, the next boot is still a stock PIO mount. */
#ifndef SIL_DMA_MEASURE
#define SIL_DMA_MEASURE 0
#endif

/* ★★★★★ v128 -- SIL_DMA_SWEEP: FIND THE REAL SINGLE-CHUNK DMA CEILING, UNDER UDMA.
 * WHAT THE v127 RUN SETTLED: DMA cannot do the production workload. It failed on the FIRST DMA pass
 * ("SOAK FAILED at lba 270400 (pass 3 [DMA])") with wedgeResets=1 and dmaShorts=0 -- an engine WEDGE,
 * not the old v92/v93 short-transfer signature. The no-fallback guard did its job: a broken path
 * reported a hard failure instead of a slow success.
 * WHY IT FAILED, and it is not what the cap ladder implied: the soak reads 128 blocks per request
 * while gSilMaxSect caps a DMA chunk at 24, so every request became SIX back-to-back DMA chunks. The
 * v96 evidence for DMA ("cap=24 sect: 6/6 by DMA content=MATCHES PIO") was a SINGLE chunk. Multi-chunk
 * DMA has never once worked -- and the v87 ladder said so all along, in language that read as success:
 * "read 33 blk (2 chunks, MULTI)  ok  via PIO fallback". Every multi-chunk case was silently rescued.
 * THE QUESTION THIS BUILD ASKS: the cap of 24 was found by the v96 sweep WHILE THE PORT WAS STILL IN
 * MDMA (xfer_mode as-found 0x22, dev0-mode 2). We now program mode 3, UDMA. That ceiling was measured
 * under the very condition we have since fixed and has never been re-measured. So sweep the
 * SINGLE-CHUNK size up to the staging buffer's full 128 sectors under UDMA. If 128 passes as one
 * chunk, ordinary requests never need multi-chunk at all and the chunk-sequencing wedge stops
 * mattering; if it tops out lower, we learn the true ceiling and can then decide whether the
 * sequencing hunt is worth a hardware cycle.
 * ⚠ SINGLE-CHUNK IS PROVEN, NOT ASSUMED: disk_rw computes chunk = min(prdCap, cmdCap) and then, for
 * DMA only, min(that, gSilMaxSect). Setting gSilMaxSect = N and asking for exactly N sectors is one
 * chunk -- and the effective chunk is LOGGED per step so a silent multi-chunk cannot masquerade.
 * ⚠ ORACLE, NOT RETURN CODES: each size is compared BYTE-FOR-BYTE against a PIO read of the same LBA
 * ([[feedback_test_content_not_return_codes]]). Fallback disabled for every DMA read, wedge/short
 * counters reported per size, and the shipping PIO path restored before the mount. */
#ifndef SIL_DMA_SWEEP
#define SIL_DMA_SWEEP 0
#endif

/* ★★★★★ v132 -- SIL_HIGH_LBA: TEST THE END OF THE DISK, WHICH NOTHING HAS EVER TOUCHED.
 * WHAT v131 SHOWED: with writes on PIO and DMA confined to task level, DFA STILL fails -- and the
 * wording finally names the region. "Checking wrapper System file" -> "Unable to read from disk", and
 * DFA Repair says "The HFS Wrapper partition is damaged" on a volume that was just freshly erased.
 * HFS Wrapper means this volume is HFS+, and an HFS+ volume keeps its wrapper structures -- including
 * the alternate MDB -- at the extreme END of the partition, around partCount-2.
 * ⇒ THE NUMBER THAT MATTERS: the highest LBA this driver has EVER been proven at is 4,460,608, from
 * TEST 2's "PAST 2 GiB" line. The disk is 234,179,424 blocks. The wrapper's end structures live ~52x
 * beyond anything ever exercised. DFA is the only thing that reads there; the Finder never does. Three
 * different transport configurations (v129 DMA both ways, v130 DMA reads any level, v131 DMA reads task
 * level only) all failed IDENTICALLY -- which is what a defect that is not about transport looks like.
 * So this ladder walks LBAs from the last proven one out to the final sectors, reading each by PIO and
 * by DMA and byte-comparing the two. READ-ONLY: it cannot damage a volume even if everything fails.
 * Outcomes: both transports fail high => a high-LBA addressing defect, present since the beginning and
 * nothing to do with DMA. DMA fails where PIO succeeds => transport, and the ladder says at which LBA.
 * Both succeed to the last sector => the fault is not raw addressing and the next suspect is the
 * unaligned/odd-size path DFA uses. */
#ifndef SIL_HIGH_LBA
#define SIL_HIGH_LBA 0
#endif

/* ★★★★★ v134 -- SIL_DMA_RELY: DOES DMA SURVIVE SUSTAINED USE AT cap=24, AND DOES IT RECOVER?
 * WHY THIS RUN EXISTS. v128 asked "is DMA correct?" and answered yes on six reads at one LBA. That is
 * correctness at a point, and I shipped it as reliability. DFA then did millions of reads across the
 * whole disk and broke, three builds in a row. This run asks the question I should have asked first.
 * WHAT CHANGED FROM v128, deliberately, point by point:
 *   cap=24 not 96   -- v96 chose 24 because "the SATA link outruns this card's drain to a shared
 *                      33 MHz PCI bus, so a command longer than the card's bus-hold budget overruns
 *                      the FIFO and truncates". Truncation IS a short transfer, and v132's one real
 *                      failure was a short. 48 KB is four times that measured drain budget; I raised
 *                      the cap to 96 on a six-read sample and this is the retraction.
 *   sustained       -- thousands of ops, not six. A defect with a 1-in-1000 rate is invisible at n=6
 *                      and fatal to a DFA pass.
 *   many regions    -- low, quarter, half, three-quarter, end. One address proves one address.
 *   RECOVERY MEASURED AS AN OUTCOME -- the part v132 lacked entirely. Its ladder cleared gDmaBroken
 *                      but never reset the engine, so one wedge poisoned every later step and I read
 *                      the cascade as a high-LBA addressing boundary. Wrong, and the retraction cost a
 *                      build. Here each failure is followed by an EXPLICIT recovery whose success is
 *                      logged, so "did it come back?" is data rather than inference.
 * ⚠ THE VERDICT LOGIC IS THE POINT: rare shorts are survivable IF recovery works, and DMA is unusable
 * if it does not, however rare they are. Both numbers are reported, and the log states which case it is.
 * Bounded so it cannot hang a boot: per-region failure cap, global op cap, wall-clock abort.
 * Reads only; writes stay PIO. Measurement only; the shipping PIO path is restored before the mount. */
#ifndef SIL_DMA_RELY
#define SIL_DMA_RELY 0
#endif

/* ★★★★★ v135 -- SIL_DMA_BISECT: FIND THE DMA ADDRESS BOUNDARY, AND AUTOPSY THE FAILURE.
 * WHAT v134 ESTABLISHED, cleanly: DMA reads are 400/400 with zero wedges and 18,750 KB/s at lba
 * 4,460,608, and fail on operation ZERO -- deterministically, every region -- at 58,610,412 and above.
 * 48/48 failures recovered, and not one content mismatch in the whole run. So DMA is fast and correct
 * below some address and hard-broken above it, and the fault is neither marginal nor corrupting.
 * THREE CANDIDATE CAUSES CHECKED AND ALL THREE WRONG, recorded so nobody re-checks them:
 *   - a 32-bit lba*512 overflow at 8,388,608 sectors: there is no such multiply in the DMA path.
 *   - the taskfile programming: structurally IDENTICAL to the PIO path, NSECT high byte included.
 *   - impatience at the entry poll: backwards. The DMA entry poll passes 20000 to wait_not_busy,
 *     whose parameter is MILLISECONDS -- 20 seconds -- while PIO passes TF_WAIT_MS (600 ms at task
 *     level). DMA is thirty times MORE patient.
 * ⚠ AND THAT LEAVES A CONTRADICTION I CANNOT EXPLAIN, WHICH IS WHY THIS RUN EXISTS RATHER THAN A FIX:
 * region 2 took ~427 ms for twelve failed attempts PLUS twelve COMRESET recoveries, yet gTfSite ends
 * at 1 -- the entry ready-poll -- and TF_SITE is only ever set inside the DMA path. Twelve 20-second
 * timeouts do not fit in 427 ms. Either the poll is returning early for a reason that is not the clock,
 * or the site value is not telling me where the failure was. Guessing which would be a fifth theory in
 * a row, so instead: MEASURE. Every failure now records the elapsed microseconds of the attempt, the
 * site reached, and the link/engine state, which distinguishes those cases outright.
 * THE BISECT narrows (4460608, 58610412] to the exact boundary, because the number names the bug:
 * 8,388,608 = 2^23 = the 4 GiB byte boundary; 16,777,216 = 2^24; 33,554,432 = 2^25. A non-power-of-two
 * answer would point at the drive or its geometry instead of our arithmetic.
 * ⚠ Bisection assumes the boundary is monotonic. It is consistent with v134 (one good region, four bad)
 * but not proven, so the log prints every probe point and its verdict, not just the final answer.
 * READ-ONLY throughout; PIO restored before the mount. */
#ifndef SIL_DMA_BISECT
#define SIL_DMA_BISECT 0
#endif

/* ★★★★★ v138 -- IS THE DMA FAILURE ABOUT THE ADDRESS, OR ABOUT WHETHER THE BLOCK HAS EVER BEEN
 * WRITTEN? This is the alternative hypothesis that a verification pass surfaced, and it must be killed
 * before any bisect means anything.
 * WHAT v137 SETTLED, and it disproved my own previous model: recovStatus came back 0x50 (BSY0/DRDY1,
 * ERR CLEAR) on all 48 recoveries, and dmaShorts went 1 -> 12 per region once the entry poll stopped
 * refusing. So ERR was NEVER latched, there were NO phantom failures, and all twelve failures per
 * region are GENUINE short transfers at op 0. The timing corroborates independently: ~35 ms per failure
 * in v134 (fast entry refusals) versus ~66 ms in v137 (full attempt: 30 ms frozen-remain detect +
 * COMRESET). Cost per failure doubled exactly as it must when refusals become real attempts.
 * ⇒ Which restores v132's reading for DMA: region 1 at lba 4,460,608 is 400/400 at 18,750 KB/s, and
 * every region at 58,610,412 and above fails on its first operation. Deterministic, address-correlated,
 * never corrupting.
 * ⚠ BUT "ADDRESS-CORRELATED" IS NOT "ADDRESSING". Region 1 lies inside the written volume area; regions
 * 2..5 are UNWRITTEN on a freshly-erased 120 GB disk. On a DRAM-less SSD -- and sil_ata_rw_dma's own v82
 * comment says this drive stalls "once its FTL had real state" -- a mapped/unmapped boundary would look
 * IDENTICAL to an address boundary, and would MOVE as the disk fills. A bisect cannot tell them apart;
 * it would just converge on wherever the written data happens to end.
 * ⇒ SO TEST IT DIRECTLY: take a high LBA that is KNOWN to fail, WRITE it via the proven PIO path, then
 * read it by DMA. DMA succeeding at the same address it just failed at means MAPPING. Still failing
 * means ADDRESSING. One measurement, no ambiguity.
 * ⚠ WHERE THE WRITE GOES MATTERS. The target is chosen BEYOND THE PARTITION END (the device has ~262k
 * blocks past partStart+partCount), so no filesystem owns those sectors and even a failed restore
 * cannot damage the volume. The original content is saved and restored via PIO anyway, and the restore
 * is verified. The pattern is stamped with its own LBA so a write landing at the WRONG address is
 * caught -- the flaw in TEST 2, which writes each sector's own data back to itself and therefore cannot
 * detect a mis-addressed write. */
#ifndef SIL_DMA_MAPTEST
#define SIL_DMA_MAPTEST 0
#endif

/* ★★★★★ v147 -- SIL_DMA_SHIP: VALIDATE THE ACTUAL SHIPPING CANDIDATE, FALLBACK ARMED.
 * WHAT THE WHOLE INVESTIGATION NOW FITS. One ~3% per-CHUNK truncation rate at UNMAPPED lbas explains
 * every DMA observation, and the mapped region is a different regime entirely:
 *     v145 cap=2,  20 req x  1 chunk  ->  0 fails   P(clean)=0.54 at 3%   (LUCK, not reliability)
 *     v146 req=4,  10 req x  2 chunks ->  0 fails   P=0.54
 *     v146 req=8,  10 req x  4 chunks ->  0 fails   P=0.30
 *     v146 req=24,  7 req x 12 chunks ->  2 fails   expected 2.5 at 3%    <- the fit
 *     v134 cap=24 MAPPED, 400 chunks  ->  0 fails   impossible at 3% (P=5e-6)
 * So: no cap, latency, FIFO or chunking arrangement repairs a 3% per-command rate -- and v145's
 * "20/20 CLEAN", which I nearly shipped on, was a coin flip that came up heads. v146 also disproved
 * v127: multi-chunk DMA works (2 and 4 chunks clean), and the 12-chunk failures are just cumulative
 * per-chunk risk, not a sequencing bug.
 * ⇒ AND THE FIX ALREADY EXISTS AND I HAVE BEEN SWITCHING IT OFF ALL ALONG. disk_rw has a DMA->PIO
 * fallback; every measurement set gPioNoFallback = 1 so failures would surface instead of being
 * rescued. Armed -- as it is in shipping -- a truncated chunk simply retries as PIO and returns correct
 * data. The v87 ladder's "ok via PIO fallback" lines, which I read at v128 as a blind spot hiding
 * failure, were this mechanism working as designed.
 * ⇒ THE CANDIDATE: DMA reads primary, cap 24, latency 128, FALLBACK ARMED, writes still PIO.
 *     mapped reads   -> DMA, ~18.75 MB/s (v134: 400/400)
 *     unmapped reads -> ~3% truncate, fall back to PIO, CORRECT DATA
 *     DFA            -> works; slower across unmapped regions, never wrong
 * That satisfies "no known path back to the original symptom" by CONSTRUCTION rather than by caveat.
 * THIS RUN MEASURES: effective throughput and fallback rate in BOTH regimes, with every read
 * byte-compared against a PIO reference. A pass here means "ship it", which no run in this stretch has
 * been able to mean before. */
#ifndef SIL_DMA_SHIP
#define SIL_DMA_SHIP 0
#endif
/* v156: single-command 64 KB DMA with the 31-bit PRD length from sata_sil.c (Large Block
 * Transfer), control-first. See the block after SIL_DMA_SHIP and the long note in sil3512_os.c. */
#ifndef SIL_DMA_PRD32
#define SIL_DMA_PRD32 0
#endif
/* v157: single-command size ladder x both regimes, 31-bit PRD (the knee + the throughput curve). */
#ifndef SIL_DMA_CURVE
#define SIL_DMA_CURVE 0
#endif
/* v158: DMA-only throughput, oracle outside the timed window, fallback armed (production shape). */
#ifndef SIL_DMA_THRU
#define SIL_DMA_THRU 0
#endif
/* v159: forced-short-at-level-2 recovery harness + the latch time-bound proof. */
#ifndef SIL_DMA_L2R
#define SIL_DMA_L2R 0
#endif
/* v163: sustained-stream short rate vs FIFO threshold + the no-reset-after-short oracle. */
#ifndef SIL_DMA_STREAM
#define SIL_DMA_STREAM 0
#endif
/* v166: short rate AND cost vs the frozen-remain confirmation window. */
#ifndef SIL_DMA_CONF
#define SIL_DMA_CONF 0
#endif
/* v169: does our own unthrottled MMIO polling starve the DMA engine it is watching? */
#ifndef SIL_DMA_POLL
#define SIL_DMA_POLL 0
#endif
/* v174: rotate the DMA command size per production request and count shorts per size. */
#ifndef SIL_DMA_CSWEEP
#define SIL_DMA_CSWEEP 0
#endif

/* ★★★★★ v140 -- TUNE THE DATAFLOW AT A FAILING ADDRESS, WHICH IS THE ONE PLACE v96 NEVER LOOKED.
 * THE REMAIN COUNTER SETTLED THE MECHANISM. v139's autopsy, printing values the driver had captured
 * since v94 and nobody had ever read:
 *     bmStAtFail=0x05 (ACTIVE|IRQ)   remain=0x80002104 / 0x80002204   req=12288 B
 * Bit 31 is EOT, so 8452 and 8708 bytes were still outstanding: the drive delivered ~3836 and ~3580
 * bytes and stopped. NOT a refusal -- a TRUNCATION. And 3836 is not a multiple of 512, so it truncated
 * MID-SECTOR, which no ATA-level rejection or addressing fault can do; those end on a command boundary.
 * Mid-sector truncation with ACTIVE|IRQ is dataflow, and v96 already named the mechanism: "the SATA link
 * outruns this card's drain to a shared 33 MHz PCI bus, so a command longer than the card's bus-hold
 * budget overruns the FIFO and truncates".
 * WHY IT LOOKS ADDRESS-CORRELATED, which is what misled me for four builds: above the boundary the
 * blocks are unmapped, so the drive returns zeros INSTANTLY from its controller instead of reading NAND.
 * Fast delivery is the worst case for a FIFO overrun. Below the boundary the NAND read paces the drive
 * and the card keeps up. That single idea accounts for every observation: the address correlation, the
 * non-power-of-two boundary (~57.49M, reproducible across v138 and v139 to ~3000 blocks), the mid-sector
 * truncation, PIO's total immunity (host-paced, one word at a time -- an overrun is impossible), the
 * absence of corruption, and DFA dying only when it walks unmapped regions.
 * ⇒ AND IT SAYS WHY v96'S SWEEP MISSED IT: v96 swept cap and latency at LOW, MAPPED LBAs -- the
 * slow-delivery case. The fast-delivery case was never in its test set, so cap=24 / latency=16 was
 * tuned against the easy half of the workload.
 * THIS RUN sweeps all THREE dataflow knobs at an LBA that is KNOWN to fail:
 *   gSilMaxSect  command size   -- fewer bytes per command = less to overrun
 *   PCI latency  bus-hold budget -- longer hold = more drain per grant
 *   gSilFifoCfg  FIFO threshold  -- when the card starts draining (v91 derived it from cache-line size)
 * Read-only, content-checked against a PIO reference. If any combination survives, DMA becomes viable
 * everywhere and the throughput at that setting is the prize; if none does, DMA is not usable on this
 * card for unmapped reads and PIO stays, which is a real answer too. */
#ifndef SIL_DMA_TUNE
#define SIL_DMA_TUNE 0
#endif

#ifndef SIL_LOG_LEVEL
#define SIL_LOG_LEVEL 2
#endif
static void DWriteRaw(const unsigned char *pstr)
{
    long n; char cr = '\r';
    if (!gDLog || gLogQuiet) return;
    n = pstr[0]; FSWrite(gDLog, &n, (Ptr)&pstr[1]); n = 1; FSWrite(gDLog, &n, &cr);
    FlushVol(NULL, gDVol);
}
static void DWrite(const unsigned char *pstr)
{
#if SIL_LOG_LEVEL >= 2
    DWriteRaw(pstr);
#else
    (void)pstr;
#endif
}
static void PApp(Str255 d, const char *s) { short l=d[0]; while(*s&&l<255)d[++l]=(unsigned char)*s++; d[0]=(unsigned char)l; }
static void PAppN(Str255 d, long v) { Str255 n; short i; NumToString(v,n); for(i=1;i<=n[0]&&d[0]<255;i++)d[++d[0]]=n[i]; }
static void PAppHex(Str255 d, unsigned long v){ static const char h[]="0123456789ABCDEF"; int i;
    for(i=28;i>=0;i-=4) if(d[0]<255) d[++d[0]]=(unsigned char)h[(v>>i)&0xF]; }

/* ---- v58 DIAGNOSTIC: probe the BAR's CPU page mapping via GetPageInformation --------------
 * The exhaustive ROM RE concluded the mount-read bus-error is our unclaimed card's BAR logical
 * page being unmapped by the OS (the Uni-N config path stays fine, hence "config alive / decode
 * dead"). GetPageInformation QUERIES the page tables and never faults, so this is crash-safe.
 * We log it for the kInitialize scan reads (mapping present = baseline) AND the File-Manager
 * mount reads; if the mount read shows the page GONE while the scan reads showed it PRESENT,
 * the teardown is confirmed. GetPageInformation is exported by DriverServicesLib but absent
 * from Retro68's headers, so it is hand-declared per Universal Interfaces 3.4.1 (all args are
 * 4-byte => built-in types match the CFM ABI; kCurrentAddressSpaceID = -1, version = 1). */
/* v62: this whole page/SCR-link DIAGNOSTIC (v58-v61) is gated OFF for the PRODUCTION driver
 * that the ROM-claim candidate ships. Production disk_rw does the REAL mount read (MMIO);
 * only the diagnostic build (-DSIL_DIAG_PAGEPROBE=1) skips the mount MMIO and probes instead. */
#ifndef SIL_DIAG_PAGEPROBE
#define SIL_DIAG_PAGEPROBE 0
#endif
#if SIL_DIAG_PAGEPROBE
static short gPLog=0, gPVol=0;
static void PLog(Str255 s){ long n, one=1, d; char cr='\r'; FSSpec sp;
    if(!gPLog){ if(FindFolder(kOnSystemDisk,kSystemFolderType,kDontCreateFolder,&gPVol,&d)!=noErr)return;
        if(FSMakeFSSpec(gPVol,d,"\pSiI3512 PageInfo Log",&sp)==noErr)FSpDelete(&sp);
        if(FSpCreate(&sp,'ttxt','TEXT',smSystemScript)!=noErr)return;
        if(FSpOpenDF(&sp,fsRdWrPerm,&gPLog)!=noErr){gPLog=0;return;} }
    if(gPLog){ n=s[0]; FSWrite(gPLog,&n,(Ptr)&s[1]); FSWrite(gPLog,&one,(Ptr)&cr); FlushVol(NULL,gPVol);} }
/* v59/v60: page-probe + SATA-link stash. SAME principle as the v44 Control/Status ring below —
 * pure memory + config-cycle + SAFE-SCR reads only, so it is safe to record from INSIDE the
 * PBMountVol read. The v58 freeze was sil_diag_page calling PLog->FSWrite at mount time,
 * re-entering the File Manager during PBMountVol = the v47 re-entrant-FM hang (DWrite honors
 * gLogQuiet; PLog did not). The verdict is stashed here and the app dumps it via Gestalt('SiPg')
 * afterward, at task level. Field order MUST match the app's PgRec.
 * v60: v59 proved the BAR page is MAPPED at mount (the fault is NOT a page teardown), so we now
 * also capture the SAFE SCR link registers (bar5+0x100.., proven to respond at mount) + a
 * pure-config snapshot, to reveal WHETHER the SATA link is up at the mount read. We NEVER touch
 * the taskfile (bar5+0x80..0x9F) — that is the region that bus-errors. */
typedef struct { UInt32 magic, seq, phase, bar, st, cnt, fl, present, lba,
                 sstatus, serror, scontrol, cfgCmd, cfgBar, pmcsr; } SilPageRec;
static SilPageRec gPageRec;
/* Query bar5's page mapping + the SAFE SCR link state. Returns 1 if the OS reports the page
 * present. Always stashes to gPageRec (memory, FM-safe); logs to the flushed 'SiI3512 PageInfo
 * Log' ONLY for scan reads (task level) — NEVER at mount (would FSWrite-re-enter the File
 * Manager). GetPageInformation + PageInformation come from DriverServices.h. */
static int sil_diag_page(int mountPhase, int port, UInt32 lba){
    UInt8 pibuf[64]; PageInformation *pi = (PageInformation *)pibuf;
    OSStatus st; int present; long j; Str255 L; UInt32 cnt, flags0, ss;
    for(j=0;j<(long)sizeof(pibuf);j++) pibuf[j]=0;
    st = GetPageInformation(kCurrentAddressSpaceID, (ConstLogicalAddress)gSil.bar5, 0x88UL,
                            kPageInformationVersion, pi);
    cnt = (UInt32)pi->count; flags0 = (UInt32)pi->information[0];
    present = (st==0 && cnt>=1);
    /* SAFE captures only: SCR link regs (0x100 region) + pure-config snapshot. NO taskfile. */
    ss = sil_scr_read(&gSil, port, SIL_SCR_STATUS);
    sil_pci_snapshot();
    gPageRec.seq++;      gPageRec.phase   = (UInt32)mountPhase;
    gPageRec.bar = (UInt32)gSil.bar5;  gPageRec.st = (UInt32)st;
    gPageRec.cnt = cnt;  gPageRec.fl = flags0;
    gPageRec.present = (UInt32)present; gPageRec.lba = lba;
    gPageRec.sstatus  = ss;
    gPageRec.serror   = sil_scr_read(&gSil, port, SIL_SCR_ERROR);
    gPageRec.scontrol = sil_scr_read(&gSil, port, SIL_SCR_CONTROL);
    gPageRec.cfgCmd   = gSil.snapCmd;
    gPageRec.cfgBar   = gSil.snapBar;
    gPageRec.pmcsr    = gSil.snapPmcsr;
    if (!mountPhase) {   /* scan read: task level => FSWrite is safe. mount read: stash only. */
        L[0]=0; PApp(L,"scan  bar="); PAppHex(L,(unsigned long)gSil.bar5);
        PApp(L," st=");  PAppHex(L,(unsigned long)st);
        PApp(L," cnt="); PAppHex(L,(unsigned long)cnt);
        PApp(L," ss=");  PAppHex(L,(unsigned long)ss);
        PApp(L," lba="); PAppN(L,(long)lba);
        PApp(L, present ? " PRESENT" : " *UNMAPPED*");
        PLog(L);
    }
    return present;
}
#endif /* SIL_DIAG_PAGEPROBE */
static void DS(const char *s) { Str255 L; L[0]=0; PApp(L,s); DWrite(L); }
static void DN(const char *s, long v) { Str255 L; L[0]=0; PApp(L,s); PAppN(L,v); DWrite(L); }
/* v71: the identifying banner -- EXEMPT from SIL_LOG_LEVEL at every level, so a shipping level-0
 * build can still be validated ("expected banner, or the run is void"). Bounded by construction:
 * one line, once, at kInitialize, before gLogQuiet. Nothing else may use DWriteRaw -- a "critical"
 * class that grows to cover the log is just the gate removed, with extra steps. */
static void DBanner(const char *s, long v)
{ Str255 L; L[0]=0; PApp(L,s); PAppN(L,v); DWriteRaw(L); }
/* ★ v74: the LEVEL-1 scan narrative. The v73 run reached beacon step 9 and the Driver Log held ONE
 * line -- the whole port/APM/AddDrive story was on the level-2 channel, so "no drives in the queue"
 * was indistinguishable between "no port present" and "AddDrive'd under the wrong refNum". These few
 * lines run ONCE, at kOpen (app-triggered task level, File Manager up), bounded by ports+partitions.
 * They also cover the previously-invisible case: a port with NO device now logs its SStatus. */
#if SIL_LOG_LEVEL >= 1
static void D1S(const char *str)         { Str255 L; L[0]=0; PApp(L,str); DWriteRaw(L); }
static void D1N(const char *str, long v) { Str255 L; L[0]=0; PApp(L,str); PAppN(L,v); DWriteRaw(L); }
static void D1X(const char *str, unsigned long v)
{ Str255 L; L[0]=0; PApp(L,str); PAppHex(L,v); DWriteRaw(L); }
/* ★★★ v77 — THE PRE-OP MEMORY STASH: the gated-state capture that survives the crash.
 * Two hard lessons shaped this: (1) the guard cannot DETECT the chip-gate (page+config are healthy;
 * only the taskfile faults, and testing the taskfile IS faulting), so a guard-failure dump never
 * fires; (2) a log write at mount time re-enters the File Manager (the v58 freeze -- gLogQuiet
 * exists for exactly that), so the capture cannot be FSWrite. So: at the FIRST FM-routed op, BEFORE
 * the first taskfile touch, every safe register (global block 0x00..0x5C, port0 SCR/SIEN/sfis block
 * 0x100..0x15C, port1 SStatus, config snapshot, reinitCount) is stashed to this MAGIC-tagged struct
 * -- pure MMIO reads of proven-alive regions plus config cycles, no File Manager, nothing that can
 * fault. Its ADDRESS is printed in the scan-end baseline dump, so after a crash ONE MacsBug command
 * (dm <addr> 100) yields the complete gated-state picture, field-aligned with the baseline. */
static int gInIo = 0, gInIoMax = 0;      /* v85: FM-path re-entrancy depth + high-water */
/* ★★★★★ v104 -- THE HEALTH BLOCK. Disk Copy's 521 MB checksum verify crashed to MacsBug, and the ring
 * dump taken just before it was PERFECTLY clean: 7997 ops, every one stage 9 / ret 1, including a wide
 * read of the volume's last block. So nothing the ring records was wrong -- which means the answer is
 * in state the ring does not carry. The counter that matters most is gInIoMax: this driver is NOT
 * re-entrant (a second request entering while the first is mid-PIO would interleave taskfile access on
 * one port), and Disk Copy is exactly the kind of app that issues ASYNCHRONOUS File Manager reads,
 * which the Device Manager can deliver below task level. gInIo > 1 at any point proves it happened; 1
 * throughout exonerates concurrency and sends us elsewhere. It has been recorded in the pre-op stash
 * since v85 and has NEVER been read out, because reading it needed a MacsBug session.
 * Published via Gestalt so the second-launch dumper prints it -- memory only, no File Manager. */
#define SIL_HEALTH_MAGIC 0x53693348UL    /* 'Si3H' */
typedef struct {
    UInt32 magic, ver;
    UInt32 inIo, inIoMax, reentryRefused;
    UInt32 wedgeResets, dmaShorts, pioFallbacks, tfRefused, consecFail;
    UInt32 ioOps, ioBlocks, writeEnabled, usePio, maxSect;
    UInt32 lastLba, lastNblk, lastWasWrite, lastUsec;
    UInt32 subBlockReqs, unalignedReqs;   /* v106: did anything actually ask for a partial block? */
    /* ★★★★★ v109 -- THE LAST 8 STATUS/CONTROL CALLS, IN A FIXED-SIZE BLOCK.
     * Disk First Aid now crashes on LAUNCH, before Verify, before it reads a single byte of our
     * volume -- so the data path is not involved. What DFA does at launch is enumerate the drive queue
     * and QUERY EVERY DRIVER: Status and Control calls, including the drive icon and the "where"
     * string it renders under each volume. And our Control answers noErr to EVERYTHING by default,
     * which is the same defect as the sub-block read one layer up: we claim to have answered while
     * leaving csParam untouched, so the caller reads its own uninitialised parameter block as our
     * reply. The ring already records every csCode -- but digging a 64-entry circular buffer out of
     * MacsBug needs the count first and then arithmetic, which is two round trips on a machine that
     * costs a reboot each time. This is a FIXED-SIZE tail at a known offset: one dm gets it.
     * ⚠ INSTRUMENT ONLY. Control behaviour is deliberately UNCHANGED -- v44/v45 blanket-declined
     * Controls and BROKE THE MOUNT, so the csCodes the working path needs must be identified before
     * anything is hardened. Measure first. */
    UInt32 csCount;
    UInt32 lastCsKind[8];      /* (kind << 16) | csCode ; kind 1 = Status, 2 = Control */
    UInt32 lastCsP0[8];        /* csParam[0..1] as the caller passed them in           */
    /* v113: execution level. 0 = kTaskLevel. execLevelMax > 0 CONVICTS the below-task-level thesis for
     * the grey screen; execLevelMax == 0 exonerates it and sends the hunt elsewhere. */
    UInt32 execLevel, execLevelMax, nonTaskOps;
    UInt32 intTooBig;          /* v114: interrupt-level requests refused for being too large */
    /* ★ v116: WHICH guard refused the last request, and how many refusals total. disk_io has nine ways
     * to say no and "a disk error occurred" distinguishes none of them. 1 no-drive, 2 media-absent,
     * 3 re-entry, 4 int-too-big, 5 sub-block, 6 write-protected, 7 unaligned-write, 8 circuit-breaker,
     * 9 link-down, 10 the transfer itself failed. */
    UInt32 rejReason, rejCount, rejLba, rejNblk, rejWasWrite;
    UInt32 deferQueued, deferBusyDrops;    /* v115 deferred-task outcomes */
} SilHealth;
static SilHealth gHealth;

/* ★ v182: THE FAILURE-BLOCK TYPES AND THE GLOBAL LIVE HERE, not down beside fail_snap(), because
 * sil_disk_shutdown() -- far above fail_snap() in this file -- now PERSISTS the block to the log at
 * close. The FUNCTION stays below, where gIoStage/gPioThisReq/gDmaShortsRun/gConsecFail are in scope.
 * Declaration order is the only reason for the split. */
#define SIL_FAILSNAP_MAGIC 0x53693346UL   /* 'Si3F' */
#define kSilFailSnaps      4
typedef struct {
    UInt32 seq;             /* 1-based failure number within this boot (0 = slot unused)        */
    UInt32 lba, nblk;       /* the request the File Manager asked for                            */
    UInt32 isWrite;
    UInt32 ok;              /* disk_rw's return: 0 = failed, <0 = unreachable                    */
    UInt32 stage;           /* ★ gIoStage AT FAILURE -- 1 entered, 2 past MMIO check, 3 pre-DMA-prep,
                             *   4 pre-ata-rw-dma, 9 completed. THE FIRST THING TO READ.          */
    UInt32 execLevel;       /* gSilIntLevel: 0 task, 1 hw-interrupt, 2 deferred task              */
    UInt32 pioThisReq;      /* was this request already on the PIO fallback when it died          */
    UInt32 opChunks;        /* chunks this op needed (>1 = a chunk train)                         */
    UInt32 consecFail;      /* how many consecutive failures at this point (breaker proximity)    */
    UInt32 shortsRun;       /* gDmaShortsRun: the CURRENT unbroken run of shorts                  */
    /* history totals AT the failure, so the failure can be placed against the run's ambient rate */
    UInt32 shortsTotal, wedgesTotal, pioFallbacksTotal;
    /* hardware, read at the moment of failure. hwValid = 0 means the gate refused the reads. */
    UInt32 hwValid;
    UInt32 sstatus, serror, scontrol;
    UInt32 bmStatus;        /* BMDMA cmd/status for this port                                     */
    UInt32 bmdma2;          /* the v177 register: COMPLETE / ACTIVE / ERROR / SATA_IRQ            */
    UInt32 fifoCfg;         /* proves the shipping FIFO threshold was still in force              */
    /* ★ v181: the discriminator this build exists to read. failWhere 1 = an ENTRY POLL refused before
     * any command was issued (the v137/v181 defect); 2 = DRQ wait; 3 = completion wait; 4 = a real
     * ERR/DF from the device. failStatus is the ATA status byte -- 0x51 is the canonical
     * "last command aborted" that v180 could not see. */
    UInt32 failWhere, failStatus;
} SilFailSnap;
/* ⚠ ONE STRUCT, NOT THREE STATICS. The first cut of this declared the magic, the count and the array
 * as three separate statics and published the magic's address -- and C guarantees NOTHING about the
 * relative layout of separate statics, so the reader's offsets to count and to the array would have
 * been a coin flip that happened to work on one compiler. That is the same defect class as the census
 * mirror this block exists to avoid. A struct makes the layout the language's problem. */
typedef struct {
    UInt32 magic;                    /* 'Si3F' -- validate before trusting a raw cast    */
    UInt32 count;                    /* total hard failures this boot (may exceed the ring) */
    UInt32 nslots;                   /* how many slots the ring actually has              */
    SilFailSnap snap[kSilFailSnaps];
} SilFailBlock;
static SilFailBlock gFailBlk;
static UInt32 gReentryRefused = 0;
static UInt32 gOpLba = 0, gOpNblk = 0, gOpChunks = 0;   /* v87: current op geometry */
typedef struct {
    UInt32 magic;          /* 'Si3S' */
    UInt32 seq;            /* how many FM ops reached the stash point */
    UInt32 glob[24];       /* bar5+0x00..0x5C */
    UInt32 sata0[24];      /* bar5+0x100..0x15C (SControl,SStatus,SError,...,SIEN@0x48,sfis@0x4C) */
    UInt32 sata1_sstatus;  /* bar5+0x184 */
    UInt32 cfgCmd, cfgBar, pmcsr, reinit;
    UInt32 wedges;         /* v83: wedgeResets at stash time (COMRESET-on-timeout count) */
    UInt32 tfSite;         /* v84: 1=entry poll 2=reg setup 3=cmd write 4=completion read 5=identify */
    UInt32 inIoMax;        /* v85: max concurrent disk_io depth seen (>1 = re-entrancy proven) */
    UInt32 opLba, opNblk;  /* v87: the current op's LBA + block count as the FM asked for it */
    UInt32 opChunks;       /* v87: chunks required (>1 = MULTI-CHUNK, never tested before v87) */
} SilPreOpStash;
static SilPreOpStash gPreOp;
static void preop_stash(void)
{
    int i;
    gPreOp.magic = 0x53693353UL;  /* 'Si3S' */
    gPreOp.seq++;
    for (i = 0; i < 24; i++) gPreOp.glob[i]  = sil_r32(gSil.bar5, (UInt32)(i * 4));
    /* ★★★ v83 -- DOCUMENTED REGISTERS ONLY. The stash used to read 0x10C..0x15C: undocumented
     * SATA-block territory (FIS-receive/FIFO state) where read-sensitive registers live on silicon
     * of this era. It ran on EVERY FM op and ZERO scan ops -- and the scan path has never faulted
     * once while the FM path dies every time. In fact every gated build carried some unique-to-FM
     * disturbance (v74: 64 spurious COMRESETs from the per-op reassert; v75/76: per-op page+config
     * queries; v77+: these reads). v83 makes the FM op's MMIO behavior IDENTICAL to the proven scan
     * path: SControl/SStatus/SError only; the rest of the array stays zero (layout preserved for
     * the F-search decode). */
    gPreOp.sata0[0] = sil_r32(gSil.bar5, 0x100UL);   /* SControl */
    gPreOp.sata0[1] = sil_r32(gSil.bar5, 0x104UL);   /* SStatus  */
    gPreOp.sata0[2] = sil_r32(gSil.bar5, 0x108UL);   /* SError   */
    for (i = 3; i < 24; i++) gPreOp.sata0[i] = 0;
    gPreOp.sata1_sstatus = sil_r32(gSil.bar5, 0x184UL);   /* port1 SStatus -- same class, safe */
    gPreOp.wedges = gSil.wedgeResets;                     /* v83: expose the GC-stall counter */
    { extern UInt32 gTfSite; gPreOp.tfSite = gTfSite; }   /* v84: last taskfile-access site attempted */
    gPreOp.inIoMax = (UInt32)gInIoMax;                    /* v85 */
    gPreOp.opLba = gOpLba; gPreOp.opNblk = gOpNblk;       /* v87: the failing op's geometry */
    gPreOp.opChunks = gOpChunks;                          /* v87: chunks this op needs (>1 = multi-chunk) */
    /* v78: NO config cycles here. The v77 capture showed cfgCmd=0x0000 while the SAME stash's MMIO
     * reads (microseconds earlier) worked -- a config read returning garbage, which is exactly what
     * an unserialized CONFIG_ADDR/CONFIG_DATA race produces. The stash now reports the LAST failure-
     * path snapshot instead of taking its own. */
    gPreOp.cfgCmd = gSil.snapCmd; gPreOp.cfgBar = gSil.snapBar;
    gPreOp.pmcsr = gSil.snapPmcsr; gPreOp.reinit = gSil.reinitCount;
}

/* ★ v76: the GLOBAL-BLOCK dump -- the healthy-vs-gated diff instrument. bar5+0x00..0x4C covers the
 * BMDMA regs (0x00/0x08), the FIFO cfgs (0x40/0x44) and SYSCFG (0x48) and contains NO taskfile
 * window, so it is readable even in the gated state (proven: MacsBug read bar5+0x100 while +0x80
 * faulted, same page). Logged at scan end (BASELINE) and from the guard's failure path (GATED) --
 * one artifact, two states, diff by eye. */
static void D1Global(const char *tag)
{
    UInt32 off; Str255 L;
    L[0]=0; PApp(L,tag); DWriteRaw(L);
    for (off = 0; off < 0x50; off += 0x10) {
        L[0]=0; PApp(L,"  +"); PAppHex(L,off);
        PApp(L,": "); PAppHex(L, sil_r32(gSil.bar5, off));
        PApp(L," ");  PAppHex(L, sil_r32(gSil.bar5, off+4));
        PApp(L," ");  PAppHex(L, sil_r32(gSil.bar5, off+8));
        PApp(L," ");  PAppHex(L, sil_r32(gSil.bar5, off+12));
        DWriteRaw(L);
    }
}
#else
static void D1S(const char *str)         { (void)str; }
static void D1N(const char *str, long v) { (void)str; (void)v; }
static void D1X(const char *str, unsigned long v) { (void)str; (void)v; }
static void D1Global(const char *tag) { (void)tag; }
#endif
/* ★★★★★ v108 -- SHUT DOWN CLEANLY. A clean Restart is a code path this driver has NEVER exercised:
 * every reboot in this project's history has been a hard restart out of MacsBug, so an orderly
 * shutdown with the driver loaded and a volume mounted had literally never been tried until now -- and
 * the first attempt crashed.
 * What we were leaving behind at shutdown:
 *   - THE LOG FILE OPEN on the boot volume, while the OS is flushing and unmounting exactly that
 *     volume. gDLog/gDVol were acquired during the scan and never released, by any path, ever.
 *   - kCloseCommand answered plain noErr without calling anything at all, so nothing was quiesced.
 * Closing the file is unambiguously correct regardless of what the crash turns out to be. ORDER
 * MATTERS: clear the refnum FIRST so no later code path can write through a stale one, THEN close.
 * gLogQuiet is set too, so even a path that ignores gDLog cannot reach the File Manager. */
static UInt32 gLvl0Dma = 0, gLvl0Pio = 0;   /* v153: task-level      production ops by transport */
static UInt32 gLvlNDma = 0, gLvlNPio = 0;   /* v153: deferred/interrupt production ops by transport */

void sil_disk_shutdown(void)
{
    short f = gDLog;
    /* ★★★★★ v153 -- DUMP THE PRODUCTION COUNTERS HERE, THE ONE PLACE IT IS SAFE.
     * Production I/O has been unobservable for this entire investigation: DWriteRaw returns early on
     * gLogQuiet, which is set at the end of kInitialize -- and that gate is a SAFETY mechanism, because
     * disk_io is reachable from the deferred path and logging there is a File Manager call inside a
     * File Manager call chain. My v152 "production logger" was exactly that latent hang and only
     * gLogQuiet stopped it firing.
     * shutdown runs at close (an eject, or unmount) and already calls FSClose, so the File Manager is
     * legal here. Counters are accumulated as pure memory writes during I/O and printed once, here.
     * ⇒ TO READ THEM: mount, do the work, then EJECT the disk. The counters land in the log. */
    if (f) {
        Str255 L;
        /* ★ v153 verification pass: DO NOT clear gLogQuiet here. The census below writes with
         * FSWrite directly on `f`, so clearing it buys nothing -- and it would open a window in which
         * any OTHER DWriteRaw-reachable path could fire during close. The whole reason the v152 logger
         * was a latent hang is that gLogQuiet is a safety gate; re-opening it to write four lines I can
         * write without it would be the same mistake wearing a different hat. */
        L[0]=0; PApp(L,"=== v153 PRODUCTION CENSUS (at close) ===");
        { long n=L[0]; FSWrite(f,&n,(Ptr)&L[1]); n=1; FSWrite(f,&n,(Ptr)"\r"); }
        L[0]=0; PApp(L,"  task level   : DMA="); PAppN(L,(long)gLvl0Dma);
        PApp(L,"  PIO="); PAppN(L,(long)gLvl0Pio);
        { long n=L[0]; FSWrite(f,&n,(Ptr)&L[1]); n=1; FSWrite(f,&n,(Ptr)"\r"); }
        L[0]=0; PApp(L,"  deferred/int : DMA="); PAppN(L,(long)gLvlNDma);
        PApp(L,"  PIO="); PAppN(L,(long)gLvlNPio);
        { long n=L[0]; FSWrite(f,&n,(Ptr)&L[1]); n=1; FSWrite(f,&n,(Ptr)"\r"); }
        L[0]=0; PApp(L,"  fallbacks="); PAppN(L,(long)gSil.pioFallbacks);
        PApp(L,"  shorts="); PAppN(L,(long)gSil.dmaShorts);
        PApp(L,"  wedges="); PAppN(L,(long)gSil.wedgeResets);
        { long n=L[0]; FSWrite(f,&n,(Ptr)&L[1]); n=1; FSWrite(f,&n,(Ptr)"\r"); }
        L[0]=0; PApp(L,"  READ THIS AS: deferred DMA>0 means the Finder's async I/O reaches DMA;");
        { long n=L[0]; FSWrite(f,&n,(Ptr)&L[1]); n=1; FSWrite(f,&n,(Ptr)"\r"); }
        L[0]=0; PApp(L,"    deferred PIO>0 with DMA=0 means it never does, whatever the throughput felt like.");
        { long n=L[0]; FSWrite(f,&n,(Ptr)&L[1]); n=1; FSWrite(f,&n,(Ptr)"\r"); }
        /* ★★★★★★★ v182 -- PERSIST THE FAILURE SNAPSHOT, BECAUSE RAM-ONLY LOSES IT EXACTLY WHEN IT
         * MATTERS. On 2026-08-23 an install failed, the eSATA volume vanished from the desktop, and the
         * machine was restarted before the census app ran -- so the whole 'Si3F' block died with the
         * reboot and we had to reason the cause out from a photograph. The snapshot is most valuable at
         * precisely the moment the user most wants to restart, which makes RAM-only the wrong home for
         * it. My design flaw, not the user's mistake.
         * ⚠ WHY HERE AND NOWHERE ELSE. There is no safe task-level moment inside disk_io: it is reachable
         * from the deferred path AND it is called from inside the File Manager, so a file write there is a
         * File Manager call inside a File Manager call -- which is the entire reason gLogQuiet exists and
         * the exact shape of the latent v152 hang. sil_disk_shutdown is the ONE place the File Manager is
         * legal (it already calls FSClose here), and it writes with FSWrite directly on the open `f`
         * WITHOUT clearing gLogQuiet -- so no other DWriteRaw-reachable path gets a window. Same rule the
         * v153 census above follows, for the same reason.
         * ⚠ HONEST LIMIT: kClose fires on a clean Shut Down / Restart, and on an eject or unmount. It
         * does NOT fire on a hard power-cycle or a hang. So this covers the case that actually bit us --
         * a Finder Restart -- and not a wedge. Running the census before rebooting is still strictly
         * better; this is the safety net for when that is forgotten. */
        if (gFailBlk.magic == SIL_FAILSNAP_MAGIC && gFailBlk.count > 0) {
            UInt32 k, shown = (gFailBlk.count < gFailBlk.nslots) ? gFailBlk.count : gFailBlk.nslots;
            L[0]=0; PApp(L,"=== HARD FAILURES THIS SESSION (v182 persisted at close) === total=");
            PAppN(L,(long)gFailBlk.count);
            { long n=L[0]; FSWrite(f,&n,(Ptr)&L[1]); n=1; FSWrite(f,&n,(Ptr)"\r"); }
            for (k = 0; k < shown; k++) {
                SilFailSnap *s = &gFailBlk.snap[k];
                L[0]=0; PApp(L,"  #"); PAppN(L,(long)s->seq);
                PApp(L," lba=");        PAppN(L,(long)s->lba);
                PApp(L," nblk=");       PAppN(L,(long)s->nblk);
                PApp(L, s->isWrite ? " WRITE" : " read");
                PApp(L," failWhere=");  PAppN(L,(long)s->failWhere);
                PApp(L," ataStatus=0x");PAppHex(L,s->failStatus);
                { long n=L[0]; FSWrite(f,&n,(Ptr)&L[1]); n=1; FSWrite(f,&n,(Ptr)"\r"); }
                L[0]=0; PApp(L,"     stage=");   PAppN(L,(long)s->stage);
                PApp(L," lvl=");        PAppN(L,(long)s->execLevel);
                PApp(L," onPio=");      PAppN(L,(long)s->pioThisReq);
                PApp(L," consecFail="); PAppN(L,(long)s->consecFail);
                PApp(L," shorts=");     PAppN(L,(long)s->shortsTotal);
                PApp(L," wedges=");     PAppN(L,(long)s->wedgesTotal);
                { long n=L[0]; FSWrite(f,&n,(Ptr)&L[1]); n=1; FSWrite(f,&n,(Ptr)"\r"); }
                L[0]=0; PApp(L,"     hwValid="); PAppN(L,(long)s->hwValid);
                PApp(L," SStatus=0x");  PAppHex(L,s->sstatus);
                PApp(L," SError=0x");   PAppHex(L,s->serror);
                PApp(L," BMDMA2=0x");   PAppHex(L,s->bmdma2);
                PApp(L," fifo=0x");     PAppHex(L,s->fifoCfg);
                { long n=L[0]; FSWrite(f,&n,(Ptr)&L[1]); n=1; FSWrite(f,&n,(Ptr)"\r"); }
            }
            L[0]=0; PApp(L,"  failWhere: 1=ENTRY POLL refused (the v137/v181 defect -- should never be 1)"
                           "  2=DRQ wait  3=completion  4=real ERR/DF");
            { long n=L[0]; FSWrite(f,&n,(Ptr)&L[1]); n=1; FSWrite(f,&n,(Ptr)"\r"); }
        } else if (gFailBlk.magic == SIL_FAILSNAP_MAGIC) {
            /* Say it POSITIVELY. A silent absence reads as "the block was never wired up". */
            L[0]=0; PApp(L,"=== HARD FAILURES THIS SESSION: ZERO (v182) ===");
            { long n=L[0]; FSWrite(f,&n,(Ptr)&L[1]); n=1; FSWrite(f,&n,(Ptr)"\r"); }
        }
        (void)FlushVol(NULL, gDVol);
    }
    gDLog = 0;                 /* nobody can log from here on, including via DWriteRaw */
    gLogQuiet = 1;
    if (f) { (void)FSClose(f); (void)FlushVol(NULL, gDVol); }
    gDVol = 0;
}

/* hex + ascii dump of n bytes (n<=64) after a label — for on-disk signatures */
static void DHex(const char *label, const UInt8 *b, int n)
{
    static const char hx[] = "0123456789ABCDEF";
    Str255 L; int i; L[0]=0; PApp(L,label);
    for (i=0;i<n && L[0]<248;i++){ L[++L[0]]=' '; L[++L[0]]=hx[(b[i]>>4)&0xF]; L[++L[0]]=hx[b[i]&0xF]; }
    if(L[0]<253){ L[++L[0]]=' '; L[++L[0]]='|'; }
    for (i=0;i<n && L[0]<254;i++){ char c=(char)b[i]; L[++L[0]]=(unsigned char)((c>=32&&c<127)?c:'.'); }
    if(L[0]<255) L[++L[0]]='|';
    DWrite(L);
}
/* v95: the same dump, ALWAYS emitted. DHex goes through DWrite, which is compiled out below log
 * level 2 -- which is exactly why v93's PIO discriminator printed no bytes and I read "returned 1"
 * as "the data is correct". The content oracle's evidence must survive the level we actually run. */
static void DHexRaw(const char *label, const UInt8 *b, int n)
{
    static const char hx[] = "0123456789ABCDEF";
    Str255 L; int i; L[0]=0; PApp(L,label);
    for (i=0;i<n && L[0]<248;i++){ L[++L[0]]=' '; L[++L[0]]=hx[(b[i]>>4)&0xF]; L[++L[0]]=hx[b[i]&0xF]; }
    if(L[0]<253){ L[++L[0]]=' '; L[++L[0]]='|'; }
    for (i=0;i<n && L[0]<254;i++){ char c=(char)b[i]; L[++L[0]]=(unsigned char)((c>=32&&c<127)?c:'.'); }
    if(L[0]<255) L[++L[0]]='|';
    DWriteRaw(L);
}

#if SIL_DRIVER_SELF_MOUNTS
/* ---- M6.2b: deferred auto-mount via the Notification Manager (no app) --------------- *
 * kInitialize AddDrive's our partition, but M6.2a proved the OS won't mount it that early:
 * the INIT parade runs before the File Manager is fully up at top level. So we arm a
 * one-shot NM here; it fires post-boot in the Finder's context (top level, File Manager
 * ready) and PBMountVol's our drive(s). No app. [[reference_os9_init_resident_driver]]
 * (Harmless in the probe/app path too: the app mounts immediately, then this NM fires and
 * PBMountVol on the already-mounted volume just returns an error.) */
static NMRec  gMountNM;
static short  gMountNMArmed = 0;
static short  gMountRefNum  = 0;

/* Separate flushed log ("SiI3512 Mount Log"), independent of the quiet driver log, written
 * only BEFORE and AFTER PBMountVol (never re-entrantly during a mount read). */
static short  gMLog = 0, gMVol = 0;
static void MWrite(const char *s)
{
    /* v71: mount-outcome narrative -- level 1 and up. Lower risk than the per-I/O log (it is
     * written only BEFORE and AFTER PBMountVol, never re-entrantly during a mount read), but it is
     * still synchronous File Manager work on the boot volume, so it goes at ship. */
#if SIL_LOG_LEVEL >= 1
    long n = 0, one = 1, d; char cr = '\r'; FSSpec sp;
    if (!gMLog) {
        if (FindFolder(kOnSystemDisk, kSystemFolderType, kDontCreateFolder, &gMVol, &d) != noErr) return;
        if (FSMakeFSSpec(gMVol, d, "\pSiI3512 Mount Log", &sp) == noErr) FSpDelete(&sp);
        if (FSpCreate(&sp, 'ttxt', 'TEXT', smSystemScript) != noErr) return;
        if (FSpOpenDF(&sp, fsRdWrPerm, &gMLog) != noErr) { gMLog = 0; return; }
    }
    if (gMLog) { while (s[n]) n++; (void)FSWrite(gMLog, &n, (Ptr)s);
        (void)FSWrite(gMLog, &one, (Ptr)&cr); (void)FlushVol(NULL, gMVol); }
#else
    (void)s;
#endif
}
static void MWriteX(const char *label, long v)
{
    char b[96]; int i = 0, j; static const char hx[] = "0123456789ABCDEF";
    while (label[i] && i < 72) { b[i] = label[i]; i++; }
    b[i++] = ' '; b[i++] = '0'; b[i++] = 'x';
    for (j = 28; j >= 0; j -= 4) b[i++] = hx[((unsigned long)v >> j) & 0xF];
    b[i] = 0; MWrite(b);
}

static pascal void MountNMResp(NMRecPtr nmReqPtr)
{
    QHdrPtr q; DrvQElPtr el; int mounted = 0;
    UInt32 findings;
    (void)nmReqPtr;
    MWrite("=== SiI3512 mount NM fired (post-boot, top level): mounting our drive(s) ===");

    /* v57/M6.2c: the INIT vehicle brings the card up at INIT time, but its memory decode is
     * DEAD by the time this post-boot NM reads it. ACA is now removed, so this is NOT the old
     * Audio-CD-Access D3 — it is the OS's own post-INIT-parade PCI/power/ATA finalization
     * disrupting our too-early INIT install. Two moves, in order:
     *   (1) DIAGNOSE to a flushed file — snapshot the card's PCI config with pure config
     *       cycles (which reach it even with memory decode dead), so the teardown state is
     *       captured on disk even if the mount read below bus-errors (crash-proof, unlike the
     *       MacsBug-only snap@ block). This is logged BEFORE any MMIO.
     *   (2) RECOVER — one full re-assert (wake D0 + restore decode/BAR + RE-MAP the logical
     *       BAR + re-init) before PBMountVol touches MMIO. The re-map is the new step the
     *       per-read sil_pci_reassert never did. */
    sil_pci_snapshot();                      /* pure config-space, no MMIO */
    MWriteX("  post-boot snapCmd  (cfg 0x04; want bits 1+2 set)", (long)gSil.snapCmd);
    MWriteX("  post-boot snapBar  (cfg 0x24; want == bar5cfg)",   (long)gSil.snapBar);
    MWriteX("  post-boot snapPmcsr (low 2 bits: 0=D0 .. 3=D3)",   (long)gSil.snapPmcsr);
    MWriteX("  bar5 logical (as mapped at INIT)",                 (long)(UInt32)gSil.bar5);
    MWriteX("  bar5cfg (INIT config 0x24)",                       (long)gSil.bar5cfg);
    MWriteX("  pmCap offset",                                     (long)gSil.pmCap);
    MWrite("  --> full recovery (wake/decode/BAR/re-map/re-init); MMIO begins now");
    findings = sil_remount_recover();
    MWriteX("  findings (1=D3 2=decodeOff 4=BARmoved 8=remapChanged)", (long)findings);
    MWriteX("  bar5 logical (after re-map)",                      (long)(UInt32)gSil.bar5);
    MWrite("  recovery survived MMIO; proceeding to PBMountVol");

    q = GetDrvQHdr();
    for (el = q ? (DrvQElPtr)q->qHead : 0; el; el = (DrvQElPtr)el->qLink) {
        if (el->dQRefNum == gMountRefNum) {
            ParamBlockRec pb; UInt8 *p = (UInt8 *)&pb; long j; OSErr me;
            for (j = 0; j < (long)sizeof(pb); j++) p[j] = 0;
            pb.volumeParam.ioVRefNum = el->dQDrive;
            me = PBMountVol((ParmBlkPtr)&pb);
            MWriteX("  drive#", (long)el->dQDrive);
            MWriteX("    PBMountVol result (0=ok, -55=already mounted)", (long)me);
            if (me == noErr) mounted++;
        }
    }
    MWriteX("=== mount NM done; volumes newly mounted=", (long)mounted);
    if (gMountNMArmed) { (void)NMRemove(&gMountNM); gMountNMArmed = 0; }
}

static void arm_mount_nm(short refNum)
{
    UInt8 *p = (UInt8 *)&gMountNM; long j;
    if (gMountNMArmed) return;
    gMountRefNum = refNum;
    for (j = 0; j < (long)sizeof(gMountNM); j++) p[j] = 0;
    gMountNM.qType  = 8;                        /* nmType */
    gMountNM.nmResp = NewNMUPP(MountNMResp);    /* mark/sound/str/icon/refCon left 0/NULL */
    if (gMountNM.nmResp && NMInstall(&gMountNM) == noErr) {
        gMountNMArmed = 1; DN("M6.2b: mount NM armed (fires post-boot) refNum=", (long)refNum);
    } else DS("M6.2b: NMInstall/NewNMUPP FAILED");
}
#endif /* SIL_DRIVER_SELF_MOUNTS */

/* ---- v44: Control/Status probe ring. Pure memory writes only, so it is SAFE to
 * record from inside a File Manager mount/file-op (unlike DWrite's FSWrite). Published
 * via Gestalt('Si3L'); the probe app dumps it after the mount to reveal the EXACT
 * csCodes the foreign-FS plugins issue — this is how the sibling USB2 project found the
 * CD-ROM Controls (104/125) behind the "audio CD" misID. ---- */
#define SIL_CS_CAP 64                       /* power of two */
/* ★ v103: +usec per record, so ANY run yields real throughput instead of an estimate. Timing is the
 * one number this driver has never measured -- the File-Manager op log that was supposed to carry it
 * goes through DWriteRaw, which gLogQuiet suppresses, so every throughput figure so far has been my
 * arithmetic rather than the machine's. ⚠ The magic is bumped to 'Si3M' because the record grew: an
 * older dumper now REFUSES the ring instead of silently misreading it by 4 bytes per row. */
typedef struct { short kind, csCode, ioVRefNum, pad; long p0, p1, usec; } SilCsRec;   /* 20 B */
typedef struct { UInt32 magic, count, cap; SilCsRec recs[SIL_CS_CAP]; } SilCsLog;
#define SIL_RING_MAGIC 0x5369334dUL   /* 'Si3M' */
static SilCsLog gCsLog;
static void cslog(short kind, ParmBlkPtr pb)   /* kind: 1 = Status, 2 = Control */
{
    SilCsRec *r = &gCsLog.recs[gCsLog.count & (SIL_CS_CAP - 1)];
    r->kind = kind; r->csCode = pb->cntrlParam.csCode; r->ioVRefNum = pb->cntrlParam.ioVRefNum; r->pad = 0;
    r->p0 = ((long)(unsigned short)pb->cntrlParam.csParam[0] << 16) | (unsigned short)pb->cntrlParam.csParam[1];
    r->p1 = ((long)(unsigned short)pb->cntrlParam.csParam[2] << 16) | (unsigned short)pb->cntrlParam.csParam[3];
    r->usec = 0;                          /* v103: Status/Control calls are not timed */
    gCsLog.count++;
    /* v109: also into the fixed-size tail in the health block, so ONE MacsBug dm reads it. */
    { UInt32 i = gHealth.csCount & 7UL;
      gHealth.lastCsKind[i] = ((UInt32)kind << 16) | (UInt32)(unsigned short)r->csCode;
      gHealth.lastCsP0[i]   = (UInt32)r->p0;
      gHealth.csCount++; }
}

/* v67: kRead-path stage trace. Memory-only (pushes into the Si3L ring the app already dumps),
 * so it is hang-safe at mount time where DWrite/FSWrite is suppressed by gLogQuiet. gIoStage
 * records how far disk_rw got; iolog() records one entry per disk_io call as csCode = 700+stage
 * (709 = success), p0 = lba — so a failing File-Manager mount read shows WHERE disk_rw returned 0
 * (703 = sil_dma_prepare failed, 704 = sil_ata_rw_dma failed). */
static short gIoStage = 0;
/* ★★★★★ v99 -- THE RING IS THE ONLY INSTRUMENT THAT WORKS AT MOUNT TIME, so make it carry enough.
 * v98's "unconditional" FM-op logging never appeared in a single line, because DWriteRaw bails when
 * gLogQuiet is set -- which happens at the end of kInitialize, i.e. before the mount. The comment
 * three lines above DWriteRaw even says "Nothing else may use DWriteRaw", and the gate exists for a
 * real reason: a log write at mount time re-enters the File Manager (the v58 freeze). So File-Manager
 * ops CANNOT be logged to a file, full stop. This ring is memory-only, touches nothing, is tagged
 * 'Si3L' and published via Gestalt -- findable in MacsBug with  f 1C00000 800000 'Si3L'  -- and it
 * keeps recording after the probe has quit, which is exactly when the Finder's crash happens.
 * p1 now packs the detail the last three runs lacked: block count, result, wide-positioning flag and
 * direction, so the final records name the operation that killed the machine. */
static void iolog(UInt32 lba, short code, UInt32 detail, UInt32 usec)
{
    SilCsRec *r = &gCsLog.recs[gCsLog.count & (SIL_CS_CAP - 1)];
    r->kind = 2; r->csCode = code; r->ioVRefNum = gIoStage; r->pad = 0;
    r->p0 = (long)lba; r->p1 = (long)detail; r->usec = (long)usec;
    gCsLog.count++;
}
#define IOLOG_DETAIL(nblk, ok, wide, isWrite) \
    (((UInt32)(nblk) & 0xFFFFUL) | (((UInt32)((ok) & 3)) << 16) | \
     ((UInt32)((wide) ? 1UL : 0UL) << 24) | ((UInt32)((isWrite) ? 1UL : 0UL) << 25))

/* ---- drive table (drive# -> port, partition start) ---- */
typedef struct { UInt8 inUse, port; short driveNum; UInt32 partStart, partCount; } sil_drive;
static sil_drive gDrives[SIL3512_N_PORTS * 2];
static int gNDrives = 0;
static UInt32 gWrLogCtr = 0;   /* v28: throttle bulk-write logging (DIZero) */

/* ★★★ v71 (USB2 b15) — the kDriveIcon/kMediaIcon response blob, one per drive.
 * Layout is fixed by the Device Manager: a 256-byte 'ICN#' (32x32 1-bit icon then its 32x32 mask)
 * followed IMMEDIATELY by a Pascal string naming where the drive physically lives. It must be static
 * (the caller keeps the pointer after we return) and filled without allocating or touching the File
 * Manager, so it is safe from any execution level.
 * The icon is left BLANK deliberately: a zeroed ICN#/mask is a well-formed icon that simply draws as
 * nothing, and the defect being fixed here is a caller rendering GARBAGE from an unfilled csParam --
 * not a missing picture. Drawing real art is a cosmetic follow-up, and inventing 256 bytes of icon by
 * hand is exactly the kind of unverifiable change that has no place in a boot-path driver. */
/* ★ v75: the user's hand-made eSATA disk icon (ICN# -16455 from the "eSATA disk" custom-icon file
 * on the Pi share, extracted from its resource fork). 32x32 1-bit icon then its mask -- exactly the
 * 256 bytes the kDriveIcon/kMediaIcon response wants. Replaces the deliberately-blank v71 icon now
 * that a real, user-authored one exists. */
static const UInt8 gESataIcn[256] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x70, 0x47, 0xC4, 0x00, 0x88, 0xA1, 0x0A,
    0x38, 0x80, 0xA2, 0x0A, 0x64, 0x61, 0x22, 0x12,
    0x7C, 0x13, 0xE2, 0x3E, 0x41, 0x12, 0x24, 0x22,
    0x38, 0xE4, 0x24, 0x42, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x07, 0xFF, 0xFF, 0x00,
    0x0C, 0x00, 0x01, 0x80, 0x18, 0x00, 0x00, 0xC0,
    0x30, 0x00, 0x00, 0x60, 0x60, 0x00, 0x00, 0x30,
    0xC0, 0x00, 0x00, 0x18, 0x80, 0x00, 0x00, 0x08,
    0x80, 0x00, 0x00, 0x08, 0x95, 0x7F, 0xFF, 0xF8,
    0x80, 0x00, 0x00, 0x0C, 0x80, 0x00, 0x00, 0x0E,
    0x8C, 0x00, 0x00, 0x0F, 0x8C, 0x00, 0x00, 0x0F,
    0x80, 0x00, 0x00, 0x0F, 0x80, 0x00, 0x00, 0x0F,
    0xFF, 0xFF, 0xFF, 0xFF, 0x3F, 0xFF, 0xFF, 0xFE,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x07, 0xFF, 0xFF, 0x00,
    0x0F, 0xFF, 0xFF, 0x80, 0x1F, 0xFF, 0xFF, 0xC0,
    0x3F, 0xFF, 0xFF, 0xE0, 0x7F, 0xFF, 0xFF, 0xF0,
    0xFF, 0xFF, 0xFF, 0xF8, 0xFF, 0xFF, 0xFF, 0xF8,
    0xFF, 0xFF, 0xFF, 0xF8, 0xFF, 0xFF, 0xFF, 0xF8,
    0xFF, 0xFF, 0xFF, 0xFC, 0xFF, 0xFF, 0xFF, 0xFE,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0x3F, 0xFF, 0xFF, 0xFE,
};
static struct { UInt8 icon[256]; UInt8 where[32]; } gIconWhere[SIL3512_N_PORTS * 2];
static void icon_where_fill(int dv)
{
    UInt8 *w = gIconWhere[dv].where;
    int n = 0;
    const char *s = "SATA bus, drive ";
    { int k; for (k = 0; k < 256; k++) gIconWhere[dv].icon[k] = gESataIcn[k]; }  /* v75: the real icon */
    while (s[n] && n < 24) { w[1 + n] = (UInt8)s[n]; n++; }
    w[1 + n] = (UInt8)('1' + (dv & 7)); n++;      /* per-drive, so two drives never look like one */
    w[0] = (UInt8)n;                              /* Pascal length byte */
}

/* ★★★ v75 -- THE WIDE-POSITIONING FIX (data integrity; ported verbatim from usb_disk.c pb_block).
 * Our partition is ~112 GiB but ioPosOffset is a SIGNED 32-bit byte offset: beyond 2 GiB the File
 * Manager sets kUseWidePositioning and puts the true 64-bit offset in XIOParam.ioWPosOffset -- at
 * the same struct offset, whose HIGH word overlays ioPosOffset. v74 ignored wide mode entirely, so
 * a wide access read ioWPosOffset.hi (= 0 below 4 GiB) and landed on partition block 0. That is
 * exactly why Disk First Aid said "this is not an HFS disk": its Verify reads the ALTERNATE volume
 * header near the END of the volume (wide), and we handed it the boot block instead. A wide WRITE
 * would have smashed the volume header -- the copies survived only because a fresh volume allocates
 * low, below 2 GiB, in plain mode. The (UInt32) cast also fixes the 2-4 GiB sign-wrap in plain mode. */
static UInt32 pb_block(ParmBlkPtr pb)
{
    if (pb->ioParam.ioPosMode & kUseWidePositioning) {
        XIOParam *x = (XIOParam *)pb;
        return ((UInt32)x->ioWPosOffset.lo >> 9) | ((UInt32)x->ioWPosOffset.hi << 23);
    }
    return ((UInt32)pb->ioParam.ioPosOffset) / 512UL;
}

/* ★★★ v106: the byte offset WITHIN the block that pb_block() rounded away. pb_block divides by 512 and
 * discards the remainder, so a request that does not start on a block boundary was silently served
 * from the START of the block -- wrong data, reported as success. Same family of defect as the
 * sub-block request returning "success, zero bytes": both hand the caller bytes it did not ask for and
 * cannot tell apart from the bytes it did. */
static UInt32 pb_skew(ParmBlkPtr pb)
{
    if (pb->ioParam.ioPosMode & kUseWidePositioning) {
        XIOParam *x = (XIOParam *)pb;
        return (UInt32)x->ioWPosOffset.lo & 511UL;
    }
    return ((UInt32)pb->ioParam.ioPosOffset) & 511UL;
}

static UInt8  gPartBlk[512];
static UInt32 gSubBlockReqs = 0, gUnalignedReqs = 0;
static int disk_rw(int port, UInt32 lba, UInt32 nblocks, UInt8 *buf, int isWrite);  /* v106 fwd */

/* ★★★★★ v106 -- SERVICE A REQUEST THAT IS NOT BLOCK-ALIGNED, instead of quietly mangling it.
 * Whole-block reads into a scratch, copying only the slice the caller asked for. Slow (one block per
 * iteration) and deliberately so: the ring has never once shown a partial request from OS 9's HFS+
 * code, which does everything in 512-byte multiples, so this path exists for correctness with
 * raw-access tools like Disk First Aid rather than for throughput.
 * ⚠ WRITES ARE REFUSED here, on purpose. Servicing an unaligned write needs read-modify-write, and a
 * read-modify-write done wrong CORRUPTS neighbouring data rather than merely failing. Nothing in the
 * File Manager's HFS path needs it; an honest error is the right answer until something does. */
static int disk_rw_unaligned(int port, UInt32 lba, UInt32 skew, UInt32 nbytes,
                             UInt8 *buf, int isWrite)
{
    UInt32 done = 0;
    if (isWrite) return 0;
    while (done < nbytes) {
        UInt32 off = (done == 0) ? skew : 0;
        UInt32 n   = 512UL - off;
        if (n > nbytes - done) n = nbytes - done;
        if (!disk_rw(port, lba, 1, gPartBlk, 0)) return 0;
        BlockMoveData(gPartBlk + off, buf + done, (long)n);
        done += n; lba++;
    }
    return 1;
}

static sil_drive *find_drive(short driveNum)
{
    int i; for (i = 0; i < gNDrives; i++)
        if (gDrives[i].inUse && gDrives[i].driveNum == driveNum) return &gDrives[i];
    return 0;
}

/* pick a drive number not already in the drive queue (scan for max, +1). */
static short pick_drive_num(void)
{
    QHdrPtr q = GetDrvQHdr();
    DrvQElPtr el = q ? (DrvQElPtr)q->qHead : 0;
    short mx = 4;                       /* keep clear of floppy numbers 1..4 */
    while (el) { if (el->dQDrive > mx) mx = el->dQDrive; el = (DrvQElPtr)el->qLink; }
    return (short)(mx + 1);
}

/* v42: DMA staging (bounce) buffer for READS. The mount freeze survives every
 * driver-behavior change (format, 'minf', re-entrant logging), so the remaining
 * difference from the PROVEN USB2 FAT-mount path is the ONE thing only this driver
 * does: bus-master DMA DIRECTLY into the File Manager's mount buffer (LockMemory +
 * GetPhysical + DMA + unwire on memory the FM is actively using mid-mount). Here we
 * DMA into our OWN static buffer and CPU-copy into the FM buffer, so the FM buffer
 * is only ever touched by a plain memory store (like USB2's staged transfer). If
 * this clears the freeze, direct-DMA-into-the-FM-buffer was the cause. */
/* ★ v88: gBounce is retired. The staging buffer now lives in sil3512_os.c -- allocated once at
 * bring-up, page-aligned, wired for life, and PROVEN physically contiguous -- so every DMA uses a
 * single-entry PRD. gStageP is resolved at scan time; the old static array could never be either
 * aligned or contiguous, which is what the v87 ladder exposed at the 1-page boundary. */
int gDmaVerbose = 0;                    /* v89: set only around the size-ladder reads */
int gDmaBroken  = 0;                    /* v94: latched after 3 short transfers -> reads go PIO */
/* ★ v95: hard-off switch for the PIO fallback. Set around every DMA experiment: v94 measured
 * its own fallback instead of the DMA engine and drew the wrong conclusion from it. A test of
 * mechanism X must not silently route around X. */
int gPioNoFallback = 0;
/* ★★★★★ v129 -- THE HYBRID GATE. DMA IS NOW THE DEFAULT, BUT ONLY WHERE IT IS PROVEN.
 * v128 swept single-chunk DMA under UDMA against a byte-compare oracle and found a hard, clean edge:
 *   8/16/24/32/48/64/96 sectors  -> 6/6, content MATCHES PIO, zero wedges, zero fallbacks, ~18 MB/s
 *   128 sectors (65536 B)        -> 0/6, wedges+1 shorts+1
 * The 128 failure is the 16-bit PRD length field, not a hardware wall: one entry can express at most
 * 65535 bytes (0 conventionally meaning 64 KB, which this engine evidently does not honour). We simply
 * never ask for it.
 * ⚠ AND MULTI-CHUNK DMA STILL WEDGES. v127 proved that separately: with the cap at 24, a 128-block
 * request became six back-to-back chunks and wedged at lba 270400 (wedgeResets=1). Single-chunk at 24
 * is 6/6 clean, so the fault is in the chunk-to-chunk TRANSITION, not in transfer size. Until that is
 * fixed, a request may use DMA only if it fits ENTIRELY in one chunk.
 * ⇒ THE RULE: DMA when nblocks <= kSilDmaMaxReq, PIO otherwise. PIO has never truncated at any size
 * (the v97 ladder passed 1..128 blocks) so the large-request path keeps the fully proven transport,
 * and the common case -- File Manager requests well under 48 KB -- gets ~9x the throughput.
 * gSilUsePio remains the master override: set it to 1 and everything goes PIO exactly as v97-v128. */
int gSilUsePio     = 0;   /* v129: DMA is the default, bounded by the gate below (v97-v128: was 1) */
/* ★★★★★ v150 -- RAISED 96 -> 128 SO REAL FILE I/O CAN USE DMA AT ALL. At 96 a 64 KB File Manager
 * request (128 blocks) exceeds the gate and takes PIO, so the headline case -- copying a large file --
 * would still crawl at 2 MB/s while the 22 MB/s applied only to requests under 48 KB. 128 blocks is
 * the staging buffer's full size, and at cap 24 it is 6 chunks; v149's mapped regime ran 4 chunks per
 * request with ZERO real DMA fallbacks, and v146 proved multi-chunk works (2 and 4 chunks clean).
 * ⚠ "6 should work because 4 did" is an inference, not a measurement, and that phrasing has cost boots
 * before. IF HARDENING FAILS, DROPPING THIS BACK TO 96 IS THE FIRST THING TO TRY -- stated here so the
 * fallback position is on the record rather than rediscovered. */
/* ★★★★★ v160 -- THE REQUEST GATE IS RETIRED (65535 = no request-size PIO demotion). Its two
 * historical reasons are both dead: the v127 "multi-chunk wedges" fear was disproven (v146 2/4-chunk,
 * v158 M2 6-chunk trains 32/32, M1 32 sequential single commands), and the v129-era "PIO above the
 * gate keeps the proven transport" inverted once the census showed PIO-above is the SLOWER, LONGER
 * deferred-task residency: a 482 KB request is ~240 ms of level-2 PIO today vs ~6 ms of DMA at
 * v158's measured 85.3 MB/s. Every request is now DMA-eligible; pathology is governed where it
 * actually lives -- per CHUNK, by the direction proof flags, the level rule (never at hw-interrupt),
 * the armed fallback, and the v159 time-bounded latch. The chunk loop bounds every command at the
 * staging buffer regardless of request size. Census (v153b/v155 boots): Finder copies average
 * 783-964 blocks per request; nothing real approaches this bound. */
#define kSilDmaMaxReq  65535UL /* v160: gate retired -- transport is governed per chunk (was 128) */
/* ★★★★★ v151 -- THE CHUNK CAP IS NOT THE REQUEST GATE, AND CONFLATING THEM SHIPPED A BROKEN CONFIG.
 * kSilDmaMaxReq is the largest REQUEST admitted to DMA. kSilDmaChunk is the largest SINGLE ATA
 * COMMAND. They are different quantities and only the second one was ever validated.
 * v150's shipping-config code said gSilMaxSect = kSilDmaMaxReq, so raising the gate 96 -> 128 silently
 * raised the CHUNK CAP to 128 as well -- and 128 blocks is 65536 bytes, exactly the PRD 16-bit length
 * overflow v128 measured at 0/6 FAILED. It also left latency at 16, which v142 proved supports only
 * cap=2. So every 64 KB Finder request attempted DMA, truncated, and fell back to PIO. Five hardening
 * tests passed and the 500 MB copy was slow because bulk I/O never used DMA at all.
 * ⇒ The validated pair is cap 24 / latency 128 (v142's monotonic grid, v149's 64/64 at 22 MB/s with
 * zero real fallbacks). Name them, use them, and never derive the cap from the gate again.
 * ⚠ The one genuinely reassuring thing: correctness held through all five tests WHILE the driver was
 * misconfigured into near-total fallback. The fallback absorbed a broken DMA config without a single
 * wrong byte, which is the strongest evidence yet that the mechanism is sound. */
/* ★★★★★ v160 -- THE CHUNK IS 128 (one full staging buffer per ATA command). The v149-era 24 was
 * "the largest single command that does not truncate" measured with the 16-BIT PRD ENCODING and
 * before latency 128 was standard. With the 31-bit encoding (v156 control-proven: the 64 KB wall was
 * our length mask, not silicon) and latency 128:
 *   - MAPPED: 128-blk single commands are 52/52 byte-clean across v157+v158, at 85.3 MB/s measured
 *     DMA-only incl. the staging memcpy (v158 M1) -- and they BEAT cap-24 chunk trains (73.1).
 *   - UNMAPPED: hostile at EVERY size (v157: even 24 fails ~30% under noFallback) -- so the chunk
 *     size does not buy safety there; the armed fallback + v159 latch govern it, measured at 86 ms
 *     worst per event at task level (v158 U) and 72 ms at level 2 (v159b harness).
 *   - Linux (sata_sil.c, read directly) runs up to 65,535-sector commands on this chip; 128 sits
 *     500x inside the silicon's envelope. Our old caps were OUR bus phenomena, now measured.
 * kSilDmaLatency stays 128 (v142 grid; every clean run since). */
/* ★★★★★ v161 -- BACK TO 24. v160's chunk 128 HUNG THE DESKTOP LOAD with the volume present (live
 * cursor, boot volume icon only, Finder blocked; booted clean with the drive disconnected).
 * THE MECHANISM, from data already in hand: requests <= 24 blocks issue IDENTICAL commands at either
 * chunk setting (n = min(request, chunk)), so the change only touched requests ABOVE 24 blocks -- and
 * on RECENTLY-WRITTEN data the SSD serves those from its cache at LINE RATE, the same delivery speed
 * as the unmapped zeros, which the v157 curve measured killing 64 KB commands (~100% short) while
 * 24-block commands survive it. The desktop DB and catalog are the hottest data on the volume and
 * exactly what the Finder reads at desktop load: v160 turned each such read into a
 * short+recover+fallback cycle. At chunk 24 the production short rate on real traffic was ~0.3%
 * (v153b: dmaShorts=1 across a full desktop-load + 522 MB copy session) -- absorbed invisibly.
 * ⇒ THE TRADE: 128 bought +17% on COLD bulk (85.3 vs 73.1 MB/s, v158 M1 vs M2) and a desktop grind
 * on HOT data. Bulk copies now ride M2's measured 73.1 MB/s chunk trains. If the +17% is ever wanted
 * back, the path is an ADAPTIVE chunk (drop to 24 on a short, climb on quiet), not a fixed 128.
 * (v160's other three changes stay, each on its own proof: deferred DMA [v159b recovAtLvl2],
 * retired gate [PIO-above was the slower DT residency], PRD32 default [dormant below 64 KB chunks,
 * identical dwords -- kept for the adaptive future].) */
#define kSilDmaChunk   24UL   /* v161: the hot-data-safe command size (v160's 128 ground the desktop) */
#define kSilDmaLatency 128    /* v142-validated: PCI bus-hold that lets the FIFO drain */

/* ★★★★★ v130 -- PER-DIRECTION PROOF FLAGS. THIS EXISTS BECAUSE v129 CORRUPTED A USER'S VOLUME.
 * WHAT HAPPENED: v128 swept single-chunk DMA and proved it correct to 96 blocks with a byte-compare
 * oracle -- but every call in that sweep was disk_rw(..., 0), a READ. Not one DMA write was ever
 * measured, at any size. v129's gate then read only gSilUsePio and nblocks, never isWrite, so it
 * routed WRITES down a DMA path that had never moved a single verified byte. The user copied a 521 MB
 * image onto the disk, copied it back, and hit a disk error near the end; the volume then had to be
 * erased, and DFA could not read it afterwards.
 * WHY THE INTERLOCK DID NOT CATCH IT: TEST 2 gates writes via gSilWriteEnabled, and it passed -- but
 * TEST 2 calls sil_ata_write_pio EXPLICITLY. It certifies the PIO write path, which the gate then
 * bypassed. "*** WRITES ENABLED (both self-tests passed) ***" was true and completely irrelevant.
 * The project already knew DMA writes were dangerous: see the v43 note below -- writes once "DMA'd
 * directly and empty-trash then crashed", which is why both directions stage symmetrically.
 * ⇒ THE FIX IS NOT JUST "WRITES GO PIO". It is that the gate can no longer admit a transport nobody
 * measured. Each direction carries an explicit flag naming the evidence for it, and a direction with
 * no evidence is FORCED to PIO by construction. Flipping one of these to 1 is a deliberate, reviewable
 * act that must cite a hardware run -- not something that happens by omission.
 * ⚠ DO NOT SET kSilDmaWriteProven TO 1 UNTIL A RUN HAS BYTE-COMPARED DMA WRITES the way v128 did for
 * reads: write a known pattern by DMA, read it back by PIO, compare, at every size up to the cap --
 * and on an EXPENDABLE volume, because the failure mode is silent corruption of real data. */
/* ★★★★★ v133 -- READ DMA IS WITHDRAWN. v128's "6/6, byte-compared" was CORRECTNESS AT ONE ADDRESS, and
 * I read it as reliability. It was six reads at one low LBA; DFA does millions across the whole disk.
 * The v132 ladder produced exactly one genuine failure -- a DMA read at lba 58,610,412 with
 * dmaShorts=1 -- and every "PIO=FAIL" line after it was collateral: the ladder never reset the engine
 * between steps, so once that DMA wedged the drive everything inherited a wedged drive. The final
 * beacon site=1 is the ENTRY READY-POLL, i.e. waiting for a drive that never came back, before any LBA
 * was programmed. So: no addressing defect was ever demonstrated (PIO is now proven to 58.6M, 13x
 * beyond anything previously tested), and the one real defect is a DMA short.
 * That reconciles the whole series: v126 all-PIO is DFA-clean, while v129/v130/v131 each enabled DMA
 * reads and each failed DFA identically -- a short wedges the drive, nothing recovers, the read errors
 * and the volume leaves the desktop.
 * ⚠ LIKELY MECHANISM, and it points at my own cap change: the v96 sweep chose cap=24 because "the SATA
 * link outruns this card's drain to a shared 33 MHz PCI bus, so a command longer than the card's
 * bus-hold budget overruns the FIFO and truncates" -- which is precisely a short transfer. v129 raised
 * the cap to 96 on the strength of a six-read sample. A longer command has more opportunity to overrun,
 * and 48 KB is four times the drain budget v96 measured.
 * ⇒ Reads go back to PIO until a run demonstrates RELIABILITY -- sustained, across the device, with
 * recovery between steps -- not correctness at a point. [[feedback_measure_every_direction_before_enabling]] */
/* ★★★★★ v150 -- DMA READS ARE NOW PROVEN, AND HERE IS THE RUN THAT EARNED IT.
 * v149, sustained soak, DMA reads at cap 24 / latency 128 with the PIO fallback ARMED:
 *     MAPPED   lba 4460608    ok=64/64  mismatch=0  22588 KB/s   chunks=256 fellback=4  wedges+0
 *     UNMAPPED lba 117220824  ok=64/64  mismatch=0   1789 KB/s   chunks=256 fellback=255 wedges+3
 * 22 MB/s sustained over 3 MB (a 167 ms sample, clear of quantisation, and consistent with v134's
 * 18.75 MB/s over 24 MB). The mapped regime's 4 "fallbacks" are the oracle's own PIO reference reads
 * at k=0,16,32,48 -- so it had ZERO real DMA fallbacks: 256/256 chunks served by DMA.
 * The unmapped regime truncates ~98% of chunks and falls back, costing 13% against pure PIO, and
 * returns CORRECT DATA every time. hard-fail=0 and mismatch=0 in BOTH regimes.
 * ⇒ Correctness here is guaranteed by the FALLBACK, not by DMA never failing -- which is why this can
 * ship where every earlier attempt could not. There is no path back to the original symptom: a
 * truncated chunk retries as PIO and returns the right bytes.
 * ⚠ READS ONLY. kSilDmaWriteProven stays 0 and has never been measured; v129 enabled writes on
 * read-only evidence and corrupted a user's volume. */
#define kSilDmaReadProven   1   /* v149: 64/64, 0 mismatches, 22 MB/s mapped, correct unmapped */
#define kSilDmaWriteProven  0   /* NEVER MEASURED. v129 shipped this as "1" by omission -> corruption */
/* ★★★★★ v131 -- EXECUTION LEVEL IS THE THIRD PROOF DIMENSION, and missing it is the SAME MISTAKE AS
 * v129 IN A DIFFERENT AXIS. v128's sweep ran entirely at TASK level, inside kOpen. v129/v130 then let
 * DMA serve requests at ANY execution level, because the gate asked about direction and size and never
 * about gSilIntLevel. Under v130 -- writes safely back on PIO -- DFA Verify still failed and DFA Repair
 * still made the volume vanish, which is what a wedged read at interrupt level looks like.
 * Two facts make interrupt-level DMA the prime suspect rather than a guess:
 *   - kSilIntLevelMaxBlk (8 blocks) was sized as "~2 ms of blocked interrupts at the measured
 *     1.9 MB/s" -- calibrated for PIO. It says nothing about a DMA engine we spin-wait on.
 *   - the pre-op check logs "link down at INTERRUPT level -> no recovery, soft fail": at interrupt
 *     level there IS no recovery path, so a wedge soft-fails the DEVICE. A device that soft-fails is a
 *     volume that disappears from the desktop, which is precisely the reported symptom.
 * ⇒ DMA is confined to task level until a run measures it above task level. Same rule as the
 * direction flags: an unmeasured context gets the proven transport, by construction, not by intent.
 * [[feedback_measure_every_direction_before_enabling]] -- this is its execution-level corollary. */
/* ★★★★★ v152 -- THE LEVEL RESTRICTION IS WHY THE 22 MB/s NEVER APPEARED IN PRODUCTION, AND IT WAS
 * BUILT ON A THEORY THAT WAS LATER DISPROVED.
 * v151 confirmed the config took (cap=24, latency=128, gate<=128) and that TASK-LEVEL reads use DMA
 * (census dmaRd=6, pioRd=0). Yet copying off the disk stayed at 2 MB/s. The transports line says why:
 * "DMA at TASK LEVEL ONLY". The Finder's copies are ASYNCHRONOUS, so they arrive below task level and
 * go to the Deferred Task (gSilIntLevel = 2) -- where this flag forces PIO. Every production read.
 * ⇒ So my soaks measured task-level DMA at kOpen and shipped a driver that never uses task level for
 * real I/O. That is the same "measured one context, enabled another" error as v129 (measured reads,
 * enabled writes) and v131 (measured task level, enabled all levels), in a third guise.
 * ⚠ AND THE JUSTIFICATION IS GONE. v131 added this because I hypothesised interrupt-level DMA caused
 * the DFA failure. v137-v149 established the real cause -- FIFO truncation on fast unmapped reads,
 * absorbed by the PIO fallback -- so the level restriction was a precaution against something else
 * entirely. It was never shown to be necessary.
 * ⇒ Level 2 is the DEFERRED TASK, which v115 chose precisely because it "runs after interrupt handling
 * WITH INTERRUPTS ENABLED -- the context a polled PIO transfer actually needs". If polled PIO is safe
 * there, a polled DMA with the same completion discipline is too. Level 1 is the genuinely dangerous
 * one (bounded inline at hardware-interrupt level, where sil_port_linkup must not run because Delay()
 * is task-only) and STAYS forbidden.
 * ⚠ This is still an inference until measured, which is why v152 logs the transport AND the level of
 * the first production operations. If they come back "via PIO intLevel=2" the fix did not take; if
 * "via DMA intLevel=2" it did. No more guessing from throughput. */
/* ★★★★★ v154 -- REVERTED TO 0. THE v152 INFERENCE WAS WRONG, AND IT COST THE USER A FAILED COPY AND
 * A "THERE IS A PROBLEM WITH THE DISK" ALERT.
 * "If polled PIO is safe there, a polled DMA with the same completion discipline is too" -- the
 * completion discipline IS the same, but the FAILURE discipline is not, and that is the half I did
 * not audit. A PIO failure needs no COMRESET; a DMA short does. And BOTH wedge-recovery sites in
 * sil3512_ata.c gate their COMRESET + wait_ready on `!gSilIntLevel` -- the v119 comment right below
 * the level classification says so in as many words: "Both levels keep the recovery paths blocked --
 * Delay() is illegal at deferred-task time too." So v152 sent DMA into a context where its one
 * recovery path is structurally skipped. CLAUDE.md's rule -- re-run the reachability audit after
 * moving ANY work between execution levels -- names exactly this, and I did not re-run it.
 * WHAT HAPPENED (v153b, census-proven, every counter accounted for): a copy's small async reads ran
 * DMA at level 2; one of 338 shorted (the known rare FIFO overrun); the handler stopped the engines,
 * SKIPPED recovery, and returned -- leaving the device in aborted-command state: READY with ERR
 * latched, instantly aborting every subsequent command. The next 4 ops (including the desktop-DB
 * writes at the copy's tail) passed the entry poll and died in 13 us each -- rejReason=10,
 * consecFail=3, wedgeResets STILL 1, which is what proves the entry polls passed and no further
 * recovery was even attempted. The Finder saw the errors and flagged the volume.
 * Why the short is PROVEN to have been at level 2: the fast-ERR cascade requires SKIPPED recovery;
 * recovery skips only below task level; and DMA never runs at level 1. At level 0 the v136/v137
 * recovery would have cleared it and the fallback would have absorbed the chunk invisibly -- as it
 * did in every copy v133-v151.
 * Why v152 itself survived: shorts run ~1 in ~340 small reads. It rolled the same dice and won --
 * the v145 "20/20 CLEAN was luck" lesson, again.
 * ⇒ THE COST OF THIS REVERT IS ZERO TODAY: bulk requests average 783 blocks (census), which exceeds
 * the 128-block gate, so bulk I/O was PIO regardless -- deferred DMA was buying microseconds on
 * metadata while carrying this bomb.
 * ⇒ DO NOT SET THIS BACK TO 1 until the wedge-recovery sites in sil3512_ata.c are legal at level 2
 * (Microseconds-based waits, bounded for a deferred task, or a queued task-level recovery) AND a run
 * has measured a forced short at level 2 recovering cleanly. Until then, an unmeasured context gets
 * the proven transport, by construction. [[feedback_no_partial_fixes_that_reproduce_the_symptom]] */
/* ★★★★★ v160 -- BACK TO 1, WITH THE v154 CONTRACT SATISFIED IN FULL. The contract read: "DO NOT SET
 * THIS BACK TO 1 until the wedge-recovery sites are legal at level 2 AND a run has measured a forced
 * short at level 2 recovering cleanly." Both halves are now facts, not intentions:
 *   1. LEGAL: v159 converted the one Delay() in the chain (linkup's 2 ms COMRESET assert) to a spin;
 *      wait_ready/entry polls were always spins; both recovery sites gate `!= 1` with level-aware
 *      budgets (250/500 ms at level 2). The scripted reachability audit walked 21 functions from the
 *      level-2 set: no Delay, no File Manager, no allocators (commit f9a03e3).
 *   2. MEASURED: the v159b harness forced 64 KB unmapped DMA reads inside a real DeferredTask;
 *      two genuinely shorted and BOTH recovered AT LEVEL 2 (recovAtLvl2+2, the direct witness),
 *      both ops served by the fallback, zero errors, worst-op 72 ms -- faster than the 86 ms
 *      task-level recovery v158 measured.
 * Level 1 (true hardware interrupt) stays forbidden, forever: spinning there blocks the world. */
#define kSilDmaAllowDeferred 1  /* v160: DMA at levels 0 and 2 (v159b-proven); never at 1 */
/* Per-request decision, computed once at the top of disk_rw. The driver is synchronous -- one command
 * at a time, the invariant the shared staging buffer already relies on -- so a single static is safe
 * here, and it keeps the gate in ONE place instead of scattered size tests. */
static int gPioThisReq = 1;
static UInt32 gDmaReqs = 0, gPioReqs = 0;      /* read census  */
static UInt32 gDmaWrites = 0, gPioWrites = 0;  /* write census -- split out at v130, because v129's
                                                * single pair could not show that WRITES were the
                                                * direction going down an unmeasured path */
/* ★★★★★ v147 -- A READS-ONLY RUNTIME OVERRIDE, so a measurement can exercise the SHIPPING
 * configuration without setting a compile-time proof flag. Testing "DMA primary + PIO fallback armed"
 * needs the gate to admit DMA -- but with kSilDmaReadProven at 0 the gate forces PIO, and gPioNoFallback
 * = 0 (fallback armed) means the PIO branch is genuinely taken, so the run would measure PIO and report
 * a triumphant number that means nothing. That is the trap documented at the gate.
 * ⚠ Setting kSilDmaReadProven = 1 instead would be wrong twice: it changes the SHIPPING default, and
 * scripts/check-measure-block.py rightly refuses to stage a build with a proof flag set.
 * ⇒ So: a runtime flag, set only inside the measurement block and cleared on every exit. It deliberately
 * CANNOT affect writes -- the isWrite arm of the gate still consults kSilDmaWriteProven alone, because
 * DMA writes have never been measured and v129 corrupted a volume when they were enabled by omission. */
int gSilTestForceDmaReads = 0;
/* v159: harness-only override letting the L2R block exercise DMA at deferred level while the
 * SHIPPING flag (kSilDmaAllowDeferred) stays 0. Same pattern as gSilTestForceDmaReads: a live
 * global with no live setter is inert in a release build. */
int gSilTestAllowDeferredDma = 0;
static UInt32 gDmaShortsRun = 0;    /* v159: the CURRENT run of shorts; reset by any clean DMA chunk */
static UInt32 gDmaBrokenAtUs = 0;   /* v159: when the latch fired, for the self-probe */
/* ★★★★★ v162 -- 250 ms, NOT 2 s. THE GUARD WAS COSTING 305x WHAT THE FAULT COST, MEASURED.
 * v161 shipped fast reads (QuickBench: 39.7 MB/s at 16 KB, 59.6 at 64 KB, 72.1 at 512 KB; census
 * 99% of read requests took DMA) yet a Finder copy still felt slow. The census says why, and the
 * arithmetic closes exactly:
 *     44 real dmaShorts  = 0.067% of ~65,000 read chunks
 *     pioFallbacks 15,273 - 1,821 PIO writes - 44 shorts = 13,408 LATCHED-PIO read chunks = 20.6%
 *   ⇒ the latch turned 44 events into 13,408 PIO chunks: a 305x AMPLIFICATION. Those chunks are
 *     157 MB served at ~2 MB/s = ~79 s of the copy; everything else ran at DMA speed. Effective
 *     rate 8.4 MB/s against a 72 MB/s transport, and the guard owns the entire gap.
 * WHY 2 s WAS WRONG: shorts cluster (44 shorts fired ~14 latches, so they really do arrive 3-in-a-
 * run), but the storm itself is over in milliseconds -- the SSD moves past the cache-hot extent.
 * A 2 s blackout after each cluster is ~100x longer than the condition it waits out.
 * WHY 250 ms IS RIGHT, AND WHY IT IS STILL SAFE: the probe costs ONE short (~86 ms: COMRESET +
 * that chunk by PIO), so in a GENUINE dead-engine storm the overhead is 86/336 = 26% over pure
 * PIO -- the case the latch exists for stays protected. In the REAL 0.067% regime: ~14 latches x
 * 250 ms = 3.5 s of PIO instead of 79. Projected effective rate ~42 MB/s.
 * ⚠ THIRD TIME [[feedback_guards_must_not_latch]] HAS BEEN THE ANSWER HERE (v102's mount budget,
 * v159's cumulative-3-forever, now this duration). The rule needs its corollary stated: a guard's
 * cost must be BOUNDED BY MEASUREMENT AGAINST THE FAULT RATE IT GUARDS. 44 events do not justify
 * 13,408 penalties, and nothing in the code said otherwise until the counters were divided. */
/* ★★★★★ v168 -- BACK TO 250 ms AND 3 CONSECUTIVE. THE LATCH WAS PROTECTING SOMETHING I DID NOT
 * RECOGNISE, AND REMOVING IT CAUSED HARD DISK ERRORS.
 * v166/v167 made the latch rare (20 consecutive, 50 ms) on the reasoning that a 7% short rate is
 * normal traffic and a 3-in-a-row trigger fires on healthy operation. The amplification metric
 * agreed: blackouts fell 1,039 -> 121 -> 71 and the ratio went 305x -> 0x. But look at what the
 * data path actually became:
 *   WITH the latch (v162): 3 shorts arm it, and for 250 ms every chunk takes the PIO-PRIMARY branch
 *     -- PIO on a SETTLED device, with no DMA attempt and no COMRESET in front of it.
 *   WITHOUT it (v167): the latch never arms, so EVERY chunk attempts DMA, shorts, stops the engines,
 *     COMRESETs, and only THEN does its PIO fallback read -- i.e. essentially every PIO read now
 *     happens on a device that was link-reset microseconds earlier.
 * ⇒ THE LATCH'S REAL FUNCTION WAS TO MOVE MOST PIO READS OFF THE IMMEDIATELY-POST-COMRESET PATH.
 * The evidence is decisive: v162 did MORE resets (3,117) over 12x MORE data (547 MB) with rejCount=0,
 * while v167 hit THREE hard transfer failures (rejReason=10) after 45 MB. ~0.14% of post-reset PIO
 * reads fail, and with the latch those reads mostly do not happen.
 * ⚠ AND MY DIAGNOSIS OF WHY WAS ALSO WRONG ONCE: I blamed deferBusyDrops (30 vs 2) pushing requests
 * to level 1 where >8 blocks are refused -- but intTooBig read 0, so that never happened. The counter
 * refuted me directly, which is the whole reason it exists.
 * ⇒ RULE: a guard whose removal you justify on ONE metric must be re-justified against the ERROR
 * counters. "Amplification 0x" looked like a clean win while reliability was collapsing. */
/* ★★★★★ v170 -- 20 ms. THE BLACKOUT IS NOW, PROVABLY, THE WHOLE REMAINING GAP.
 * v169 changed everything by measuring the transport honestly: in the mapped region on a freshly
 * wiped volume, 400/400 chunks completed with ZERO shorts at 75 MB/s. The hardware and our DMA path
 * are capable of 75 MB/s. What production gets instead, same boot, same build:
 *     102 MB moved, 8,276 chunks, 233 shorts = 2.8% (the wipe roughly halved v162's 7.0%)
 *     pioFallbacks 5,023 = 148 PIO writes + 233 short-rescues + 4,642 BLACKOUT chunks
 *     => the blackout alone served 56% OF ALL CHUNKS at ~2 MB/s. A 20x amplification, again.
 * Modelled against those exact counters: 250 ms => 3.4 MB/s, 50 ms => 7.0, 20 ms => 8.3, none => 9.5.
 * ⚠ WHY NOT REMOVE IT: v167 ran with the latch effectively off and took 3 hard transfer failures.
 * I attributed that to PIO-reads-on-a-just-reset-device, and v169's counters show that explanation
 * was WRONG TOO -- v162 did MORE immediate post-reset PIO reads (3,117) than v167 (2,073) with zero
 * failures, so the count is not the discriminator. v167 also ran on a volume already damaged by
 * v166's error, which is a confound I cannot separate retrospectively. So the honest position is:
 * the latch's protective value is UNPROVEN but its cost is MEASURED. Cut the cost hard, keep the
 * mechanism, and let the error counters decide -- 20 ms is still ~2x the ~10 ms a COMRESET plus
 * wait_ready takes, so a settling device still gets its settling time.
 * ⇒ IF rejCount STAYS 0 at 20 ms, the next step is 0 and the latch retires on evidence. If errors
 * return, we know the mechanism is real and 20 ms is where it lives. Either way the run decides. */
#define kSilDmaBrokenUs 20000UL     /* v170: 20 ms (v168 250 ms; v166 50; original 2 s) */
/* ★★★★★ v174 -- THE CHUNK-SIZE SWEEP LIVES IN PRODUCTION, BECAUSE THAT IS THE ONLY VALID REGIME.
 * Rule 9, learned the hard way: every kOpen sweep I wrote measured an idle bus and every one of its
 * verdicts was void. The FIFO knob proved it numerically -- idle ranked 0x0909 best, production
 * ranked it 4.6x WORST. So chunk size cannot be swept at kOpen either. It is swept HERE, by cycling
 * the command size per REQUEST during a real Finder copy and counting shorts per size bucket.
 * WHY CHUNK SIZE IS THE NEXT CANDIDATE: a 12 KB DMA occupies ~160 us at 75 MB/s. If the destination
 * disk seizes the bus for a couple of hundred microseconds we overrun. A 4 KB chunk is ~53 us of
 * exposure -- three times less likely to span a contention window -- at the cost of 3x the commands.
 * That trade can only be judged by the short rate PER SIZE under contention, which is what this
 * measures. v157 swept sizes and said "hostile at every size"; that was an idle bus and is void.
 * ⚠ SAFE BY CONSTRUCTION: every value is <= the staging buffer, the chunk loop already handles any
 * size, and correctness is guaranteed by the armed PIO fallback regardless of which size shorts. */
/* ★★★★★ v175 -- NO SIZE ABOVE THE SHIPPING DEFAULT. v174 included 32 sectors and the user hit a
 * disk error during the copy. I cannot prove 32 caused it (no census was taken that boot), but it is
 * my change, it is the prime suspect, and including it was a design mistake regardless:
 *   - the HYPOTHESIS is that SMALLER exposure helps under contention (a 4 KB command is exposed for
 *     ~53 us versus ~160 us for 12 KB), so a size ABOVE the shipping 24 answers nothing the
 *     hypothesis asks;
 *   - and it is the one size in the set LESS proven than what we ship, so it added the only real risk
 *     in the experiment for no informational return. A bigger command under contention shorts more,
 *     more shorts means more COMRESETs, and that is precisely the road to v167's hard failures.
 * ⇒ RULE FOR PRODUCTION-PATH SWEEPS: a measurement that runs in the real data path may only explore
 * SAFER settings than the shipping one. Exploring riskier settings belongs in a harness where a
 * failure costs a log line, not the user's copy. {8,12,16,24} spans the same question -- does smaller
 * help? -- with 24 as its own control and nothing above it. */
static const UInt32 kCSweep[4] = { 8UL, 12UL, 16UL, 24UL };
UInt32 gCSweepBucket = 0;                  /* which size the CURRENT request is using */
UInt32 gCSweepChunks[4] = {0,0,0,0};       /* chunks issued at each size */
UInt32 gCSweepShorts[4] = {0,0,0,0};       /* shorts seen at each size (incremented by the ata layer) */
static UInt32 gCSweepReq = 0;              /* request counter -> bucket */
static UInt32 gDmaLatchEvents = 0;  /* v162: blackouts entered -- the census can now divide the
                                     * guard's cost by the fault count WITHOUT hand arithmetic */
static UInt32 gRateGood = 0, gRateTried = 0;   /* v145: per-cap success rate, printed after restore */
static UInt32 gFailLogged = 0;   /* v132: bounded count of failure lines written */
static UInt32 gPioByLevel = 0;   /* requests forced to PIO purely by the execution-level rule */
UInt32 gCensusBlk[39];  /* v183: +6 FIFO-occupancy-at-short words (33..38) */  /* v178: +drain patience (zero-init by C for statics) */  /* v167: +shortRemZero/NonZero/Sum */          /* published as Gestalt 'Si3W'; live, not scan-only */
/* v97: circuit-breaker + mount visibility. The mount has hung twice with ZERO instrumentation of its
 * own; these are memory-only counters (no File Manager) so they are safe at any level, and the probe
 * prints them after PBMountVol returns. */
#define kSilMaxConsecFail 8
#define kSilIntLevelMaxBlk 8      /* v114: ~2 ms of blocked interrupts at the measured 1.9 MB/s */
static UInt32 gIntTooBig = 0;
static UInt32 gRescanFound = 0, gRescanBound = 0;   /* v122: last re-scan's outcome */
/* v123: per-port account of HOW FAR the re-scan got, so a failure names its own step. */
#define SIL_RSCAN_ABSENT    0   /* link not up -- nothing attached to this port          */
#define SIL_RSCAN_IDFAIL    1   /* link up but the device would not answer IDENTIFY      */
#define SIL_RSCAN_BLK0FAIL  2   /* IDENTIFY ok but block 0 would not read                */
#define SIL_RSCAN_NOER      3   /* block 0 read but carries no 'ER' driver descriptor    */
#define SIL_RSCAN_NOPM      4   /* no readable 'PM' partition map at block 1             */
#define SIL_RSCAN_NOHFS     5   /* partition map walked, but no Apple_HFS entry in it    */
#define SIL_RSCAN_FOUND     6   /* an Apple_HFS partition was found                      */
static UInt32 gRescanStep[SIL3512_N_PORTS] = { 0, 0 };
/* ★★★★★ v116 -- MAKE THE DRIVER NAME ITS OWN REJECTION. Both v115 and v115-nodevt failed a folder copy
 * identically, which kills the write-behind/'devt' story I built from v113 onward -- and I have been
 * inferring which guard fired instead of recording it. disk_io has NINE separate ways to refuse a
 * request and I cannot tell them apart from "a disk error occurred". One number ends that.
 * ⚠ Also note what the scan self-tests do NOT cover: they call disk_rw DIRECTLY, so pb_block/pb_skew,
 * the exec-level logic, the guards, ioActCount and the write lock are all untested by them. A folder
 * copy is the first thing that exercises disk_io's WRITE path hard, and it has never once worked --
 * the first attempt was v111's grey screen. Single-FILE copies always worked. */
#define SIL_REJ_NONE        0
#define SIL_REJ_NODRIVE     1
#define SIL_REJ_ABSENT      2
#define SIL_REJ_REENTRY     3
#define SIL_REJ_INTTOOBIG   4
#define SIL_REJ_SUBBLOCK    5
#define SIL_REJ_WRPROT      6
#define SIL_REJ_UNALIGNED_W 7
#define SIL_REJ_BREAKER     8
#define SIL_REJ_LINKDOWN    9
#define SIL_REJ_RWFAILED   10
static UInt32 gRejReason = 0, gRejCount = 0, gRejLba = 0, gRejNblk = 0, gRejWasWrite = 0;
/* ⚠ TWO macros on purpose. REJ() touches only the function parameter isWrite, so it is safe at the
 * EARLY exits where lba/nblk are not yet assigned; REJOP() also records them and may be used only
 * AFTER their assignment. Collapsing these into one would re-create the v97 defect, where the pre-op
 * stash read lba/nblk one line above their own initialisation and recorded stack garbage for ten
 * builds. The compiler warned every time and I scrolled past it.
 * ⚠ These write gHealth DIRECTLY, not just the shadow globals. Every rejection path returns EARLY, so
 * the health-block refresh at the end of a successful op never runs for them -- a reason recorded only
 * in a global that the block never picks up would be invisible to the dumper, which is precisely the
 * class of instrument failure that has cost this session three runs already. */
#define REJ(code)   do { gRejReason = (code); gRejCount++; \
                         gRejWasWrite = (UInt32)(isWrite ? 1 : 0); \
                         gHealth.rejReason = gRejReason; gHealth.rejCount = gRejCount; \
                         gHealth.rejWasWrite = gRejWasWrite; } while (0)
#define REJOP(code) do { REJ(code); gRejLba = lba; gRejNblk = nblk; \
                         gHealth.rejLba = gRejLba; gHealth.rejNblk = gRejNblk; } while (0)

/* ★★★★★★★ v180 -- THE FAILURE SNAPSHOT. WHY THIS IS THE BUILD THAT MATTERS.
 *
 * Every run for the last ~85 builds has ended the same way: one user-visible disk error during a
 * Finder copy, DFA clean before and after, and rejCount=1 rejReason=10 in the census. That is the
 * SUM of everything we know about it. 490 of 491 shorts in v179 recovered perfectly; ONE did not,
 * and we have never once seen WHY -- because the only channel that could have told us is DWriteRaw,
 * and gLogQuiet suppresses it on this path for a genuine safety reason (disk_io is reachable from the
 * deferred path, so a File Manager call here is a File Manager call inside a File Manager call).
 * ⇒ So the failure has been structurally unobservable. Not hard to find: UNOBSERVED.
 *
 * ⚠ AND THE TARGET CHANGED WITH IT. Read THROUGHPUT is a tuning problem and every knob is measured;
 * rejCount is a CORRECTNESS problem, and by this project's own rule a known path back to the original
 * symptom is not shippable ([[feedback_no_partial_fixes_that_reproduce_the_symptom]]). One hard error
 * per copy is what makes this card feel broken, not the MB/s.
 *
 * HOW IT STAYS SAFE AT ANY EXECUTION LEVEL -- this is the whole design constraint:
 *   - NO File Manager. Not gated, not quiet-checked: absent. Pure MMIO reads and memory stores, which
 *     is exactly what preop_stash() has done safely on every single op since v83.
 *   - NO allocation, NO spin-wait, NO COMRESET, NO config writes, NO live-QH reprogramming. Nothing on
 *     the static audit's task-level-only list ([[reference_os9_no_filemgr_at_interrupt]]).
 *   - The MMIO reads are GATED on bar5 being mapped AND the op having passed the MMIO health check
 *     (gIoStage >= 2). A failure caused by a torn-down PCI decode is exactly the case where reading
 *     registers would bus-error, and that case must degrade to "no hardware detail", never to a fault.
 *   - It CHANGES NO BEHAVIOUR. No config value, no timing, no policy. Rule 10 is satisfied vacuously:
 *     it explores nothing. The cost is ~8 MMIO reads on a path that runs 1-3 times per run.
 *
 * WHY A SEPARATE GESTALT BLOCK AND NOT MORE FIELDS ON SilHealth: the census app raw-casts a hand-kept
 * mirror over gHealth and says so in capitals -- one inserted field and every value after it is
 * silently wrong. A new selector cannot desynchronise an existing mirror. 'Si3F' = fail.
 *
 * WHY A RING OF 4 AND NOT ONE: rejCount is 1-3 per run. A single slot would be overwritten by a later
 * failure and we would analyse the last one while believing it was the first; a ring keeps the FIRST
 * failure of the run intact, which is the one that happened while the system was still healthy. */
/* Moved up from below the block: fail_snap() reads gConsecFail, so it must be declared first. */
static UInt32 gConsecFail = 0, gIoOps = 0, gIoBytes = 0;


/* Called from disk_io the instant a transfer reports failure, BEFORE the rejection reason is decided,
 * so it captures every hard failure (breaker, link-down and plain transfer-failed alike) rather than
 * only the one branch I happened to instrument. */
static void fail_snap(UInt32 lba, UInt32 nblk, int isWrite, int ok, int port)
{
    SilFailSnap *f;
    gFailBlk.magic  = SIL_FAILSNAP_MAGIC;   /* idempotent; survives even if kInitialize changes */
    gFailBlk.nslots = kSilFailSnaps;
    gFailBlk.count++;
    /* Keep the FIRST kSilFailSnaps failures. Later ones only bump the count -- losing failure #5 is
     * cheap; losing failure #1 to an overwrite is how a run gets misread. */
    if (gFailBlk.count > kSilFailSnaps) return;
    f = &gFailBlk.snap[gFailBlk.count - 1];
    f->seq        = gFailBlk.count;
    f->lba        = lba;
    f->nblk       = nblk;
    f->isWrite    = (UInt32)(isWrite ? 1 : 0);
    f->ok         = (UInt32)ok;
    f->stage      = (UInt32)gIoStage;
    f->execLevel  = gSilIntLevel;
    f->pioThisReq = (UInt32)gPioThisReq;
    f->opChunks   = gOpChunks;
    f->consecFail = gConsecFail;
    f->shortsRun  = gDmaShortsRun;
    f->shortsTotal        = gHealth.dmaShorts;
    f->wedgesTotal        = gHealth.wedgeResets;
    f->pioFallbacksTotal  = gHealth.pioFallbacks;
    /* v181: pure memory reads of globals the ATA engine set on its way out. No MMIO here -- the
     * taskfile read already happened inside ATA_FAIL, at a point where tf_wait had just read it. */
    { extern UInt32 gLastFailWhere, gLastFailStatus;
      f->failWhere  = gLastFailWhere;
      f->failStatus = gLastFailStatus; }
    /* ⚠ THE GATE. If the op never passed the MMIO health check, or bar5 was never mapped, the very
     * failure we are recording may BE a dead PCI decode -- and then these reads fault. Degrade to
     * hwValid=0 rather than turning a diagnostic into a crash. */
    if (gSil.bar5 != 0 && gIoStage >= 2 && port >= 0 && port < SIL3512_N_PORTS) {
        f->sstatus  = sil_scr_read(&gSil, port, SIL_SCR_STATUS);
        f->serror   = sil_scr_read(&gSil, port, SIL_SCR_ERROR);
        f->scontrol = sil_scr_read(&gSil, port, SIL_SCR_CONTROL);
        f->bmStatus = sil_r32(gSil.bar5, kSilPort[port].bmdma);
        f->bmdma2   = sil_r32(gSil.bar5, kSilPort[port].bmdma2);
        f->fifoCfg  = sil_r32(gSil.bar5, kSilPort[port].fifo_cfg);
        f->hwValid  = 1;
    } else {
        f->hwValid  = 0;
    }
}
/* v115: set by DoDriverIO before each dispatch so the deferred path knows what to complete. */
void         *gSilCurCmdID = 0;
unsigned long gSilCurKind  = 0;
/* ★★★★★ v98 -- MAKE THE MOUNT OBSERVABLE. Three consecutive runs "hung" at PBMountVol and produced
 * NOT ONE LINE of evidence about it, because disk_io's per-op logging goes through DWrite, which is
 * compiled out below SIL_LOG_LEVEL 2. So I theorised three times about a black box, and each theory
 * was a guess dressed up as a diagnosis. That stops here: the first ops are logged UNCONDITIONALLY
 * (DWriteRaw, FlushVol'd, so they survive a hang) WITH MICROSECOND TIMINGS, which is the number I
 * have been estimating instead of measuring. ~190 ms per line is a real cost inside a File Manager
 * mount, so only the first few ops pay it; after that we keep counting in memory only.
 * A wall-clock budget then converts "grinds forever" into a bounded, diagnosed failure: if the mount
 * cannot finish, say so with the throughput measured. ⚠ v102: this comment used to describe a
 * wall-clock budget that FAILED THE DEVICE when it expired. That was the -65. Measurement only now --
 * an instrument must never be a control input. */
#define kSilLogFirstOps    24
/* ⚠ v102: kSilMountBudgetUs / gBudgetBlown are GONE. A cumulative-since-first-op deadline that latched
 * and then returned offLinErr on every subsequent request was the -65 that broke file copies for three
 * builds. gMountT0/gIoUsec survive as pure MEASUREMENT (never a control input). */
static UInt32 gMountT0 = 0, gIoUsec = 0;
static int    gWideOK = 0;   /* v99: pb_block's wide branch proved correct on hardware */
void sil_dbg(const char *tag, unsigned long v)
{
    Str255 L; L[0]=0; PApp(L,"    ~ "); PApp(L,tag);
    PApp(L,"=0x"); PAppHex(L,v); DWriteRaw(L);
}
static UInt8 *gStageP = 0;
static UInt32 gStageN = 0;              /* usable blocks in the staging buffer */

/* ★ v128: the chunk disk_rw would ACTUALLY use for a request of `want` sectors. Mirrors the
 * computation below exactly, so a sweep step can PROVE it measured a single chunk instead of
 * assuming it -- the v127 run's whole lesson was that a silent multi-chunk reads as something else. */
static UInt32 sil_dma_eff_chunk(int port, UInt32 want)
{
    UInt32 prdCap = sil_dma_max_sectors();
    UInt32 cmdCap = gSil.port[port].lba48 ? 65536UL : 256UL;
    UInt32 chunk  = (prdCap < cmdCap) ? prdCap : cmdCap;
    UInt32 stageN = sil_stage_bytes() / 512UL;
    if (stageN && chunk > stageN) chunk = stageN;
    if (!gSilUsePio && gSilMaxSect && chunk > gSilMaxSect) chunk = gSilMaxSect;
    return (want < chunk) ? want : chunk;
}

/* chunked partition-offset block transfer via the validated ATA engine.
 * v43: BOTH directions stage through gBounce, so the File Manager's buffer is NEVER
 * wired/GetPhysical'd/DMA'd — it is only ever touched by a CPU BlockMoveData. v42
 * proved this for READS (it's what let the volume mount); writes still DMA'd directly
 * and empty-trash then crashed, so writes are now staged symmetrically. The driver is
 * synchronous/polled (one command at a time), so sharing gBounce across R/W is safe. */
static int disk_rw(int port, UInt32 lba, UInt32 nblocks, UInt8 *buf, int isWrite)
{
    UInt32 prdCap = sil_dma_max_sectors();
    UInt32 cmdCap = gSil.port[port].lba48 ? 65536UL : 256UL;
    UInt32 chunk  = (prdCap < cmdCap) ? prdCap : cmdCap;
    UInt32 bchunk;
    if (!gStageP) { gStageP = sil_stage_buf(); gStageN = sil_stage_bytes() / 512UL; }
    /* ★★★★★ v171 -- THE UNLATCH MOVED INTO THE CHUNK LOOP. IT WAS HERE, AT REQUEST ENTRY, AND THAT
     * MADE THE BLACKOUT'S REAL SCOPE "THE REST OF THIS REQUEST" RATHER THAN ITS TIMER.
     * v170 cut the timer 250 -> 20 ms and the amplification only fell 20x -> 10x, not the 12x the
     * model predicted. That miss is the tell: with 360-block requests (15 chunks at cap 24), a latch
     * armed at chunk 3 held for the remaining 12 chunks NO MATTER WHAT THE TIMER SAID, because this
     * check only ran once per request. The duration was never the dominant term -- the per-request
     * stickiness was, and tuning the timer could not reach it.
     * The unlatch now lives at the top of the chunk loop, so 20 ms means 20 ms and DMA resumes
     * mid-request the moment the blackout expires. */
    if (!gStageP) return 0;                       /* v88: no staging buffer, no DMA */
    bchunk = gStageN;
    /* v129: the hybrid gate. Decided per REQUEST, before the chunk loop, because a DMA request that
     * needs more than one chunk is exactly what v127 proved wedges. */
    /* v130: the gate now asks THREE questions, and the direction one is the whole point. A transport
     * with no measurement behind it is forced to PIO here, so no future size-tuning can accidentally
     * re-enable it. See the proof flags above for the v129 volume corruption this prevents. */
    gPioThisReq = (gSilUsePio
                   /* v147: the override applies to READS ONLY -- writes still answer to
                    * kSilDmaWriteProven alone, which is 0 and stays 0. */
                   || (isWrite ? !kSilDmaWriteProven
                               : (gSilTestForceDmaReads ? 0 : !kSilDmaReadProven))
                   || nblocks > kSilDmaMaxReq
                   /* v152: forbid DMA only at hardware-interrupt level (1). Level 2 is the deferred
                    * task, which runs with interrupts enabled -- the context polled I/O wants. */
                   || (gSilIntLevel == 1UL)
                   /* v159: gSilTestAllowDeferredDma lets ONLY the L2R harness open level 2 while the
                    * shipping flag stays 0 -- the harness must exercise the path before any build
                    * ships it (the v154 contract). No live setter exists in a release build. */
                   || ((!kSilDmaAllowDeferred && !gSilTestAllowDeferredDma)
                       && gSilIntLevel != 0)) ? 1 : 0;
    if (gPioThisReq && gSilIntLevel != 0) gPioByLevel++;   /* how often the level rule fired */
    /* ★★★★★ v138 -- HOW A MEASUREMENT BLOCK ACTUALLY SELECTS DMA, AND WHY THAT IS NOT OBVIOUS.
     * The proof flags above are both 0, so gPioThisReq is 1 for EVERY request and nothing here can ever
     * choose DMA. Yet v134/v137's measurements really did run DMA -- provable, because dmaShorts went
     * 1 -> 12 and that counter increments ONLY inside sil_ata_rw_dma. The reason is the dispatch below:
     *     if ((gPioThisReq || gDmaBroken) && !gPioNoFallback) { ...PIO... }
     * gPioNoFallback was introduced to disable the DMA->PIO RESCUE, but it also gates the PIO PRIMARY
     * branch, so setting it to 1 makes execution fall through to DMA irrespective of this gate.
     * ⇒ A measurement forces DMA with gPioNoFallback = 1 and forces PIO with gPioNoFallback = 0.
     * ⚠ THIS IS A TRAP FOR ANY FUTURE MEASUREMENT. Set gSilUsePio = 0 alone and the reads are SILENTLY
     * PIO -- and PIO succeeds everywhere, so the run would report "DMA is fine" and prove nothing. If a
     * DMA experiment ever comes back unexpectedly clean, check this first: confirm dmaShorts or
     * wedgeResets moved, which is the only positive evidence that the DMA engine was involved at all. */
    if (isWrite) { if (gPioThisReq) gPioWrites++; else gDmaWrites++; }
    else         { if (gPioThisReq) gPioReqs++;   else gDmaReqs++;   }
    /* ★ v153: production behaviour, split by EXECUTION LEVEL, as pure memory writes. The whole v152
     * question -- does the Finder's deferred I/O actually reach DMA -- is answerable from these four
     * counters, and they cannot hang anything. */
    if (gSilIntLevel == 0UL) { if (gPioThisReq) gLvl0Pio++; else gLvl0Dma++; }
    else                     { if (gPioThisReq) gLvlNPio++; else gLvlNDma++; }
    /* keep the memory census live so it is readable after a Finder copy, not just after the scan */
    gCensusBlk[0] = gDmaReqs;   gCensusBlk[1] = gPioReqs;
    gCensusBlk[2] = gDmaWrites; gCensusBlk[3] = gPioWrites;
    gCensusBlk[4] = gSil.wedgeResets; gCensusBlk[5] = gSil.dmaShorts;
    gCensusBlk[6] = gPioByLevel;
    gCensusBlk[7] = gDmaLatchEvents;   /* v162 */
    gCensusBlk[8] = gSil.shortRemZero;      /* v167: PHANTOM shorts (all bytes had arrived) */
    gCensusBlk[9] = gSil.shortRemNonZero;   /* v167: REAL truncations */
    gCensusBlk[10] = gSil.shortRemSum;      /* v167: sum of outstanding bytes -> mean */
    { int cs; for (cs = 0; cs < 4; cs++) { gCensusBlk[11+cs] = gCSweepChunks[cs];
                                          gCensusBlk[15+cs] = gCSweepShorts[cs]; } }
    gCensusBlk[19] = gSil.b2Agree;   gCensusBlk[20] = gSil.b2WeOnly;
    gCensusBlk[21] = gSil.b2RefOnly; gCensusBlk[22] = gSil.b2NeitherDone;
    gCensusBlk[23] = gSil.b2Active;  gCensusBlk[24] = gSil.b2Error;
    gCensusBlk[25] = gSil.b2SataIrq; gCensusBlk[26] = gSil.b2Bogus;
    gCensusBlk[27] = gSil.drainWaited;      gCensusBlk[28] = gSil.drainResumed;
    gCensusBlk[29] = gSil.drainGaveUp;      gCensusBlk[30] = gSil.drainResumeSumMs;
    gCensusBlk[31] = gSil.drainResumeMaxMs; gCensusBlk[32] = gSil.drainGaveUpSumMs;
    /* v183: FIFO occupancy sampled AT the short. Appended at 33.. -- append-only, so an older census
     * app reading 0..32 keeps reading exactly what it always did. */
    gCensusBlk[33] = gSil.fifoSamples; gCensusBlk[34] = gSil.fifoSum;
    gCensusBlk[35] = gSil.fifoMax;     gCensusBlk[36] = gSil.fifoMin;
    gCensusBlk[37] = gSil.fifoFull;    gCensusBlk[38] = gSil.fifoEmpty;
    /* ★★★★★ v96: the measured hardware ceiling. See gSilMaxSect in sil3512.h -- the SATA link
     * outruns this card's drain to a shared 33 MHz PCI bus, so a command longer than the card's
     * bus-hold budget overruns the FIFO and truncates. Capping the COMMAND lets the FIFO drain
     * between commands; the chunk loop below already stitches larger requests together. */
    /* ⚠ v98: the cap is a DMA-CEILING WORKAROUND and must NOT throttle PIO. v96/v97 applied it to
     * both paths, so with the cap at 8 the PIO path was issuing an ATA command every 4 KB instead of
     * every 64 KB -- 16x the taskfile setup and 16x the BSY/DRQ handshakes for the same bytes, on the
     * very path that carries every transfer now. PIO has never truncated at any size: the v97 ladder
     * passed 1, 8, 16, 32, 33, 40, 64 and 128 blocks through it. Let PIO use the whole staging
     * buffer; the cap applies only when DMA is actually doing the transfer. */
#if SIL_DMA_CSWEEP
    /* v174: production-embedded sweep -- rotate the command size per request and attribute the
     * shorts. Reads only; writes are PIO and unaffected. See kCSweep above. */
    if (!gPioThisReq && !isWrite) {
        gCSweepBucket = (gCSweepReq++) & 3UL;
        gSilMaxSect = kCSweep[gCSweepBucket];
    }
#endif
    if (!gPioThisReq && gSilMaxSect && chunk > gSilMaxSect) chunk = gSilMaxSect;
    gIoStage = 1;                /* v67: entered disk_rw */
#if SIL_DIAG_PAGEPROBE
    /* DIAGNOSTIC build ONLY: probe the BAR mapping + SCR link, then at mount time (gLogQuiet==1)
     * skip ALL MMIO so we never bus-error (the mount read gets a graceful ioErr); scan reads
     * still do the real transfer below. PRODUCTION (SIL_DIAG_PAGEPROBE=0) does the REAL mount
     * read — which is the whole point of the ROM-claim candidate. */
    (void)sil_diag_page(gLogQuiet, port, lba);
    if (gLogQuiet) return 0;
#endif
    /* ★★★ v78 -- THE HOT PATH SHEDS EVERY CONFIG CYCLE. The v77 pre-op stash (seq=251) convicted
     * the per-op config machinery itself: cfgCmd read 0x0000 while the same stash's MMIO reads had
     * JUST worked (config lying, MMIO alive), and reinitCount=64 -- the per-op reassert "detected"
     * a wake 64 times in 251 ops and ran 64 spurious COMRESETs into the middle of the mount stream
     * (also the observed mount pause + transfer lag). PCI config access on this bridge is an
     * unserialized CONFIG_ADDR/CONFIG_DATA pair: racing any other config user yields exactly this --
     * garbage reads for us, and stray writes landing on wrong functions (a candidate for the
     * taskfile gate itself). So: the v52-55 per-op reassert and the v75 per-op config snapshot are
     * GONE from the hot path. The pre-op health check is ONE MMIO read -- SStatus, atomic, race-free,
     * and provably alive even when config reads lie. The heavyweight recovery (config snapshot +
     * remount_recover, the v57 machinery) now runs ONLY after an actual I/O failure, where it
     * belongs. ACA -- the reason the per-op armor existed -- has been off the system since v58. */
    {   UInt32 ss = sil_scr_read(&gSil, port, SIL_SCR_STATUS);
        if ((ss & SIL_SSTS_DET_MASK) != SIL_SSTS_DET_READY) {
            /* ★★★ v114: NO RECOVERY AT INTERRUPT LEVEL. sil_remount_recover() reaches sil_hc_init ->
             * sil_port_linkup -> sil_delay_ms -> Delay(), and Delay() is TASK LEVEL ONLY -- calling it
             * from interrupt context hangs the machine just as thoroughly as the 600 ms spin did. The
             * static audit CLAUDE.md mandates found this reachable from the File Manager path; it is
             * closed here. Fail soft and let the retry happen at task level, where recovery is legal. */
            if (gSilIntLevel) { D1S("pre-op: link down at INTERRUPT level -> no recovery, soft fail");
                                return -1; }
            /* link genuinely not up: one recovery attempt, then fail soft (absent, not damaged) */
            (void)sil_remount_recover();
            ss = sil_scr_read(&gSil, port, SIL_SCR_STATUS);
            if ((ss & SIL_SSTS_DET_MASK) != SIL_SSTS_DET_READY) {
                D1S("pre-op: link down and recovery failed -> offLinErr");
                return -1;
            }
        }
    }
    gIoStage = 2;                /* v67 stage kept: now means "passed the MMIO health check" */
    if (chunk > bchunk) chunk = bchunk;
    while (nblocks > 0) {
        UInt32 n = (nblocks < chunk) ? nblocks : chunk;
#if SIL_DMA_CSWEEP
        if (!gPioThisReq && !isWrite) gCSweepChunks[gCSweepBucket]++;
#endif
        /* ★ v171: the blackout expires HERE, per chunk, not once per request. See the note above. */
        if (gDmaBroken && (UInt32)(sil_usec_now() - gDmaBrokenAtUs) > kSilDmaBrokenUs) {
            gDmaBroken = 0; gDmaShortsRun = 0;
        }
        UInt32 bytes = n * 512UL, prd; void *ck;
        if (isWrite) BlockMoveData(buf, gStageP, (long)bytes);       /* FM buffer -> staging */
        gIoStage = 3;            /* v67: about to sil_dma_prepare */
        if (!sil_dma_prepare(gStageP, bytes, isWrite, &prd, &ck)) return 0;
        gIoStage = 4;            /* v67: about to sil_ata_rw_dma */
        /* ★★★★ v94 -- THE PIO FALLBACK. v93 proved on hardware that the SAME sectors that a
         * multi-sector DMA truncates are delivered perfectly by READ SECTORS EXT in pure PIO. So a
         * short-transfer no longer has to mean a failed File Manager request: serve it in PIO and the
         * volume is CORRECT, just slow (~2 MB/s -- fine for mounting, Disk First Aid, and hardening).
         * Correctness first, speed later. After gDmaBroken latches we stop paying the DMA attempt's
         * ~50 ms + COMRESET on every request, which is what made v93's mount look like a hang.
         * Reads only: there is no PIO write path, and inventing one on the same build that changes the
         * transfer mode would put two untested mechanisms in the same run. A failed write returns an
         * honest error -- it never writes partial data. */
        /* ★★★★★ v97: PIO FIRST, BOTH DIRECTIONS. Reads AND writes -- the read-only fallback of v94-v96
         * left writes on the marginal DMA path, and a truncated write puts partial data on the platter.
         * We always returned an error rather than claiming success, so the File Manager was never lied
         * to, but an inconsistent volume plus an I/O error is not a shipping state, and it is a live
         * candidate for v74's Disk First Aid verdict after the user copied files across. */
        if ((gPioThisReq || gDmaBroken) && !gPioNoFallback) {
            int pok;
            if (isWrite) pok = sil_ata_write_pio(&gSil, port, lba, (UInt16)n, gStageP);
            else         pok = sil_ata_read_pio (&gSil, port, lba, (UInt16)n, gStageP);
            if (pok) {
                gSil.pioFallbacks++;
                sil_dma_complete(ck, bytes);
                if (!isWrite) BlockMoveData(gStageP, buf, (long)bytes);
                lba += n; buf += bytes; nblocks -= n;
                continue;
            }
            /* ★★★ v101 -- IN PIO MODE, DO NOT ESCALATE TO DMA. This fall-through was a self-inflicted
             * trap: a single PIO hiccup handed the same request to a DMA engine that is KNOWN to
             * short-transfer above 12 sectors (v98 Phase B: 0/6 at 16 and 24 sectors), and the DMA
             * failure path then runs a COMRESET -- which is what poisoned `present` and stranded the
             * volume at -65. Retrying the transfer that WORKS is strictly better than escalating to
             * the one that does not. One retry, then an honest error. */
            if (isWrite) pok = sil_ata_write_pio(&gSil, port, lba, (UInt16)n, gStageP);
            else         pok = sil_ata_read_pio (&gSil, port, lba, (UInt16)n, gStageP);
            if (pok) {
                gSil.pioFallbacks++;
                sil_dma_complete(ck, bytes);
                if (!isWrite) BlockMoveData(gStageP, buf, (long)bytes);
                lba += n; buf += bytes; nblocks -= n;
                continue;
            }
            if (gPioThisReq) { sil_dma_complete(ck, bytes); return 0; }  /* never escalate to DMA */
        }
        if (!sil_ata_rw_dma(&gSil, port, lba, (UInt16)n, prd, isWrite)) {
            if (!isWrite && !gPioNoFallback
                && sil_ata_read_pio(&gSil, port, lba, (UInt16)n, gStageP)) {
                gSil.pioFallbacks++;
                /* ★★★★★ v159 -- THE LATCH IS TIME-BOUNDED NOW, AND COUNTS A RUN, NOT A LIFETIME.
                 * The old test was `gSil.dmaShorts >= 3` -- CUMULATIVE and PERMANENT: three shorts
                 * anywhere in a session (v157 measured unmapped shorts as an EXPECTED ~30%/command
                 * event, not a fault) killed DMA until reboot. [[feedback_guards_must_not_latch]]:
                 * a latching guard that downgrades the device is the prime suspect for its own
                 * symptom. Now: gDmaShortsRun counts the CURRENT run of shorts (any DMA success
                 * resets it, end of the chunk loop), and the latch self-clears after 2 s (top of
                 * disk_rw), costing one ~80 ms probe per 2 s during a storm (~4% over pure PIO)
                 * and restoring full DMA speed the moment the storm ends. gSil.dmaShorts stays
                 * cumulative -- it is telemetry, and resetting it corrupted no counter this way. */
                gDmaShortsRun++;
                /* ★★★★★ v166 -- 20 CONSECUTIVE, NOT 3, BECAUSE 3 FIRES ON NORMAL TRAFFIC. v162's
                 * census: 3,117 shorts fired ~1,039 blackouts, and at 250 ms each that was 260 s of
                 * a 547 MB copy -- the single largest term, larger than all the recoveries combined.
                 * A 7% short rate is NORMAL here (v162 measured it on real Finder traffic), so a
                 * 3-in-a-row trigger is a guard firing on healthy operation. At 7% RANDOM, twenty in
                 * a row is ~1e-23; on a genuinely dead engine every attempt shorts and it trips at
                 * once. That is the distinction the guard should have drawn from the start:
                 * DEAD ENGINE, not UNLUCKY STREAK. Blackout also 250 -> 50 ms, so even a real trip
                 * costs 5x less. [[feedback_guards_must_not_latch]], fourth application. */
                if (gDmaShortsRun >= 3 && !gDmaBroken) {   /* v168: 3, as v162 proved */
                    gDmaBroken = 1; gDmaBrokenAtUs = sil_usec_now();
                    gDmaLatchEvents++;   /* v162: how often the blackout fired, for the census */
                    D1S("*** DMA reads OFF (3 shorts) -- PIO on a settled device, probe in 250 ms ***");
                }
                sil_dma_complete(ck, bytes);
                BlockMoveData(gStageP, buf, (long)bytes);
                lba += n; buf += bytes; nblocks -= n;
                continue;
            }
            /* ★ v90: FAIL CLEANLY -- no heavyweight recovery, no immediate re-arm. The v89 trace showed
             * the v78 retry path was what actually crashed the machine: a failed op triggered
             * sil_remount_recover() (wake + decode + BAR re-map + COMRESET) and then instantly re-armed
             * DMA on a chip that was still settling. With the completion condition fixed above these
             * failures should not occur at all; if one does, returning the error is the honest answer
             * and the File Manager can decide. Recovery stays available for the genuinely-unreachable
             * case at op entry, where it is safe. */
            sil_dma_complete(ck, bytes);
            return 0;
        }
        sil_dma_complete(ck, bytes);
        if (!isWrite) BlockMoveData(gStageP, buf, (long)bytes);      /* staging -> FM buffer */
        gDmaShortsRun = 0;       /* v159: a clean DMA chunk ends the short run (see the latch note) */
        lba += n; buf += bytes; nblocks -= n;
    }
    gIoStage = 9;                /* v67: completed OK */
    return 1;
}

/* ---- kInitialize: scan the APM and AddDrive each Apple_HFS partition (v50 HFS RETRY) ----
 * Native HFS path, restored now that the DMA-into-FM-buffer mount freeze is FIXED (the bounce, v42).
 * We pivoted to FAT (v39) to escape that freeze before it was root-caused, then hit an unreliable PC
 * Exchange / audio-CD-race wall (v43-v49). HFS uses OS 9's BUILT-IN mounter (NOT Foreign File Access)
 * => no audio-CD race, no PC-Exchange fragility, native read/write. Scan the Apple Partition Map (blk0
 * 'ER' DDR; 'PM' entries; type "Apple_HFS" covers HFS + HFS+) and AddDrive the HFS partition; PBMountVol
 * then reaches the built-in mounter via the bounced read path. SSD must be Mac-formatted (Mac OS
 * Extended, Apple Partition Map scheme). */
long sil_disk_drive_count(void) { return (long)gNDrives; }

/* ★★★★★ v122 -- RE-SCAN THE PORTS WITHOUT A REBOOT.
 * The port scan only ever ran inside kOpen, i.e. at install time, and the v96 stale-instance guard
 * stops a second install -- so moving the drive from port 0 to port 1 required a full reboot before the
 * driver would even look. That is what made port 1 appear unsupported: the probe found the resident
 * driver, skipped installing, and tried to re-mount drive #9, which is bound to the now-empty port 0.
 * It answered -65 offLinErr, which was CORRECT, and never looked at port 1 at all.
 *
 * ⚠ WHY THIS REBINDS INSTEAD OF RE-ADDING. AddDrive has no clean inverse in Mac OS -- there is no
 * RemoveDrive -- so re-running the scan verbatim would append a SECOND drive-queue entry for the SAME
 * physical disk. Two logical drives over one disk is the two-instance hazard that hung v95, in
 * miniature. But a drive-queue entry is a LOGICAL drive: what actually binds it to hardware is our own
 * gDrives[] mapping of driveNum -> (port, partStart, partCount). So the fix is to keep the queue entry
 * exactly as it is and re-point that mapping at the new port. The File Manager keeps the same drive
 * number, and nothing is duplicated.
 *
 * ⚠ SAFETY GATE: refuse outright if ANY registered drive still has a live link. Re-scanning a working
 * setup is both pointless and the only way this could disturb something mounted. Returning controlErr
 * there is a feature, not a failure -- the caller's re-mount pass handles that case already.
 *
 * ⚠ SCOPE, stated honestly: partitions are rebound onto existing entries IN ORDER, and extras beyond
 * the number of existing entries are ignored rather than added. That is exact for the one-drive reality
 * this card has been tested in, and it cannot create duplicates in any case. A genuinely multi-drive
 * rescan needs identity matching (partition UUID or the like), which nothing here has yet.
 *
 * No diagnostics run: no self-tests, no soak, no log recreation. This is the scan alone -- links,
 * IDENTIFY, the Apple Partition Map -- so it is seconds, not the ~40 the full kOpen path takes. */
OSStatus sil_disk_rescan(short refNum)
{
    static UInt8 rblk[512];
    int port, i, rebound = 0, found = 0;

    (void)refNum;
    for (i = 0; i < gNDrives; i++)
        if (sil_port_ready(&gSil, gDrives[i].port)) return controlErr;   /* still connected: nothing to do */

    (void)sil_hc_init(&gSil);        /* COMRESET + link-up both ports; refreshes gSil.port[].present.
                                      * Legal here: a Control arrives at task level, so the Delay() inside
                                      * sil_port_linkup is allowed, and v121 makes an empty port exit fast. */
    /* ★★★★★ v123 -- REPORT WHICH STEP FAILED, PER PORT. v122 returned only a total, so when the rescan
     * came back "port0=1, partitions found=0" there was no way to tell whether IDENTIFY failed, block 0
     * would not read, the 'ER' signature did not match, the partition map was unreadable, or the map
     * simply held no Apple_HFS entry. Five very different causes, one number. That is the same mistake
     * this session has already paid for repeatedly -- shipping a mechanism without the instrument that
     * says what it did -- and it cost a run here too. The codes go back in csParam, so the caller can
     * name the failing step without the log. */
    for (port = 0; port < SIL3512_N_PORTS; port++) {
        UInt32 mapCnt, e;
        gRescanStep[port] = SIL_RSCAN_ABSENT;
        if (!gSil.port[port].present) continue;
        { static UInt16 idb[256];
          gRescanStep[port] = SIL_RSCAN_IDFAIL;
          if (sil_ata_identify(&gSil, port, idb)) sil_ata_parse_identify(&gSil.port[port], idb);
          else continue;      /* v123: a port whose device will not IDENTIFY cannot be scanned */ }
        gRescanStep[port] = SIL_RSCAN_BLK0FAIL;
        if (!disk_rw(port, 0, 1, rblk, 0)) continue;
        gRescanStep[port] = SIL_RSCAN_NOER;
        if (!(rblk[0] == 0x45 && rblk[1] == 0x52)) continue;                       /* 'ER' DDR   */
        gRescanStep[port] = SIL_RSCAN_NOPM;
        if (!disk_rw(port, 1, 1, rblk, 0) || !(rblk[0]==0x50 && rblk[1]==0x4D)) continue;  /* 'PM' */
        gRescanStep[port] = SIL_RSCAN_NOHFS;
        mapCnt = ((UInt32)rblk[4]<<24)|((UInt32)rblk[5]<<16)|((UInt32)rblk[6]<<8)|rblk[7];
        if (mapCnt > 63) mapCnt = 63;
        for (e = 1; e <= mapCnt; e++) {
            UInt32 pstart, pcount;
            if (!disk_rw(port, e, 1, rblk, 0) || rblk[0]!=0x50 || rblk[1]!=0x4D) break;
            if (!(rblk[48]=='A'&&rblk[49]=='p'&&rblk[50]=='p'&&rblk[51]=='l'&&rblk[52]=='e'&&
                  rblk[53]=='_'&&rblk[54]=='H'&&rblk[55]=='F'&&rblk[56]=='S')) continue;
            pstart = ((UInt32)rblk[8]<<24)|((UInt32)rblk[9]<<16)|((UInt32)rblk[10]<<8)|rblk[11];
            pcount = ((UInt32)rblk[12]<<24)|((UInt32)rblk[13]<<16)|((UInt32)rblk[14]<<8)|rblk[15];
            found++;
            gRescanStep[port] = SIL_RSCAN_FOUND;
            if (rebound < gNDrives) {
                gDrives[rebound].inUse    = 1;
                gDrives[rebound].port     = (UInt8)port;
                gDrives[rebound].partStart = pstart;
                gDrives[rebound].partCount = pcount;
                rebound++;
            }
        }
    }
    gRescanFound = (UInt32)found; gRescanBound = (UInt32)rebound;
    return (rebound > 0) ? noErr : (OSStatus)offLinErr;
}

#if SIL_DMA_L2R
/* ---- v159: THE LEVEL-2 RECOVERY HARNESS. ----------------------------------------------------
 * The v154 contract: deferred-level DMA stays off "until the recovery sites are legal at level 2
 * AND a run has measured a forced short at level 2 recovering cleanly". The first half is v159's
 * spin conversion; this is the second half. A DeferredTask -- installed from kOpen at task level,
 * drained by the next interrupt -- runs three 128-block DMA reads against the UNMAPPED region,
 * which v157 measured shorting ~100% at this size. Each short must now: COMRESET + linkup +
 * wait_ready AT LEVEL 2 (gRecovAtLvl2 counts exactly that), then the armed fallback serves the
 * chunk and the op SUCCEEDS. Expected: ok=3/3, wedge+3, short+3, recovAtLvl2+3, zero errors.
 * ⚠ THE DT MUST NOT TOUCH THE FILE MANAGER (the iron rule) -- and during kOpen gLogQuiet is 0, so
 * disk_rw's own D1S failure lines WOULD reach FSWrite from level 2. The harness therefore sets
 * gLogQuiet=1 around the DT and restores it before its own task-level logging. Results travel in
 * statics. The DT's buffer is NewPtrSysClear = system heap, which OS 9's VM never pages, so the
 * level-2 BlockMoveData into it cannot fault. */
#include <OSUtils.h>   /* DTInstall / DeferredTask (os.c's defer machinery uses the same) */
static volatile UInt32 gL2Rdone = 0;
static UInt32 gL2Rok = 0, gL2Rfails = 0, gL2RsumUs = 0, gL2RmaxUs = 0;
static int    gL2Rport = 0;
static Ptr    gL2RbufP = 0;
static DeferredTask    gL2RDT;
static DeferredTaskUPP gL2RUPP = 0;
static pascal void sil_l2r_proc(long dtParam)
{
    UInt32 k, base = (UInt32)dtParam;
    extern UInt32 gSilInDeferred;
    gSilInDeferred = 1; gSilIntLevel = 2;      /* exactly what the production DT sets */
    gSilTestAllowDeferredDma = 1;              /* open level 2 for THIS task only */
    for (k = 0; k < 3UL; k++) {
        UInt32 t0 = sil_usec_now(), el;
        if (disk_rw(gL2Rport, base + k * 128UL, 128UL, (UInt8 *)gL2RbufP, 0)) gL2Rok++;
        else gL2Rfails++;
        el = (UInt32)(sil_usec_now() - t0);
        gL2RsumUs += el; if (el > gL2RmaxUs) gL2RmaxUs = el;
    }
    gSilTestAllowDeferredDma = 0;
    gSilIntLevel = 0; gSilInDeferred = 0;
    gL2Rdone = 1;
}
#endif /* SIL_DMA_L2R */

OSStatus sil_disk_scan_and_add(short refNum)
{
    int port; static UInt8 blk[512];

    DLogOpen();
    /* v44: pure-memory Control/Status probe ring, published via Gestalt for the app to dump. */
    gCsLog.magic = SIL_RING_MAGIC /* v103: 'Si3M' -- the record grew, so old dumpers must refuse */;
    gCsLog.count = 0; gCsLog.cap = SIL_CS_CAP;
    (void)NewGestaltValue('Si3L', (long)&gCsLog);   /* selector unchanged: it names the ring, not its layout */
    gHealth.magic = SIL_HEALTH_MAGIC; gHealth.ver = SIL_DRIVER_VERNUM;
    (void)NewGestaltValue('Si3H', (long)&gHealth);  /* v104: the health block (see SilHealth) */
#if SIL_DIAG_PAGEPROBE
    gPageRec.magic = 0x53695067UL /* 'SiPg' */; gPageRec.seq = 0;   /* mount-verdict stash */
    (void)NewGestaltValue('SiPg', (long)&gPageRec);
    DN("=== SiI3512 driver v61 DIAGNOSTIC: page/SCR-link probe (verdict -> Gestalt 'SiPg'), refNum=", refNum);
#else
    DBanner("=== SiI3512 driver " SIL_DRIVER_VER " ROM-CLAIM (kOpen bring-up; node SunrichSATA3512), refNum=", refNum);
#endif
    DHex("  bar5(logical)", (const UInt8 *)&gSil.bar5, 4);
    DHex("  bar5cfg(0x24) ", (const UInt8 *)&gSil.bar5cfg, 4);
    DHex("  pmCap(cfg off)", (const UInt8 *)&gSil.pmCap, 1);
    { const void *sp = (const void *)&gSil.snapSeq;   /* v54: dm THIS addr in MacsBug at the crash */
      DHex("  snap@ (dm this)", (const UInt8 *)&sp, 4); }
    for (port = 0; port < SIL3512_N_PORTS; port++) {
        UInt32 mapCnt, e;
        /* v74: log EVERY port's link state at level 1 -- an absent drive used to produce NO line at
         * all. SStatus DET (low nibble) = 3 means device present + PHY up. */
        /* ★ v84 (retry of the v83 edit, which silently failed to match): IDENTIFY on the SCAN path --
         * proven-safe taskfile territory. Fills lba48/nSectors/model properly (the v69+ kOpen flow
         * never identified, so lba48 was always 0), and logs words 76/78/79: word78 bit3 = DIPM
         * SUPPORTED, word79 bit3 = DIPM ENABLED -- the go/no-go for the device-initiated
         * link-power-management theory, still uncollected after v83. */
        if (gSil.port[port].present) {
            static UInt16 idbuf[256];
            if (sil_ata_identify(&gSil, port, idbuf)) {
                sil_ata_parse_identify(&gSil.port[port], idbuf);
                D1N("  IDENTIFY ok; lba48=", (long)gSil.port[port].lba48);
                D1X("    word76 (SATA capabilities)=0x", (unsigned long)idbuf[76]);
                D1X("    word78 (SATA feat SUPPORTED)=0x", (unsigned long)idbuf[78]);
                D1X("    word79 (SATA feat ENABLED)=0x", (unsigned long)idbuf[79]);
            } else D1S("  IDENTIFY failed (continuing on the LBA28 path)");
        }
        D1N("port ", port);
        D1X("  SStatus=0x", sil_scr_read(&gSil, port, SIL_SCR_STATUS));  /* v75: was reading SControl (0x300) */
        if (!gSil.port[port].present) { D1S("  -> no device (skip)"); continue; }
        D1S("  -> device PRESENT");
        if (!disk_rw(port, 0, 1, blk, 0)) { DS("  block0 read FAILED"); continue; }
        if (!(blk[0] == 0x45 && blk[1] == 0x52)) { DS("  no 'ER' DDR - not APM, skip"); DHex("  blk0", blk, 8); continue; }
        if (!disk_rw(port, 1, 1, blk, 0) || !(blk[0]==0x50 && blk[1]==0x4D)) { DS("  no 'PM' map - skip"); continue; }
        mapCnt = ((UInt32)blk[4]<<24)|((UInt32)blk[5]<<16)|((UInt32)blk[6]<<8)|blk[7];
        if (mapCnt > 63) mapCnt = 63;
        for (e = 1; e <= mapCnt; e++) {
            UInt32 pstart, pcount;
            if (!disk_rw(port, e, 1, blk, 0) || blk[0]!=0x50 || blk[1]!=0x4D) break;
            /* partition type string @+48; match "Apple_HFS" (covers HFS + HFS+) */
            if (!(blk[48]=='A'&&blk[49]=='p'&&blk[50]=='p'&&blk[51]=='l'&&blk[52]=='e'&&
                  blk[53]=='_'&&blk[54]=='H'&&blk[55]=='F'&&blk[56]=='S')) continue;
            pstart = ((UInt32)blk[8]<<24)|((UInt32)blk[9]<<16)|((UInt32)blk[10]<<8)|blk[11];
            pcount = ((UInt32)blk[12]<<24)|((UInt32)blk[13]<<16)|((UInt32)blk[14]<<8)|blk[15];
            if (gNDrives < (int)(sizeof(gDrives)/sizeof(gDrives[0]))) {
                DrvQElPtr dq; DrvSts *ds; Ptr raw; short dnum = pick_drive_num();
                /* DrvSts status prefix valid (diskInPlace=8/installed=1) — hard-won v31/v32. */
                raw = NewPtrSysClear(sizeof(DrvSts) + 8);
                if (raw == NULL) { DS("  NewPtr failed"); break; }
                ds = (DrvSts *)raw;
                ds->track       = 0;
                ds->writeProt   = gSilWriteEnabled ? 0 : (char)0x80;
                ds->diskInPlace = 8;
                ds->installed   = 1;
                ds->sides       = 0;
                dq = (DrvQElPtr)&ds->qLink;
                dq->qType = 1;
                dq->dQDrvSz  = (unsigned short)(pcount & 0xFFFF);
                dq->dQDrvSz2 = (unsigned short)(pcount >> 16);
                AddDrive(refNum, dnum, dq);
                D1N("  AddDrive drive#=", dnum); D1N("    with refNum=", refNum);
                gDrives[gNDrives].inUse = 1; gDrives[gNDrives].port = (UInt8)port;
                gDrives[gNDrives].driveNum = dnum; gDrives[gNDrives].partStart = pstart;
                gDrives[gNDrives].partCount = pcount; gNDrives++;
                DN("  AddDrive Apple_HFS drive#=", dnum); DN("    partStart=", (long)pstart); DN("    partCount=", (long)pcount);
            }
        }
    }
    DN("disk init done, drives added=", gNDrives);
    D1N("scan complete: drives added=", gNDrives);
    /* ★★★ v79 -- THE I/O-WINDOW FEASIBILITY PROBE (healthy state, page-checked, cannot fault).
     * The SiI exposes the taskfile TWICE: the BAR5 memory window (which the gate kills) and the
     * legacy I/O-space BAR0-4 windows (OF-mapped at F20004xx). MacsBug could not read the I/O
     * logicals in the gated state -- but that is ambiguous: gated device vs simply no page mapping
     * in MacsBug's context. So: enumerate every BAR pairing from the node properties, and for each
     * I/O-space BAR ask the PAGE TABLES first (GetPageInformation -- query only, never faults).
     * Only if mapped, read the byte at +7 (ATA status in an SFF command block; ~0x50 = DRDY).
     * If an I/O window is mapped AND reads sane while healthy, v80 rebases ALL taskfile access
     * onto it and the memory-window gate becomes irrelevant -- fix by construction. */
    { SilBarInfo bars[8]; long nb = sil_bar_table((void *)&gSil.node, bars, 8); long bi;
      UInt16 cmdNow = 0;
      D1N("I/O-window probe: BAR pairings found=", nb);
      /* v80: print EVERY pairing row FIRST, so a later fault cannot cost the survey (v79 lost
       * 6 of 7 rows to its own crash). */
      for (bi = 0; bi < nb; bi++) {
        Str255 L; L[0]=0;
        PApp(L,"  cfg 0x"); PAppHex(L, bars[bi].cfgReg);
        PApp(L," space=");  PAppN(L, (long)bars[bi].space);
        PApp(L," phys=0x"); PAppHex(L, bars[bi].phys);
        PApp(L," log=0x");  PAppHex(L, bars[bi].logical);
        DWriteRaw(L);
      }
      /* v80: ARM CHECK before any I/O-space read. bring-up now sets command bit 0 (I/O Space
       * Enable -- v79's crash was reading a window the card was never told to decode). Read the
       * command register back: if bit 0 did not stick, the device hardwires it off and the I/O
       * path simply does not exist on this card -- log and DON'T read (fault-proof). */
      cmdNow = sil_pci_cmd_read();
      { Str255 L; L[0]=0; PApp(L,"  PCI command now=0x"); PAppHex(L,(unsigned long)cmdNow); DWriteRaw(L); }
      if (!(cmdNow & 0x0001)) {
        D1S("  I/O decode refused (bit0 will not stick) -- no I/O path on this card; NOT reading");
      } else {
        for (bi = 0; bi < nb; bi++) {
          /* v81: +7 is only valid inside the 8-byte COMMAND blocks (cfg 0x10/0x18). v80 read +7 on
           * the 4-byte CONTROL BAR (cfg 0x14) -- past its decode = master abort = v80's own crash. */
          if (bars[bi].space == 1 && bars[bi].logical != 0 &&
              (bars[bi].cfgReg == 0x10 || bars[bi].cfgReg == 0x18)) {
            UInt8 pibuf[64]; PageInformation *pi = (PageInformation *)pibuf; OSStatus pst; long j;
            Str255 L;
            for (j = 0; j < (long)sizeof(pibuf); j++) pibuf[j] = 0;
            pst = GetPageInformation(kCurrentAddressSpaceID, (ConstLogicalAddress)bars[bi].logical,
                                     0x10UL, kPageInformationVersion, pi);
            if (pst == 0 && pi->count >= 1) {
              UInt8 b7 = *(volatile UInt8 *)(bars[bi].logical + 7);
              L[0]=0; PApp(L,"  log 0x"); PAppHex(L,bars[bi].logical);
              PApp(L," MAPPED; byte@+7=0x"); PAppHex(L,(unsigned long)b7); DWriteRaw(L);
            } else {
              L[0]=0; PApp(L,"  log 0x"); PAppHex(L,bars[bi].logical);
              PApp(L," NOT page-mapped (st="); PAppN(L,(long)pst); PApp(L,")"); DWriteRaw(L);
            }
          }
        }
      }
    }
    { Str255 L; L[0]=0; PApp(L,"taskfile bases: port0=0x"); PAppHex(L, gSil.ioTF[0]);
      PApp(L," port1=0x"); PAppHex(L, gSil.ioTF[1]);
      PApp(L," (0 = BAR5 memory window fallback)"); DWriteRaw(L); }
    /* ★★★★ v85 -- THE CONTEXT DISCRIMINATOR. Everything about WHAT we do to the chip has now been
     * eliminated (time, USB, interrupts, config races, warm state, power, our instruments,
     * proxy-completion, DIPM). What remains untested is the CONTEXT: the scan path is native PPC in a
     * tight loop and has never faulted; the File-Manager path arrives through the 68K emulator and
     * Mixed Mode, SPACED OUT over time, and dies every run. This test reproduces the FM path's
     * TIMING inside the scan path's safe context -- same disk_rw, same taskfile, but with FM-like
     * gaps between ops -- and it can LOG, because gLogQuiet is not set yet and no File Manager call
     * is in flight (the v58 re-entrancy freeze does not apply here).
     * If a spaced read faults: the gate is TIMING/idle-related and now reproducible at task level
     * with full logging -- an enormous debugging upgrade. If all 12 pass: the fault needs the FM /
     * MixedMode context itself, which points at re-entrancy or the emulated-caller path. */
    if (gNDrives > 0) {
        /* ★★★★ v87 -- THE SIZE LADDER. v86 settled that TIMING is not the trigger: 12 single-block
         * reads at 400 ms spacing ALL PASSED, and the app-installed vehicle failed identically to the
         * ROM one. What is left is REQUEST SIZE -- and it is a genuine blind spot: gBounce is 32
         * blocks, so anything larger becomes a MULTI-CHUNK loop (back-to-back ATA commands with
         * taskfile access between them), and EVERY successful operation in this project's history has
         * been a SINGLE block: the scan reads, the spaced test, IDENTIFY (PIO). A multi-chunk transfer
         * has literally never been tested. seq=2 fits: FM op 1 = the MDB (1 block, single chunk, ok),
         * op 2 = a larger read = the first multi-chunk transfer = the crash.
         * The 32 -> 33 boundary is the entire experiment. Runs in the safe scan context, so a failure
         * is LOGGED rather than fatal-in-PBMountVol, and names the exact size that breaks. */
        static const UInt32 ladder[] = { 1, 8, 16, 32, 33, 40, 64, 128 };
        int t; int okAll = 1; UInt32 base = gDrives[0].partStart;
        Ptr big = NewPtrSysClear(128UL * 512UL);          /* 64 KB scratch, freed below */
        { Str255 L; L[0]=0;
      PApp(L,"FIFO cfg: cacheline-raw="); PAppN(L,(long)gSil.fifoRaw);
      PApp(L," cls="); PAppN(L,(long)gSil.fifoCls);
      PApp(L,"  port0 reg(0x40) reads back=0x"); PAppHex(L, sil_r32(gSil.bar5, 0x40UL));
      PApp(L, gSil.fifoRaw ? "" : "  (raw was 0 -> used the 8-dword fallback)"); DWriteRaw(L); }
    { Str255 L; L[0]=0;
      PApp(L,"staging buffer: base=0x"); PAppHex(L,(unsigned long)sil_stage_buf());
      PApp(L," phys=0x"); PAppHex(L,(unsigned long)sil_stage_phys());
      PApp(L," bytes="); PAppN(L,(long)sil_stage_bytes());
      PApp(L," segs="); PAppN(L,(long)sil_stage_segs());
      PApp(L, sil_stage_segs()==1 ? "  (CONTIGUOUS -> 1-entry PRD)" : "  *** NOT CONTIGUOUS ***");
      DWriteRaw(L); }
    /* ★ v94: the transfer-mode register, reported before anything else can muddy it. 0/1 = a PIO
     * mode, 2 = MDMA, 3 = UDMA (bits[1:0]). If as-found is 0 or 1, the answer is on this line. */
    { Str255 L; L[0]=0;
      PApp(L,"xfer_mode(0xB4): as-found=0x"); PAppHex(L,(unsigned long)gSil.xferAsFound);
      PApp(L,"  dev0-mode="); PAppN(L,(long)(gSil.xferAsFound & 3));
      PApp(L, (gSil.xferAsFound & 3) == 3 ? " (UDMA)" :
              (gSil.xferAsFound & 3) == 2 ? " (MDMA)" : " *** PIO -- never programmed ***");
      PApp(L,"  now=0x"); PAppHex(L,(unsigned long)gSil.xferNow); DWriteRaw(L); }
    /* ★★★★★ v95 -- THE CARD'S PCI CONFIG SPACE, WHICH NOTHING HAS EVER CONFIGURED. v94 measured the
     * cache-line register at 1 dword (a 4-byte "cache line" on a 32-byte-line G4) and then proved it
     * ACCEPTS 8 -- so the register is writable and the firmware simply never set it. OS 9 does not
     * configure it because no driver claimed the card, and the FCode set up only enough to exist. The
     * latency timer is the other half of that neglect and has never been read. */
    { Str255 L; L[0]=0;
      PApp(L,"PCI cfg BEFORE: cmd=0x");   PAppHex(L,(unsigned long)sil_pci_cmd_read());
      PApp(L," status=0x");               PAppHex(L,(unsigned long)sil_pci_status());
      PApp(L," cacheline=");              PAppN(L,(long)sil_pci_cacheline());
      PApp(L," latency=");                PAppN(L,(long)sil_pci_latency()); DWriteRaw(L); }
    { Str255 L; L[0]=0;
      PApp(L,"PCI cfg AFTER:  cacheline write 8 -> "); PAppN(L,(long)sil_pci_set_cacheline(8));
      PApp(L,"  latency write 32 -> ");               PAppN(L,(long)sil_pci_set_latency(32));
      DWriteRaw(L); }
    sil_pci_status_clear(0xF900);        /* start the experiment with a clean slate */
    /* ★★★★★ v94 -- THE 2x2 MATRIX. v93 settled that the command path is sound (PIO reads the same 8
     * sectors perfectly) and the PRD is right (0xEFC moved + 0x104 remaining = exactly the 0x1000 we
     * programmed). What is left is how the controller was CONFIGURED, and there are exactly two
     * never-programmed knobs: the per-port transfer mode (untouched in 93 builds) and the FIFO
     * threshold (driven to its 0x0101 floor by a PCI cache-line register that reads 1). Rather than
     * bet a hardware run on one of them, test all four combinations of the 8-block read -- the
     * smallest known-failing size -- and report bytes-moved for each. Four cells, one run, and no
     * reading required: the table says which factor matters, or whether it needs both, or neither. */
    /* ★★★★★ v95 -- THE CONTENT ORACLE, FIRST, BECAUSE v94's INSTRUMENTS LIED THREE WAYS.
     * v94's matrix reported "8 BLOCKS OK" for all four cells and concluded the FIFO threshold was the
     * cause. All three parts of that were wrong:
     *   1. It called disk_rw, which by cell 2 was serving reads through the NEW PIO FALLBACK -- so the
     *      pass/fail column measured the fallback, not DMA. dmaShorts=3 and pioFallbacks=11 in the
     *      same log prove cells 0/1/2 all short-transferred. I contaminated my own experiment with the
     *      feature I added in the same build.
     *   2. xferAsFound was re-captured on every call, so after cell 1 programmed UDMA the "as-found"
     *      control read back 3 -- visible in the log as `cell 2: xfer-mode=3 (as-found)`.
     *   3. NOTHING EVER CHECKED A BYTE. "ok" meant the call returned 1. That is also what v93's
     *      headline "PIO SUCCEEDED" really meant, and it is why the mount then failed with extFSErr:
     *      the PIO path had its byte pairs swapped (fixed in sil3512_ata.c this build).
     * ⇒ RULE EARNED THE HARD WAY: a transfer test that does not compare CONTENT is not a test.
     * The oracle: read the volume's MDB (partStart+2) by single-block DMA -- the one path with a
     * clean bill of health at every size -- and check for HFS 'BD'; then read the same block by PIO
     * and compare all 512 bytes. Two independent paths agreeing on a known signature is proof. */
    if (SIL_SELFTEST && big) {
        int port = gDrives[0].port;
        Ptr mdbD = NewPtrSysClear(512), mdbP = NewPtrSysClear(512);
        D1S("--- v95 CONTENT ORACLE (MDB at partStart+2, DMA vs PIO, 512 bytes) ---");
        if (!mdbD || !mdbP) D1S("  (alloc failed -- oracle skipped)");
        else {
            int dOK, pOK, same = 1; UInt32 i; Str255 L;
            gPioNoFallback = 1;                     /* DMA means DMA in every test from here on */
            dOK = disk_rw(port, base + 2UL, 1, (UInt8 *)mdbD, 0);
            pOK = sil_ata_read_pio(&gSil, port, base + 2UL, 1, (UInt8 *)mdbP);
            for (i = 0; i < 512UL; i++)
                if (((UInt8 *)mdbD)[i] != ((UInt8 *)mdbP)[i]) { same = 0; break; }
            L[0]=0; PApp(L,"  DMA  1-blk ret="); PAppN(L,(long)dOK);
            PApp(L,"  sig=0x"); PAppHex(L,(unsigned long)
                (((UInt8 *)mdbD)[0] << 8 | ((UInt8 *)mdbD)[1]));
            /* v96: accept 'H+' (0x482B) too. v95's oracle only knew HFS 'BD' and reported "not 'BD'"
             * on a volume whose block 2 reads 48 2B 00 04 ... |H+.... .8.10| -- a PURE HFS PLUS volume
             * header, which is correct data and a wrong expectation. The 512-byte DMA-vs-PIO compare
             * came back IDENTICAL in the same breath, which is the evidence that actually mattered. */
            PApp(L, ((((UInt8 *)mdbD)[0]==0x42 && ((UInt8 *)mdbD)[1]==0x44) ||
                     (((UInt8 *)mdbD)[0]==0x48 && ((UInt8 *)mdbD)[1]==0x2B))
                    ? "  *** HFS/HFS+ SIGNATURE -- DMA CONTENT IS CORRECT ***" : "  UNRECOGNISED"); DWriteRaw(L);
            L[0]=0; PApp(L,"  PIO  1-blk ret="); PAppN(L,(long)pOK);
            PApp(L,"  sig=0x"); PAppHex(L,(unsigned long)
                (((UInt8 *)mdbP)[0] << 8 | ((UInt8 *)mdbP)[1]));
            PApp(L, ((((UInt8 *)mdbP)[0]==0x42 && ((UInt8 *)mdbP)[1]==0x44) ||
                     (((UInt8 *)mdbP)[0]==0x48 && ((UInt8 *)mdbP)[1]==0x2B))
                    ? "  *** HFS/HFS+ SIGNATURE -- PIO BYTE ORDER IS FIXED ***" : "  UNRECOGNISED"); DWriteRaw(L);
            L[0]=0; PApp(L,"  DMA vs PIO 512-byte compare: ");
            PApp(L, same ? "*** IDENTICAL -- both paths are byte-correct ***"
                         : "*** DIFFER -- first mismatch at offset ");
            if (!same) { PAppN(L,(long)i); PApp(L," ***"); } DWriteRaw(L);
            DHexRaw("  DMA[0..15]", (UInt8 *)mdbD, 16);
            DHexRaw("  PIO[0..15]", (UInt8 *)mdbP, 16);
        }
        if (mdbD) DisposePtr(mdbD);
        if (mdbP) DisposePtr(mdbP);

        /* ★★★★★ v95 -- THE LATENCY SWEEP, and it is a measurement rather than a guess this time.
         * What v92-v94 actually established about the short transfer:
         *   - the PRD is right (moved + remaining = exactly the programmed count, every time)
         *   - the command path is right (the device delivers N sectors' worth of DRQ blocks)
         *   - the SATA link is CLEAN (SError = 0 at every stall, Gen1 up)
         *   - the chip reports no PCI error of its own (BMDMA ERR never sets)
         *   - neither xfer_mode (MDMA as-found, or UDMA) nor the FIFO threshold changes anything
         *   - 512 bytes ALWAYS completes; anything larger stops after a RANDOM amount in a NARROW
         *     BAND (2792 / 3324 / 3836 / 4508 / 4860 bytes) whether we asked for 4, 8 or 16 KB
         * A random stop in a fixed band is a HOST-SIDE DRAIN problem, not an encoding problem: the
         * FIFO fills faster than the card can empty it across PCI, and the amount it manages first
         * depends on who else is using the bus. The card's ability to hold the bus is the latency
         * timer -- config 0x0D, never read in 94 builds, on a card whose cache-line register was
         * still sitting at a nonsense 1 because nothing ever configured it.
         * So: sweep it, at the smallest failing size, with the PIO fallback OFF, and read the PCI
         * STATUS register after each attempt -- its latched bits name a master/target abort outright.
         * The table cannot be ambiguous: bytes-moved per latency value, plus the abort verdict. */
        /* ★★★★★ v96 -- THE RELIABILITY SWEEP. v95 found the root cause and this run turns it into the
         * two numbers we ship. What v95 measured, and it was monotonic and unambiguous:
         *     latency   0 -> moved 2556 of 4096      latency  32 -> moved 3324 of 4096
         *     latency   8 -> moved 2300 (readback 0) latency 128 -> 4096 COMPLETE BY DMA
         * and at latency 128 the ceiling had risen to ~7800 bytes (a 16-block request moved 7808 of
         * 8192, a 33-block one 7932). So the ceiling is a HARD BYTE LIMIT that scales with the card's
         * bus-hold budget: SATA Gen1 (150 MB/s) outruns what this card can drain to a shared 33 MHz
         * PCI bus, the FIFO overruns on any command that outlasts its budget, and how far it gets
         * depends on bus contention -- which is exactly why the stop offset was always random inside a
         * band. Requests BELOW the ceiling complete perfectly, every time.
         * ⇒ Linux reached the identical conclusion for this chip family and shipped the identical
         * remedy: sata_sil.c sil_dev_config() sets dev->max_sectors = 15. 15 sectors = 7680 bytes; our
         * measured ceiling was 7164-7932. Same limit, found independently, 20 years apart.
         * ⚠ BUT 15 IS NOT SAFE HERE: our WORST observation was 7164 bytes, which is BELOW 7680. A
         * single-shot test would have called 15 good and shipped a driver that corrupts under load.
         * So this sweep uses REPETITION -- the variance IS the measurement -- and it validates CONTENT
         * against PIO, because "the call returned 1" is what cost us v93 and v94. */
        {
            static const UInt32 caps[5] = { 8, 12, 15, 16, 24 };
            static const UInt8  lats[3] = { 16, 32, 64 };
            const int REPS = 6;
            int ci, li, r, bestCap = 0; UInt8 bestLat = 128;
            Ptr chk = NewPtrSysClear(24UL * 512UL);       /* PIO reference for the content check */
            gSilXferMode = 3; gSilFifoCfg = 0x0202;       /* both proven harmless; keep them correct */
            gPioNoFallback = 1;                           /* DMA means DMA */

            { Str255 L; L[0]=0; PApp(L,"latency probe: write 128 -> readback ");
              /* ★★★★★ v145 -- WAS 240, LOWERED TO 128, AND THIS IS NOT COSMETIC. This is the v96
               * sweep's register-width probe: write a big value, read back what sticks. The exposure at
               * the high value is microseconds here, not a whole sweep, so it is far less dangerous than
               * v143 -- but a 192..240 clock bus-hold is what hung v140 and v143 by starving the shared
               * 33 MHz bus during File Manager writes, and this block goes LIVE the moment anyone builds
               * SIL_SELFTEST=1, which is precisely what a future dev investigation would do.
               * We already know the answer the probe was looking for: 128 is sufficient (v142 proved it
               * supports cap 24) and 240 is harmful. A register-width curiosity is not worth any hang
               * risk. Found by scripts/check-measure-block.py, which flagged it in dead code before it
               * could ever be built live. */
              PAppN(L,(long)sil_pci_set_latency(128));
              PApp(L,"   write 128 -> "); PAppN(L,(long)sil_pci_set_latency(128));
              PApp(L,"  (granularity 16: v95 saw 8 read back as 0)"); DWriteRaw(L); }

            D1S("--- v96 PHASE B: largest per-command chunk that passes 6/6 at latency 128 ---");
            for (ci = 0; ci < 5; ci++) {
                UInt32 n = caps[ci], worst = 0xFFFFFFFFUL;
                int pass = 0, same = 1; Str255 L;
                gSilMaxSect = n;                       /* one command per attempt, exactly n sectors */
                sil_program_port_cfg(&gSil, port);
                for (r = 0; r < REPS; r++) {
                    gDmaBroken = 0; gSil.dmaShorts = 0;
                    sil_pci_status_clear(0xF900);
                    if (disk_rw(port, base + 64UL, n, (UInt8 *)big, 0)) pass++;
                    else { UInt32 mv = gSil.lastDmaAddr - sil_stage_phys();
                           if (mv < worst) worst = mv; }
                }
                /* CONTENT CHECK: the same sectors by PIO must match byte for byte. A DMA that
                 * reported success but delivered wrong bytes is the one failure mode that would
                 * silently corrupt a volume, and only a compare can see it. */
                if (chk && pass == REPS
                    && sil_ata_read_pio(&gSil, port, base + 64UL, (UInt16)n, (UInt8 *)chk)) {
                    UInt32 i;
                    for (i = 0; i < n * 512UL; i++)
                        if (((UInt8 *)big)[i] != ((UInt8 *)chk)[i]) { same = 0; break; }
                }
                L[0]=0; PApp(L,"  cap="); PAppN(L,(long)n); PApp(L," sect (");
                PAppN(L,(long)(n * 512UL)); PApp(L," B): ");
                PAppN(L,(long)pass); PApp(L,"/"); PAppN(L,(long)REPS); PApp(L," by DMA");
                if (pass < REPS) { PApp(L,"  worst moved="); PAppN(L,(long)worst); }
                PApp(L, pass == REPS ? (same ? "  content=MATCHES PIO" : "  *** CONTENT DIFFERS ***")
                                     : "");
                DWriteRaw(L);
                if (pass == REPS && same && n > (UInt32)bestCap) bestCap = (int)n;
                sil_delay_ms(150);
            }

            D1S("--- v96 PHASE C: smallest latency that keeps the best chunk at 6/6 ---");
            if (bestCap == 0) D1S("  (no chunk passed cleanly at latency 128 -- skipping)");
            else {
                gSilMaxSect = (UInt32)bestCap;
                for (li = 0; li < 3; li++) {
                    int pass = 0; Str255 L;
                    UInt8 got = sil_pci_set_latency(lats[li]);
                    sil_program_port_cfg(&gSil, port);
                    for (r = 0; r < REPS; r++) {
                        gDmaBroken = 0; gSil.dmaShorts = 0;
                        if (disk_rw(port, base + 64UL, (UInt32)bestCap, (UInt8 *)big, 0)) pass++;
                    }
                    L[0]=0; PApp(L,"  latency="); PAppN(L,(long)lats[li]);
                    PApp(L," (readback "); PAppN(L,(long)got); PApp(L,")  cap=");
                    PAppN(L,(long)bestCap); PApp(L," -> "); PAppN(L,(long)pass);
                    PApp(L,"/"); PAppN(L,(long)REPS); DWriteRaw(L);
                    if (pass == REPS && lats[li] < bestLat) bestLat = lats[li];
                    sil_delay_ms(150);
                }
            }
            if (chk) DisposePtr(chk);

            /* ⚠ Prefer the SMALLEST latency that works. A high latency timer lets this card hold the
             * PCI bus longer, which starves everything else on it -- the EHCI card, the internal ATA
             * bus, audio. "Don't break coexisting drivers" is a standing rule here, so we take the
             * least bus-hostile setting that is still reliable rather than simply maxing it out. */
            { Str255 L; L[0]=0; PApp(L,"  *** SHIPPING CONFIG: cap=");
              PAppN(L,(long)(bestCap ? bestCap : 8)); PApp(L," sectors, latency=");
              PAppN(L,(long)bestLat); PApp(L," ***"); DWriteRaw(L); }
            gSilMaxSect = (UInt32)(bestCap ? bestCap : 8);
            (void)sil_pci_set_latency(bestLat);
            sil_program_port_cfg(&gSil, port);
            gDmaBroken = 0; gSil.dmaShorts = 0;
            gPioNoFallback = 0;      /* the mount may use the fallback -- it is correct now */
        }
    }
    /* ★★★★★ v126 -- WITH THE SWEEP SKIPPED, APPLY ITS ANSWER EXPLICITLY. The sweep did not merely
     * measure; it SET the shipping configuration on its way out (gSilMaxSect = bestCap and
     * sil_pci_set_latency(bestLat)). Skipping it without this would leave gSilMaxSect at its static
     * default of 8 and the latency timer at whatever Open Firmware left. The values are the ones the
     * v96 sweep converged on across two runs and logged as "SHIPPING CONFIG: cap=24, latency=16".
     * (The cap is a DMA-only ceiling -- disk_rw applies it under !gSilUsePio, and PIO is the shipping
     * path -- so it is set for faithfulness and for whenever DMA is re-enabled, not because the
     * mount depends on it today.) */
    if (!SIL_SELFTEST && gNDrives > 0) {
        /* ★★★★★ v129 -- THE CAP MUST BE >= THE HYBRID GATE, OR THE GATE DEFEATS ITSELF. With DMA now
         * the default, leaving this at the v96-era 24 would split a 32-sector request into 24+8 --
         * two chunks -- and multi-chunk DMA is precisely what v127 proved wedges. 96 is the v128
         * measured single-chunk ceiling, so every request the gate admits (<= 96 blocks) stays ONE
         * chunk. Change these two numbers together or not at all. */
        gSilMaxSect = kSilDmaChunk;                        /* v151: the VALIDATED cap, not the gate */
        (void)sil_pci_set_latency(kSilDmaLatency);         /* v151: 128, not 16 */
        sil_program_port_cfg(&gSil, gDrives[0].port);
        /* ★ v151: print the values ACTUALLY set, read from the constants. The old text said
         * "cap=96 sectors, latency=16" while the code set cap=128/latency=16 -- a log that lied about
         * its own configuration, which is how the v150 misconfiguration survived a five-test
         * hardening pass unnoticed. */
        /* ★ v153: PROVE the 3512 errata workaround is in force, do not assume it. sfis_cfg is read back
     * after the write; if after != (before & ~3) the quirk did not take and DMA is running without the
     * one fix this chip specifically needs. Logged at scan time, where the File Manager is legal. */
    { Str255 L; int q;
      for (q = 0; q < SIL3512_N_PORTS; q++) {
          if (!gSil.port[q].present) continue;
          L[0]=0; PApp(L,"RERR_ON_DMA_ACT quirk port "); PAppN(L,(long)q);
          PApp(L,": sfis_cfg before=0x"); PAppHex(L, gSil.sfisBefore[q]);
          PApp(L,"  after=0x"); PAppHex(L, gSil.sfisAfter[q]);
          /* ★ v154: say what the WRITE did, not just the end state. v153b printed "IN FORCE" when
           * before==after==...54 -- bits already clear, write a no-op, hypothesis dead -- and the label
           * claimed a fix had landed. The self-misdescribing-log rule again (v125b banner, v150 gate).
           * v156: labels now match the restored Linux conditional -- only the 0x01 pattern is ever
           * rewritten, so a skip on 0x02/0x03 is faithful behaviour, not a failure. */
          PApp(L, ((gSil.sfisBefore[q] & 0x3UL) == 0UL)
                    ? "  ALREADY CLEAR (no write needed; errata was never the problem)"
                    : ((gSil.sfisBefore[q] & 0x3UL) == 0x01UL)
                        ? (((gSil.sfisAfter[q] & 0x3UL) == 0UL) ? "  CLEARED by this write"
                                                                : "  !! WRITE DID NOT TAKE")
                        : "  left as found (not the 0x01 pattern Linux rewrites)");
          DWriteRaw(L);
      } }
    { Str255 L; L[0]=0; PApp(L,"*** shipping config: chunk cap=");
          PAppN(L,(long)gSilMaxSect); PApp(L," sect, latency=");
          PAppN(L,(long)kSilDmaLatency); PApp(L,", DMA gate=<=");
          PAppN(L,(long)kSilDmaMaxReq); PApp(L," blk ***"); DWriteRaw(L); }
    }
    D1S("--- v87 SIZE LADDER (multi-chunk discriminator; bounce=32 blk) ---");
        if (!SIL_SELFTEST) D1S("  (skipped -- shipping build, SIL_SELFTEST=0)");
        else if (!big) D1S("  (scratch alloc failed -- ladder skipped)");
        else {
            for (t = 0; t < (int)(sizeof(ladder)/sizeof(ladder[0])) && okAll; t++) {
                UInt32 n = ladder[t];
                UInt32 chunks = (n + 31UL) / 32UL;
                UInt32 pioBefore = gSil.pioFallbacks;   /* v95: DMA or fallback? */
                Str255 L; L[0]=0;
                PApp(L,"  read "); PAppN(L,(long)n); PApp(L," blk (");
                PAppN(L,(long)chunks); PApp(L, chunks > 1 ? " chunks, MULTI)" : " chunk)"); DWriteRaw(L);
                /* ⚠ v97: the phase trace is now emitted only OUTSIDE the command-to-START window
                 * (sil3512_ata.c), but every one of its lines is still a ~190 ms synchronous boot-volume
                 * write. Keep it off for the ladder's own timing and turn it on only when a size fails
                 * and we need the detail -- the trace is for diagnosis, not for measurement. */
                if (!disk_rw(gDrives[0].port, base + 64UL, n, (UInt8 *)big, 0)) {
                    gDmaVerbose = 0;
                    L[0]=0; PApp(L,"    *** DMA FAILED at "); PAppN(L,(long)n);
                    PApp(L," blocks / "); PAppN(L,(long)chunks); PApp(L," chunks ***"); DWriteRaw(L);
                    /* ★ v93: same sectors, NO DMA -- does the command path deliver them? */
                    D1N("    PIO discriminator: reading the SAME ", (long)n);
                    if (sil_ata_read_pio(&gSil, gDrives[0].port, base + 64UL, (UInt16)n, (UInt8 *)big)) {
                        L[0]=0; PApp(L,"      PIO SUCCEEDED -> the command path is fine; the DMA "
                                        "engine/PRD is the fault"); DWriteRaw(L);
                        DHex("      PIO blk0", (UInt8 *)big, 8);
                    } else {
                        L[0]=0; PApp(L,"      PIO ALSO FAILED -> the device is not delivering "); 
                        PAppN(L,(long)n); PApp(L," sectors for our command encoding"); DWriteRaw(L);
                    }
                    D1N("    tf refusals=", (long)gSil.tfRefused);
                    okAll = 0;
                } else {
                    /* ★ v95: say HOW it passed. v94's ladder printed a bare "ok" for all eight
                     * sizes while the last five were being served entirely by the PIO fallback,
                     * which reads as "DMA works at 128 blocks" and is the opposite of the truth. */
                    Str255 M; gDmaVerbose = 0; M[0]=0;
                    PApp(M,"    ok  via ");
                    if (gSil.pioFallbacks != pioBefore) {
                        PApp(M,"PIO fallback ("); PAppN(M,(long)(gSil.pioFallbacks - pioBefore));
                        PApp(M," chunk(s))");
                    } else {
                        PApp(M,"DMA, moved=");
                        PAppN(M,(long)(gSil.lastDmaAddr - sil_stage_phys()));
                        PApp(M," remain="); PAppN(M,(long)(gSil.lastDmaRemain & 0xFFFFUL));
                    }
                    DWriteRaw(M);
                }
                if (okAll) sil_delay_ms(200);
            }
            DisposePtr(big);
            D1N("size-ladder result (1=all passed): ", (long)okAll);
        }
        /* ★★★★★ v97 -- DO NOT LET THE DIAGNOSTICS POISON THE REAL MOUNT. The ladder deliberately drives
         * transfers past the known-good size, so it ALWAYS latched gDmaBroken before PBMountVol ran --
         * meaning the mount has never once been attempted from a clean state, in any build. v95 and v96
         * both hung there. Reset every latch and counter, and put the port back into the shipping
         * configuration, so what the File Manager meets is the driver we intend to ship. */
        gDmaBroken = 0; gSil.dmaShorts = 0; gPioNoFallback = 0;
        gSil.wedgeResets = 0; gSil.pioFallbacks = 0;
        sil_program_port_cfg(&gSil, gDrives[0].port);
        D1S("*** diagnostics complete -- latches cleared, shipping config restored for the mount ***");

        /* ★★★★★ v99 -- SELF-TEST THE TWO PATHS THAT HAVE NEVER EXECUTED ON HARDWARE, HERE, WHERE A
         * FAILURE IS A LOG LINE INSTEAD OF A MacsBug. v98 MOUNTED (first correct mount in this
         * project's history) and then crashed when the volume was OPENED. Opening a volume does two
         * things the mount never did: it reads the catalog B-tree at offsets past 2 GiB, which is the
         * ONLY thing that exercises pb_block's WIDE-POSITIONING branch, and it WRITES (volume dirty
         * flag, Desktop DB) -- through sil_ata_write_pio, which I added in v97 and which had never
         * once run. Both went live for the first time in the same instant the crash happened.
         * ⚠ Neither has ever been validated. That is on me: v75 added the wide branch and I have
         * carried "the v75 wide-positioning fix has never been proven" in the notes for twenty builds
         * while chasing DMA. Prove them now, in the safe context, before the Finder can reach them. */
        {
            int p = gDrives[0].port; UInt32 ps = gDrives[0].partStart;
            /* --- TEST 1: pb_block's wide branch. A pure arithmetic check against a synthesised
             * XIOParam -- no hardware needed, but done ON hardware because the risk being tested is
             * STRUCT LAYOUT: ioWPosOffset must overlay ioPosOffset exactly, and if the union does not
             * line up the way the headers imply, every read past 2 GiB lands somewhere else. */
            { XIOParam x; UInt32 got, want; int i; Str255 L; int pass = 1;
              static const UInt32 hiv[3] = { 0, 0, 1 };
              static const UInt32 blkv[3] = { 4194304UL, 5000000UL, 8388608UL };  /* 2 GiB, 2.4 GiB, 4 GiB */
              D1S("--- v99 TEST 1: pb_block wide positioning (the v75 fix, never proven) ---");
              for (i = 0; i < 3; i++) {
                  UInt8 *z = (UInt8 *)&x; UInt32 k;
                  for (k = 0; k < sizeof(x); k++) z[k] = 0;
                  x.ioPosMode = (short)(fsFromStart | kUseWidePositioning);
                  want = blkv[i];
                  x.ioWPosOffset.hi = (SInt32)hiv[i];
                  x.ioWPosOffset.lo = (UInt32)(want - hiv[i] * 8388608UL) * 512UL;
                  got = pb_block((ParmBlkPtr)&x);
                  L[0]=0; PApp(L,"  wide hi="); PAppN(L,(long)hiv[i]);
                  PApp(L," lo=0x"); PAppHex(L,x.ioWPosOffset.lo);
                  PApp(L," -> block "); PAppN(L,(long)got);
                  PApp(L," want "); PAppN(L,(long)want);
                  PApp(L, got == want ? "  ok" : "  *** WRONG ***"); DWriteRaw(L);
                  if (got != want) pass = 0;
              }
              L[0]=0; PApp(L, pass ? "  TEST 1 PASSED -- wide reads land on the right block"
                                   : "  *** TEST 1 FAILED -- every read past 2 GiB goes to the WRONG"
                                     " BLOCK; this is a data-corruption bug, writes stay OFF ***");
              DWriteRaw(L);
              gWideOK = pass;
            }
            /* --- TEST 2: the PIO write path. Read a block, write the SAME BYTES back, read again and
             * compare. The data on the platter is unchanged by construction, so a broken write path
             * costs nothing, while a structural defect (wrong count, buffer walk, byte order inverted)
             * shows up immediately as a mismatch or a device error. Byte order especially: getting it
             * backwards on a WRITE corrupts the volume instead of merely failing to mount it. */
            /* ★★★★★ v100 -- TEST 2 NOW MIRRORS WHAT THE FINDER ACTUALLY DOES. v99's version wrote ONE
             * sector at ONE low LBA, passed, and armed writes -- and then every real file copy failed
             * with a disk error. That is a self-test that validated the easiest possible case and
             * certified the hard ones. Production writes differ in exactly three ways, so test all
             * three: MULTI-SECTOR counts (PIO now gets the whole 128-sector staging buffer, so a real
             * write can be 64 KB in one command), a HIGH LBA past 2 GiB (the wide-positioning
             * territory the catalog and allocation files live in), and the full disk_rw path rather
             * than a bare call to the ATA primitive.
             * ⚠ RULE: a self-test whose coverage is narrower than production is worse than no
             * self-test, because it converts "unknown" into a false "proven". */
            { Ptr a = NewPtrSysClear(65536UL), b = NewPtrSysClear(65536UL);
              int wok = 1; int t2; Str255 L;
              static const UInt32 wsect[4] = { 1, 8, 32, 128 };
              D1S("--- v100 TEST 2: PIO write path at production sizes AND a high LBA ---");
              if (!a || !b) { D1S("  (alloc failed -- test skipped, writes stay OFF)"); wok = 0; }
              else for (t2 = 0; t2 < 5 && wok; t2++) {
                  /* t2 0..3 = 1/8/32/128 sectors low; t2 4 = 8 sectors PAST 2 GiB (block > 4194304) */
                  UInt32 n  = (t2 < 4) ? wsect[t2] : 8UL;
                  UInt32 hi = 4194304UL + 4096UL;            /* 2 GiB + 2 MB into the partition */
                  UInt32 blk = (t2 < 4) ? (ps + 64UL) : (ps + hi);
                  UInt32 i; int same = 1; const char *why = 0;
                  if (t2 == 4 && (hi + n) >= gDrives[0].partCount) {
                      D1S("  (partition too small for the >2 GiB write test -- skipped)");
                      continue;
                  }
                  if      (!sil_ata_read_pio (&gSil, p, blk, (UInt16)n, (UInt8 *)a))       why = "reference read FAILED";
                  else if (!sil_ata_write_pio(&gSil, p, blk, (UInt16)n, (const UInt8 *)a)) why = "WRITE FAILED (device rejected it)";
                  else if (!sil_ata_read_pio (&gSil, p, blk, (UInt16)n, (UInt8 *)b))       why = "verify read FAILED";
                  else {
                      for (i = 0; i < n * 512UL; i++)
                          if (((UInt8 *)a)[i] != ((UInt8 *)b)[i]) { same = 0; break; }
                      if (!same) why = "READBACK DIFFERS -- the write path CORRUPTS";
                  }
                  L[0]=0; PApp(L,"  write "); PAppN(L,(long)n); PApp(L," sect at lba ");
                  PAppN(L,(long)blk);
                  PApp(L, (t2 == 4) ? " (PAST 2 GiB): " : ": ");
                  if (why) { PApp(L,"*** "); PApp(L,why); PApp(L," ***");
                             if (!same) { PApp(L," at offset "); PAppN(L,(long)i); }
                             wok = 0; }
                  else PApp(L,"ok -- read back identical");
                  DWriteRaw(L);
              }
              L[0]=0; PApp(L, wok ? "  TEST 2 PASSED at every production size and past 2 GiB"
                                  : "  *** TEST 2 FAILED -- see the failing size above ***");
              DWriteRaw(L);
              if (a) DisposePtr(a);
              if (b) DisposePtr(b);
              /* ★ THE SAFETY DECISION: writes are enabled ONLY if both self-tests pass. An untested
               * write path pointed at 112 GiB of the user's data is not something to leave armed on a
               * hunch, and a READ-ONLY volume is a genuinely useful outcome -- it mounts, it opens, it
               * copies files OFF, and Disk First Aid can verify it. Correctness first. */
              gSilWriteEnabled = (wok && gWideOK) ? 1 : 0;
              L[0]=0; PApp(L,"*** WRITES ");
              PApp(L, gSilWriteEnabled ? "ENABLED (both self-tests passed)"
                                       : "DISABLED -- volume mounts READ-ONLY (a self-test failed)");
              PApp(L," ***"); DWriteRaw(L);
            }

#if SIL_DMA_TUNE
            /* ---- v141: dataflow tune, REDESIGNED so the decisive question is also the cheapest.
             * ⚠ v140 HUNG THE MACHINE and it was my defect, twice over:
             *   - 7 caps x 4 latencies x 4 fifos = 112 combinations, not the "28" I wrote in the log
             *     string and the commit. x3 reads = 336 DMA attempts.
             *   - NO WALL-CLOCK ABORT AT ALL. The v134 block had one (45 s); this block silently did
             *     not. Each failing attempt costs up to the engine's 3 s hard deadline when IRQ never
             *     asserts -- which extreme values like fifo 0x1F1F and latency 240 invite -- so the
             *     worst case was ~17 minutes inside kOpen, which blocks the boot. The cursor kept
             *     moving (VBL-drawn) while the event loop starved: keys and clicks dead at the
             *     Keychain dialog.
             * ⇒ PHASE A IS ONE DECISIVE, CHEAP QUESTION: can DMA read ONE sector (512 B) at a failing
             * LBA, at the baseline config? If the card cannot absorb 512 bytes, no amount of cap or
             * FIFO or latency tuning can help and the answer is settled in ~6 seconds. Only if that
             * PASSES does phase B explore, escalating cap upward and stopping at the first failure.
             * Extreme values are dropped: fifo 0x1F1F and latency 240 are the likeliest causes of an
             * IRQ that never asserts, which is what made each failure cost 3 s instead of 50 ms.
             * ⇒ AND THE CONFIG IS RESTORED ON EVERY EXIT PATH, including the abort, so the card is
             * never left holding the shared 33 MHz bus at a long latency. ---- */
            {
                extern UInt32 gSilFifoCfg;
                /* ★★★★★ v142 -- LOCATE A FAILING LBA, DO NOT ASSUME ONE. v141 hard-coded 117,220,824
                 * because it failed in v134/v137/v139 -- but the drive has since been power-cycled and
                 * DFA-verified, and the boundary is a property of the drive's FTL state, not of the
                 * driver. If that LBA now succeeds, phase A prints SURVIVES and we conclude DMA is fine
                 * on the strength of a target that is no longer in the failing region. The measurement
                 * would read identically whether or not the hypothesis held, which is exactly the
                 * failure mode check 3 exists to catch.
                 * ⇒ So probe candidates and take the FIRST one that actually fails, and if NONE fail,
                 * say so loudly: "the effect did not reproduce after the power cycle" is a major finding
                 * in its own right, not a pass.
                 * ⚠ ORDERING: the PIO reference for each candidate is taken BEFORE the DMA probe at that
                 * candidate, so the oracle is never contaminated by a COMRESET. v139 took its PIO read
                 * after two failed DMAs and the PIO read then failed, which told us nothing. */
                UInt32 tgt = 0;
                /* ★ v145: 30 s, down from 40. With the per-cap failure cap (3) the pathological path
                 * is locate 3 s + phase A 6 s + 4 caps x 3 failures x 3 s = 45 s, so the abort DOES
                 * bite when things fail badly -- which is exactly when we want to stop. A clean run
                 * finishes in ~2 s because successes cost ~1 ms each, so this costs nothing real. */
                /* ★ v146 budget, counted longhand: locate 3 s + phase A 1x3 s + phase C 4 sizes x
                 * 2 failures x 3 s = 24 s  ==>  30 s worst case. A 35 s abort leaves headroom without
                 * letting a pathological run become a hang; a clean run is ~1 s (successes ~100 us). */
                const UInt32 kAbortUs = 35000000UL;      /* 35 s hard stop, checked every attempt */
                UInt32 tStart = sil_usec_now();
                Ptr ref = NewPtrSysClear(24UL * 512UL);
                Ptr got = NewPtrSysClear(24UL * 512UL);
                int refOk = 0, aborted = 0, phaseAok = 0;
                D1S("--- v141 DATAFLOW TUNE, bounded (40 s abort; phase A = 2 attempts) ---");
                if (!ref || !got) D1S("  (alloc failed -- skipped)");
                else {
                    UInt32 k;
                    UInt32 cap = gSil.port[p].nSectors;
                    UInt32 cand[3]; int nCand = 0, di;
                    cand[nCand++] = cap / 2UL;
                    cand[nCand++] = (cap / 4UL) * 3UL;
                    cand[nCand++] = cap - 4000UL;
                    /* ★ v142 check-1 catch: IDENTIFY CAN FAIL, and nSectors is where the candidates
                     * come from. The v141 boot logged "IDENTIFY failed (continuing on the LBA28 path)"
                     * with drives added=0, so cap really can be 0 or nonsense here. Without this guard
                     * every candidate is skipped, tgt stays 0, and the run prints "the effect did not
                     * reproduce" -- a confident wrong answer instead of "we never had a capacity". */
                    if (cap < 1000000UL) {
                        Str255 L; L[0]=0;
                        PApp(L,"  *** CAPACITY IMPLAUSIBLE (nSectors="); PAppN(L,(long)cap);
                        PApp(L,") -- IDENTIFY probably failed. NOT a result: the tune run cannot"
                               " choose targets and is skipped entirely. ***"); DWriteRaw(L);
                        nCand = 0;
                    }
                    if (nCand) D1S("  LOCATE: probing high LBAs for one that still truncates under DMA ...");
                    for (di = 0; di < nCand && !tgt; di++) {
                        UInt32 lb = cand[di]; int pk, dk;
                        if (lb + 24UL > cap) continue;
                        if ((UInt32)(sil_usec_now() - tStart) > kAbortUs) { aborted = 1; break; }
                        /* PIO reference for THIS candidate, before any DMA touches it */
                        gSilUsePio = 1; gPioNoFallback = 0; gDmaBroken = 0; gSilMaxSect = 24UL;
                        pk = disk_rw(p, lb, 24UL, (UInt8 *)ref, 0);
                        /* now the DMA probe at the same LBA */
                        gSilUsePio = 0; gPioNoFallback = 1; gDmaBroken = 0; gSil.dmaShorts = 0;
                        dk = disk_rw(p, lb, 24UL, (UInt8 *)got, 0);
                        { Str255 L; L[0]=0; PApp(L,"    candidate lba "); PAppN(L,(long)lb);
                          PApp(L,"  PIO="); PApp(L, pk ? "ok" : "FAIL");
                          PApp(L,"  DMA(24)="); PApp(L, dk ? "ok" : "FAIL");
                          if (!dk) { PApp(L,"  remain=0x"); PAppHex(L, gSil.lastDmaRemain); }
                          DWriteRaw(L); }
                        if (!dk) {
                            tgt = lb; refOk = pk;
                            (void)sil_port_linkup(&gSil, p); sil_program_port_cfg(&gSil, p);
                        }
                    }
                    if (!tgt && nCand) {
                        D1S("  *** NO FAILING LBA FOUND -- DMA read 24 sectors successfully at every");
                        D1S("      candidate. The truncation did NOT reproduce after the power cycle, so");
                        D1S("      it is a function of drive state rather than a fixed property. Phase A");
                        D1S("      and B are skipped: there is nothing failing left to tune against. ***");
                    } else {
                        Str255 L; L[0]=0; PApp(L,"  using failing lba "); PAppN(L,(long)tgt);
                        PApp(L,"  (PIO oracle "); PApp(L, refOk ? "available" : "UNAVAILABLE");
                        PApp(L,")"); DWriteRaw(L);
                        /* re-take the 1-sector PIO reference at the chosen target for phase A */
                        gSilUsePio = 1; gPioNoFallback = 0; gDmaBroken = 0;
                        refOk = disk_rw(p, tgt, 1UL, (UInt8 *)ref, 0);
                    }

                    /* ---- PHASE A: 512 bytes by DMA at the baseline config ---- */
                    if (tgt && !aborted) {
                    gSilFifoCfg = 0x0202UL; (void)sil_pci_set_latency(16);
                    sil_program_port_cfg(&gSil, p);
                    gSilUsePio = 0; gPioNoFallback = 1; gDmaBroken = 0; gSil.dmaShorts = 0;
                    gSilMaxSect = 1UL;
                    phaseAok = 1;
                    /* v146: ONE attempt. Phase A returned SURVIVES in v142, v144 and v145, so it is now
                     * a cheap sanity check that DMA works at all this boot, not an open question. The
                     * 3 s it frees goes to the multi-chunk test, which is this run's actual purpose. */
                    for (k = 0; k < 1UL; k++) {
                        UInt32 i; int ok;
                        for (i = 0; i < 512UL; i++) ((UInt8 *)got)[i] = 0;
                        ok = disk_rw(p, tgt, 1UL, (UInt8 *)got, 0);
                        if (!ok) {
                            { Str255 L; L[0]=0; PApp(L,"    phase A attempt "); PAppN(L,(long)(k+1));
                              PApp(L," FAILED  remain=0x"); PAppHex(L, gSil.lastDmaRemain);
                              PApp(L,"  bmStAtFail=0x"); PAppHex(L, gSil.lastBmSt);
                              PApp(L,"  (req=512 B)"); DWriteRaw(L); }
                            phaseAok = 0;
                            (void)sil_port_linkup(&gSil, p); sil_program_port_cfg(&gSil, p);
                        } else if (refOk) {
                            for (i = 0; i < 512UL; i++)
                                if (((UInt8 *)got)[i] != ((UInt8 *)ref)[i]) { phaseAok = 0;
                                    D1S("    phase A: read OK but CONTENT DIFFERS from PIO"); break; }
                        }
                        if ((UInt32)(sil_usec_now() - tStart) > kAbortUs) { aborted = 1; break; }
                    }
                    { Str255 L; L[0]=0;
                      PApp(L,"  *** PHASE A: single-sector DMA at a failing LBA = ");
                      PApp(L, phaseAok ? "SURVIVES" : "TRUNCATES"); PApp(L," ***"); DWriteRaw(L); }
                    if (!phaseAok) {
                        D1S("  => The card cannot absorb even 512 bytes from this drive at an unmapped");
                        D1S("     LBA. Cap, FIFO and latency tuning cannot fix a one-sector transfer, so");
                        D1S("     DMA is NOT viable for these reads on this card. PIO stays. Phase B");
                        D1S("     skipped -- there is nothing left for it to find.");
                    }

                    /* ---- PHASE B: only if a single sector works. Escalate cap; stop at first fail. ---- */
                    if (phaseAok && !aborted) {
                        /* ★★★★★ v143 -- EXTEND THE CAP LADDER ABOVE 24, AND DROP THE FIFO AXIS.
                         * v142's 9-point grid was clean and monotonic IN LATENCY ONLY:
                         *     latency 16 -> cap 2   |  latency 64 -> cap 8..16  |  latency 128 -> cap 24
                         * and all three FIFO values gave IDENTICAL results at every latency, so the FIFO
                         * threshold is irrelevant here and the axis is wasted attempts. It is bus-hold
                         * time: more PCI clocks per grant means more drain per grant, so the card's FIFO
                         * never overruns on a fast (unmapped) read. That is v96's mechanism confirmed,
                         * and it explains v96's error -- it swept latency at low MAPPED LBAs where
                         * delivery is slow and 16 sufficed, then shipped "cap=24, latency=16".
                         * ⚠ WHY THE CEILING MATTERS RATHER THAN JUST BEING NICE: v129's rule is that the
                         * cap and the request gate must move together. With cap=24 and the gate at 96
                         * blocks, a 25..96 block request splits into MULTIPLE chunks -- and multi-chunk
                         * DMA is what v127 proved wedges. So either the gate drops to 24 (DMA only for
                         * <=12 KB requests) or the cap rises to 96. cap=24 was merely the top of v142's
                         * ladder, not a measured hardware limit, so measure the real one. */
                        /* ★★★★★ v144 -- LATENCY IS CAPPED AT 128, PERMANENTLY, AND THE REASON IS A HANG
                         * I CAUSED TWICE. Correlation across four builds is exact:
                         *     v140  lats 16/64/128/240   -> HUNG
                         *     v141  lats 16/64/128       -> fine
                         *     v142  lats 16/64/128       -> fine
                         *     v143  lats 128/192/240     -> HUNG
                         * A PCI latency timer of 192..240 clocks lets this card hold the shared 33 MHz
                         * bus for ~5.8..7.3 us per grant. The MDD's bus also carries the boot disk and
                         * the USB2 card, so they starve -- and phase B writes to the LOG while that
                         * setting is live. Every log line is FSWrite + FlushVol on the boot volume, which
                         * this project has MEASURED at ~190 ms per line under load and up to 30 s in the
                         * USB2 case. So the hang was never the DMA attempts: it was 8 File Manager writes
                         * on a starved bus, and the 40 s abort could not help because the time was being
                         * spent inside those writes while the abort is only checked between caps.
                         * ⚠ THE DEEPER LESSON, which check 7 as written did not cover: I counted DMA
                         * attempt time and assumed the REST of the machine ran at normal speed. A knob
                         * that degrades the whole system also degrades the instrument measuring it. A
                         * measurement must not depend on shared resources the knob affects.
                         * ⇒ 128 is enough to answer the question anyway: v142 proved latency 128 supports
                         * cap 24, and the ONLY open question is whether cap can go ABOVE 24 at that same
                         * latency. 192/240 were never needed. One row, five caps, ten attempts. */
                        /* ★★★★★ v145 -- MEASURE A FAILURE RATE, NOT A CEILING. v144 contradicted v142
                         * at the same nominal config: latency 128 gave "max working cap=24" in v142 and
                         * a first-attempt failure at cap=24 in v144. Both were n=2. A FIFO overrun is a
                         * TIMING RACE, so pass/fail at n=2 is a coin flip and every "max working cap" I
                         * have reported from two reads is noise. That is check 6 -- correctness is not
                         * reliability -- which I wrote into the v143 commit and then designed v144 around
                         * anyway.
                         * The LATENCY TREND survives and is worth keeping: v142's nine points were
                         * monotonic across three independent FIFO values (16 -> cap 2, 64 -> cap 8,
                         * 128 -> cap 24), which does not happen by chance. It is the CEILING at a given
                         * latency that is not a binary.
                         * ⇒ So: up to 20 attempts per cap, stopping early after 3 failures, reporting
                         * successes/attempts. A rate is decidable -- 20/20 at some cap means DMA is
                         * usable there; 17/20 means it is not, at any speed. Bounded by construction:
                         * 4 caps x 3 failures x 3 s = 36 s worst case, under the 40 s abort, and
                         * successes cost ~1 ms each. */
                        /* ★★★★★ v146 -- THE LAST BLOCKER: DOES MULTI-CHUNK DMA WORK AT A CAP THAT IS
                         * INDIVIDUALLY RELIABLE? v145 settled the single-chunk question:
                         *     cap=2  20/20 CLEAN   (at a FAILING lba -- the worst case)
                         *     cap=8  19/20         (5% failure rate: unusable against DFA's millions of
                         *                           reads, at any speed)
                         * So cap=2 is trustworthy. But cap is the per-CHUNK size, and a request larger
                         * than the cap becomes MULTI-CHUNK -- which v127 proved wedges and nobody has
                         * diagnosed since. That leaves exactly two possibilities and no third:
                         *   - gate DMA to requests <= 2 blocks (1 KB): almost no File Manager traffic is
                         *     that small, so DMA serves nothing and the speedup is imaginary -- exactly
                         *     the "gate admits nothing" case the census check exists to catch.
                         *   - multi-chunk works, and a 128-block request becomes 64 chunks of 1 KB. At
                         *     ~100 us per command that is ~6.4 ms against PIO's ~32 ms.
                         * ⇒ FIX gSilMaxSect AT 2 and vary the REQUEST SIZE. caps[] is now a list of
                         * request sizes and chunks = ceil(size/2). This asks v127's question at a
                         * configuration we know is individually clean, which has never been possible.
                         * If it wedges, the speed hunt is over and v133 stands. */
                        static const UInt8  lats[]  = { 128 };
                        static const UInt32 fifos[] = { 0x0202UL };
                        static const UInt32 caps[]  = { 4UL, 8UL, 24UL, 64UL };   /* REQUEST sizes now */
                        int fi, li, ci, bestCap = 1; UInt8 bestLat = 16; UInt32 bestFifo = 0x0202UL;
                        UInt32 bestKbps = 0;
                        D1S("  PHASE B: escalating cap per latency; first failure ends that row.");
                        D1S("  cap=128 is deliberately EXCLUDED: 128 sect = 65536 B and a single PRD");
                        D1S("    entry encodes at most 65535 B, so v128 already saw 0/6 there for a");
                        D1S("    reason that has nothing to do with bus-hold. 96 is the useful ceiling");
                        D1S("    anyway -- it equals kSilDmaMaxReq, so gate and cap can align there.");
                        D1S("  latency is FIXED at 128 and dropped back to 16 after every cap: 192/240");
                        D1S("    starve the shared PCI bus and hung v140 and v143 during log writes.");
                        for (fi = 0; fi < 1 && !aborted; fi++) {
                          for (li = 0; li < 1 && !aborted; li++) {
                            UInt32 maxOk = 1UL;
                            for (ci = 0; ci < 4; ci++) {
                                UInt32 n = caps[ci]; int ok2 = 1; UInt32 t0, el;
                                if ((UInt32)(sil_usec_now() - tStart) > kAbortUs) { aborted = 1; break; }
                                gSilFifoCfg = fifos[fi]; (void)sil_pci_set_latency(lats[li]);
                                sil_program_port_cfg(&gSil, p);
                                gSilUsePio = 0; gPioNoFallback = 1; gDmaBroken = 0; gSil.dmaShorts = 0;
                                gSilMaxSect = 2UL;      /* v146: FIXED at the proven-clean chunk size */
                                t0 = sil_usec_now();
                                {   UInt32 good = 0, tried = 0, fails = 0;
                                    for (k = 0; k < 10UL; k++) {
                                        UInt32 i;
                                        if ((UInt32)(sil_usec_now() - tStart) > kAbortUs) { aborted = 1; break; }
                                        if (fails >= 2UL) break;      /* v146: 2, to fit the abort budget */
                                        for (i = 0; i < n * 512UL; i++) ((UInt8 *)got)[i] = 0;
                                        tried++;
                                        if (!disk_rw(p, tgt, n, (UInt8 *)got, 0)) {
                                            fails++;
                                            (void)sil_port_linkup(&gSil, p);
                                            sil_program_port_cfg(&gSil, p);
                                        } else good++;
                                    }
                                    gRateGood = good; gRateTried = tried;
                                    ok2 = (fails == 0UL && good > 0UL) ? 1 : 0;
                                }
                                el = (UInt32)(sil_usec_now() - t0);
                                /* ★★★★★ v144 -- DROP THE LATENCY BACK BEFORE ANYTHING ELSE HAPPENS,
                                 * ESPECIALLY BEFORE ANY LOG WRITE. Holding a high bus-hold across an
                                 * FSWrite+FlushVol on the boot volume is what hung v140 and v143. Check
                                 * 7 already said "restore inside the loop, not only at the end"; this is
                                 * that rule actually implemented rather than merely written down. */
                                (void)sil_pci_set_latency(16);
                                sil_program_port_cfg(&gSil, p);
                                {   Str255 L; L[0]=0;
                                    PApp(L,"      request="); PAppN(L,(long)n);
                                    PApp(L," blk = "); PAppN(L,(long)((n + 1UL) / 2UL));
                                    PApp(L, ((n + 1UL) / 2UL) > 1UL ? " CHUNKS (MULTI)" : " chunk (single)");
                                    PApp(L,"  success "); PAppN(L,(long)gRateGood);
                                    PApp(L,"/"); PAppN(L,(long)gRateTried);
                                    PApp(L, ok2 ? "  CLEAN" : "  FAILURES PRESENT");
                                    if (!ok2) { PApp(L,"  remain=0x"); PAppHex(L, gSil.lastDmaRemain); }
                                    DWriteRaw(L); }
                                if (!ok2) break;                 /* row ends at the first unclean cap */
                                maxOk = n;
                                /* ★★★★★ v146 -- THE KB/s FORMULA WAS STALE AND UNDERSTATED BY 10x.
                                 * It read (n*2)/2 = n, written when this loop did 2 reads; v145's loop
                                 * does up to 20, so 20 KB of traffic printed as 2 KB and cap=2's real
                                 * ~6.7-10 MB/s appeared as "1000 KB/s" -- which I nearly read as
                                 * "slower than PIO" and used to close the investigation. Derive it from
                                 * what was ACTUALLY transferred. */
                                { UInt32 ms = el / 1000UL, kb = (n * gRateTried) / 2UL;
                                  UInt32 kbps = ms ? (kb * 1000UL) / ms : 0;
                                  if (n > (UInt32)bestCap) { bestCap = (int)n; bestLat = lats[li];
                                                             bestFifo = fifos[fi]; bestKbps = kbps; } }
                            }
                            { Str255 L; L[0]=0; PApp(L,"    fifo=0x"); PAppHex(L, fifos[fi]);
                              PApp(L,"  latency="); PAppN(L,(long)lats[li]);
                              PApp(L,"  max working cap="); PAppN(L,(long)maxOk); DWriteRaw(L); }
                          }
                        }
                        /* ★★★★★ v145 -- NEVER PRINT AN INITIALISATION VALUE AS A RESULT. v144 printed
                         * "max working cap=1" and "BEST: cap=1 latency=16" when NOTHING had passed:
                         * maxOk starts at 1 and bestLat at 16, and the ladder began at cap=24 which
                         * failed immediately, so neither was ever assigned. Those lines read exactly like
                         * findings. If nothing passed, say so. */
                        if (bestCap <= 1) {
                            D1S("  *** NOTHING PASSED CLEANLY -- no cap achieved a zero-failure rate at");
                            D1S("      latency 128. The values below are initialisers, not measurements,");
                            D1S("      so there is no best config to report. DMA stays off. ***");
                        } else
                        { Str255 L; L[0]=0;
                          PApp(L,"  *** BEST: cap="); PAppN(L,(long)bestCap);
                          PApp(L," latency="); PAppN(L,(long)bestLat);
                          PApp(L," fifo=0x"); PAppHex(L, bestFifo);
                          if (bestKbps) { PApp(L,"  "); PAppN(L,(long)bestKbps); PApp(L," KB/s"); }
                          PApp(L," ***"); DWriteRaw(L); }
                    }
                    }   /* end: only when a failing LBA was located */
                    if (aborted) D1S("  *** 40 s ABORT -- partial result above; config restored ***");
                }
                if (got) DisposePtr(got);
                if (ref) DisposePtr(ref);
                /* restore on EVERY exit path, including abort -- never leave the card on a long
                 * PCI latency, which starves the shared bus and the boot disk */
                gSilFifoCfg = 0x0202UL;
                (void)sil_pci_set_latency(16);
                gSilUsePio = 1; gPioNoFallback = 0; gDmaBroken = 0; gSil.dmaShorts = 0;
                gSilMaxSect = kSilDmaChunk;   /* v151: restore the VALIDATED cap */
                (void)sil_port_linkup(&gSil, p); sil_program_port_cfg(&gSil, p);
                D1S("  (shipping dataflow config + PIO path restored)");
            }
#endif /* SIL_DMA_TUNE */

#if SIL_DMA_SHIP
            /* ---- v147: the shipping candidate, fallback ARMED. Reads only; writes stay PIO. ---- */
            {
                extern UInt32 gSilFifoCfg;
                extern int gSilTestForceDmaReads;
                /* ★★★★★ v148 -- 96, NOT 128, AND THIS IS WHY v147 MEASURED NOTHING. The gate contains
                 *     || nblocks > kSilDmaMaxReq
                 * with kSilDmaMaxReq = 96, so every 128-block (64 KB) request exceeded it and took the
                 * PIO branch. v147 reported ok=32/32, fallbacks=32, mismatch=0 and 2058 KB/s in BOTH
                 * regimes -- against a printed PIO baseline of 2053 KB/s, with wedgeResets=0 and
                 * dmaShorts=0. DMA never ran once. The trap is documented at the gate in my own words
                 * ("if a DMA experiment comes back unexpectedly clean, verify dmaShorts or wedgeResets
                 * moved first") and I walked into it anyway.
                 * 96 blocks = 48 KB is the gate's own limit and a realistic request size; at cap=24 that
                 * is 4 chunks, which v146 proved works. Requests above 96 legitimately take PIO in
                 * shipping -- that is what the gate is for -- so measuring at 96 measures the real
                 * DMA path. */
                const UInt32 kReq = 96UL;              /* 48 KB = kSilDmaMaxReq, the gate's own limit */
                /* ★ v147: 32, not 64. Hand-computed pathological path (every chunk falling back) was
                 * 768 chunks x ~40 ms COMRESET + 8 MB by PIO = ~35 s against a 35 s abort -- too tight
                 * to call bounded. 32 halves it to ~17 s with comfortable headroom, and 2 MB per regime
                 * is still ample for timing: ~111 ms at 18 MB/s, ~1 s at PIO speed. */
                /* * v149: 85 x 48 KB = ~4 MB per regime. v148's 32 requests took ~21 ms in the
                 * mapped regime, and a 21 ms sample cannot tell 18 MB/s from 71 MB/s -- exactly the
                 * spread it reported. 4 MB gives ~222 ms at 18 MB/s and ~2.2 s at PIO speed. Worst
                 * case (every chunk needing a COMRESET) is 680 chunks x ~40 ms = 27 s, but v148 saw
                 * only 3 wedges for 120 fallbacks, so realistically ~5 s. 35 s abort covers it. */
                const UInt32 kBatch = 64UL;            /* 64 x 48 KB = 3 MB per regime */
                const UInt32 kAbortUs = 35000000UL;
                UInt32 cap = gSil.port[p].nSectors;
                UInt32 tStart = sil_usec_now();
                UInt32 regions[2]; int nr = 0, ri, aborted = 0;
                Ptr ref = NewPtrSysClear(kReq * 512UL);
                Ptr got = NewPtrSysClear(kReq * 512UL);
                D1S("--- v147 SHIPPING CANDIDATE: DMA reads, cap 24, latency 128, FALLBACK ARMED ---");
                if (!ref || !got) D1S("  (alloc failed -- skipped)");
                else if (cap < 1000000UL) D1S("  (capacity implausible -- skipped)");
                else {
                    regions[nr++] = 4460608UL;         /* MAPPED: v134 measured 400/400 here */
                    regions[nr++] = cap / 2UL;         /* UNMAPPED: the ~3% regime */
                    gSilFifoCfg = 0x0202UL;
                    (void)sil_pci_set_latency(128);
                    sil_program_port_cfg(&gSil, p);
                    for (ri = 0; ri < nr && !aborted; ri++) {
                        UInt32 base = regions[ri], i, k;
                        UInt32 fb0, w0, s0, t0, el, good = 0, bad = 0, mism = 0, fbUsed;
                        if (base + (kBatch * kReq) > cap) { D1S("  (region past end -- skipped)"); continue; }
                        /* PIO reference for the FIRST request of the batch, taken BEFORE any DMA */
                        gSilTestForceDmaReads = 0; gSilUsePio = 1; gPioNoFallback = 0;
                        (void)disk_rw(p, base, kReq, (UInt8 *)ref, 0);
                        /* now the shipping configuration: DMA primary, fallback ARMED */
                        gSilUsePio = 0; gPioNoFallback = 0; gDmaBroken = 0;
                        gSilMaxSect = 24UL; gSilTestForceDmaReads = 1;
                        fb0 = gSil.pioFallbacks;
                        w0 = gSil.wedgeResets; s0 = gSil.dmaShorts;
                        t0 = sil_usec_now();
                        for (k = 0; k < kBatch; k++) {
                            if ((UInt32)(sil_usec_now() - tStart) > kAbortUs) { aborted = 1; break; }
                            if (!disk_rw(p, base + (k * kReq), kReq, (UInt8 *)got, 0)) bad++;
                            else {
                                good++;
                                /* * v149: sample the oracle ACROSS the batch. v148 verified exactly ONE request of 32
                                 * and reported "mismatch=0" -- a claim about 3% of the data. Every 16th request is
                                 * re-read by PIO, the trusted transport, and byte-compared. */
                                if ((k & 15UL) == 0UL) {
                                    gSilTestForceDmaReads = 0; gSilUsePio = 1;
                                    if (disk_rw(p, base + (k * kReq), kReq, (UInt8 *)ref, 0)) {
                                        for (i = 0; i < kReq * 512UL; i++)
                                            if (((UInt8 *)got)[i] != ((UInt8 *)ref)[i]) { mism++; break; }
                                    }
                                    gSilUsePio = 0; gSilTestForceDmaReads = 1;
                                }
                            }
                        }
                        el = (UInt32)(sil_usec_now() - t0);
                        fbUsed = gSil.pioFallbacks - fb0;
                        gSilTestForceDmaReads = 0;     /* clear before ANY logging */
                        {   Str255 L; UInt32 ms = el / 1000UL;
                            UInt32 kb = (good * kReq) / 2UL;
                            L[0]=0;
                            PApp(L, (ri == 0) ? "  MAPPED   lba " : "  UNMAPPED lba ");
                            PAppN(L,(long)base);
                            PApp(L,"  ok="); PAppN(L,(long)good);
                            PApp(L,"/"); PAppN(L,(long)kBatch);
                            PApp(L,"  hard-fail="); PAppN(L,(long)bad);
                            PApp(L,"  fallbacks="); PAppN(L,(long)fbUsed);
                            PApp(L,"  mismatch="); PAppN(L,(long)mism);
                            if (ms) { PApp(L,"  "); PAppN(L,(long)((kb * 1000UL) / ms));
                                      PApp(L," KB/s"); }
                            DWriteRaw(L);
                            /* ★★★★★ v148 -- MAKE THE INSTRUMENT SAY WHEN IT MEASURED NOTHING. v147
                             * reported ok=32/32, mismatch=0 and 2058 KB/s in both regimes and looked
                             * like a pass -- but fallbacks=32 of 32 requests, and wedgeResets and
                             * dmaShorts were both 0, so DMA never ran: every request exceeded the gate
                             * and took PIO. The evidence was all present and I still misread it.
                             * If EVERY request fell back, this regime measured PIO. Say so, loudly,
                             * instead of leaving it to be inferred from a throughput number that
                             * happens to match the baseline. */
                            /* ★★★★★ v149 -- THE v148 WARNING WAS A FALSE ALARM, AND IT WAS A UNITS BUG. It compared
                             * fbUsed (counted per CHUNK) with good (counted per REQUEST) and printed "EVERY REQUEST FELL
                             * BACK (120/32) -- DMA NEVER RAN" for a regime where DMA very much did run: it was attempted,
                             * truncated on most chunks, and fell back correctly. Wrong units, wrong conclusion, stated
                             * with confidence.
                             * ⇒ Compare chunks with chunks, and separate the two cases, which mean opposite things:
                             *   NEVER ATTEMPTED  every chunk fell back AND neither wedgeResets nor dmaShorts moved. The
                             *     gate rejected the request, the regime measured PIO, and the KB/s is worthless. That was
                             *     v148 at kReq=128.
                             *   ATTEMPTED, FELL BACK  every chunk fell back but the counters DID move. DMA ran, truncated,
                             *     and the fallback returned correct data. The mechanism working, and the number is real. */
                            {   UInt32 chunksTot = good * ((kReq + 23UL) / 24UL);
                                UInt32 dw = gSil.wedgeResets - w0, ds = gSil.dmaShorts - s0;
                                L[0]=0;
                                PApp(L,"      chunks="); PAppN(L,(long)chunksTot);
                                PApp(L,"  fellback="); PAppN(L,(long)fbUsed);
                                PApp(L,"  wedges+"); PAppN(L,(long)dw);
                                PApp(L,"  shorts+"); PAppN(L,(long)ds);
                                if (chunksTot && fbUsed >= chunksTot && dw == 0UL && ds == 0UL)
                                    PApp(L,"   !! DMA NEVER ATTEMPTED (gate rejected it) -- this regime measured PIO"
                                           " and the KB/s above is meaningless");
                                else if (chunksTot && fbUsed >= chunksTot)
                                    PApp(L,"   (every chunk truncated and fell back -- DMA ran, data correct)");
                                else if (fbUsed == 0UL)
                                    PApp(L,"   (pure DMA, no fallback needed)");
                                DWriteRaw(L); } }
                    }
                    D1S("  PIO baseline for comparison: ~2053 KB/s (v126, measured over 24 MB)");
                    D1S("  VERDICT RULE: hard-fail must be 0 and mismatch must be 0 in BOTH regimes.");
                    D1S("    Fallbacks are EXPECTED in the unmapped regime -- that is the mechanism");
                    D1S("    working, not a defect. What matters is that no read is ever WRONG and none");
                    D1S("    ever fails outright.");
                    if (aborted) D1S("  *** 35 s ABORT -- partial result above ***");
                }
                if (got) DisposePtr(got);
                if (ref) DisposePtr(ref);
                gSilTestForceDmaReads = 0;
                gSilFifoCfg = 0x0202UL;
                (void)sil_pci_set_latency(16);
                gSilUsePio = 1; gPioNoFallback = 0; gDmaBroken = 0; gSil.dmaShorts = 0;
                gSilMaxSect = kSilDmaChunk;   /* v151: restore the VALIDATED cap */
                (void)sil_port_linkup(&gSil, p); sil_program_port_cfg(&gSil, p);
                D1S("  (override cleared; shipping PIO path restored before the mount)");
            }
#endif /* SIL_DMA_SHIP */

#if SIL_DMA_PRD32
            /* ---- v156: THE 31-BIT PRD LENGTH, PROVEN OR BURIED IN ONE RUN. -------------------
             * Linux sata_sil.c (read directly, not summarized, 2026-08-19) writes the FULL 32-bit
             * byte count into the PRD length dword -- "Large Block Transfer ... chunks up to 2GB",
             * SIL_DMA_BOUNDARY 0x7fffffff. Our builder masks & 0xFFFF per generic SFF-8038i, so
             * v128's 128-block request wrote length ZERO and "the 64 KB PRD wall" was our encoding.
             * THE QUESTION: does a single 128-block (64 KB) DMA command complete, byte-correct,
             * with the 31-bit encoding -- at the validated latency 128?
             * THE DISCRIMINATOR: the CONTROL phase runs the OLD encoding first and must FAIL
             * (reproducing v128 in this build); then the SAME request with gSilPrd32=1 must pass
             * 20/20 per region with a full-buffer PIO byte-compare every 4th read. Control passing
             * voids the run; PRD32 failing with a failed control = the wall is real (FIFO/bus-hold)
             * and the chunk-chain plan stands.
             * BOUNDS (hand-counted): control 2 regions x 2 attempts x ~3.05 s worst = 12.2 s;
             * PRD32 2 x 20 with a 3-consecutive-fail early-out = 18.3 s worst; oracles ~0.4 s;
             * total ~31 s inside a 40 s hard abort. Config restored on EVERY exit, abort included. */
            {
                extern int gSilPrd32;
                const UInt32 kReq = 128UL;             /* 64 KB: the exact v128 failure size */
                const UInt32 kAbortUs = 40000000UL;
                UInt32 cap2 = gSil.port[p].nSectors;
                UInt32 tStart = sil_usec_now();
                UInt32 regions[2]; int nr = 0, ri; int aborted = 0, ctrlOk = 0;
                Ptr ref = NewPtrSysClear(kReq * 512UL);
                Ptr got = NewPtrSysClear(kReq * 512UL);
                D1S("--- v156 PRD32: single 128-blk DMA command, 31-bit PRD length (per sata_sil.c) ---");
                if (!ref || !got) D1S("  (alloc failed -- skipped)");
                else if (cap2 < 1000000UL) D1S("  (capacity implausible -- skipped)");
                else {
                    regions[nr++] = 4460608UL;         /* MAPPED   (v134: 400/400 clean here) */
                    regions[nr++] = cap2 / 2UL;        /* UNMAPPED (the ~3% truncation regime) */
                    (void)sil_pci_set_latency(kSilDmaLatency);   /* self-contained: the validated 128 */
                    gSilFifoCfg = 0x0202UL; sil_program_port_cfg(&gSil, p);
                    gSilMaxSect = 128UL;               /* let the request be ONE command, no chunking */
                    gSilUsePio = 0; gPioNoFallback = 1; gDmaBroken = 0;   /* DMA means DMA */
                    /* ---- phase A: CONTROL, the old 16-bit encoding. EXPECTED TO FAIL. ---- */
                    gSilPrd32 = 0;
                    for (ri = 0; ri < nr && !aborted; ri++) {
                        UInt32 k, okN = 0;
                        if (regions[ri] + 20UL * kReq > cap2) { D1S("  (region past end -- skipped)"); continue; }
                        for (k = 0; k < 2UL; k++) {
                            if ((UInt32)(sil_usec_now() - tStart) > kAbortUs) { aborted = 1; break; }
                            if (disk_rw(p, regions[ri] + k * kReq, kReq, (UInt8 *)got, 0)) okN++;
                        }
                        ctrlOk += (int)okN;
                        { Str255 L; L[0]=0; PApp(L,"  CONTROL(16-bit len) ");
                          PApp(L, ri ? "UNMAPPED" : "MAPPED  "); PApp(L," ok=");
                          PAppN(L,(long)okN); PApp(L,"/2  (0 expected -- v128's mechanism)");
                          DWriteRaw(L); }
                    }
                    /* the control leaves the engine wedged by design -- clean up before phase B */
                    gDmaBroken = 0; gSil.dmaShorts = 0;
                    if (!gSilIntLevel) { (void)sil_port_linkup(&gSil, p); sil_program_port_cfg(&gSil, p); }
                    /* ---- phase B: the 31-bit encoding. THE EXPERIMENT. ---- */
                    gSilPrd32 = 1;
                    for (ri = 0; ri < nr && !aborted; ri++) {
                        UInt32 base = regions[ri], k, okN = 0, badN = 0, mism = 0, consec = 0;
                        if (base + 20UL * kReq > cap2) continue;   /* same bound as phase A */
                        UInt32 w0 = gSil.wedgeResets, s0 = gSil.dmaShorts;
                        UInt32 t0 = sil_usec_now(), el;
                        for (k = 0; k < 20UL; k++) {
                            if ((UInt32)(sil_usec_now() - tStart) > kAbortUs) { aborted = 1; break; }
                            if (!disk_rw(p, base + k * kReq, kReq, (UInt8 *)got, 0)) {
                                badN++;
                                if (++consec >= 3) { D1S("  (3 consecutive failures -- early out)"); break; }
                                continue;
                            }
                            consec = 0; okN++;
                            if ((k & 3UL) == 0UL) {    /* every 4th: full-buffer PIO byte-compare */
                                UInt32 i2; int prdSave = gSilPrd32;
                                gSilPrd32 = 0; gSilUsePio = 1; gPioNoFallback = 0;
                                if (disk_rw(p, base + k * kReq, kReq, (UInt8 *)ref, 0)) {
                                    for (i2 = 0; i2 < kReq * 512UL; i2++)
                                        if (((UInt8 *)got)[i2] != ((UInt8 *)ref)[i2]) { mism++; break; }
                                }
                                gSilUsePio = 0; gPioNoFallback = 1; gSilPrd32 = prdSave;
                            }
                        }
                        el = (UInt32)(sil_usec_now() - t0);
                        { Str255 L; UInt32 ms = el / 1000UL; L[0]=0;
                          PApp(L,"  PRD32   "); PApp(L, ri ? "UNMAPPED" : "MAPPED  ");
                          PApp(L," ok="); PAppN(L,(long)okN); PApp(L,"/20  fail="); PAppN(L,(long)badN);
                          PApp(L,"  mismatch="); PAppN(L,(long)mism);
                          PApp(L,"  wedges+"); PAppN(L,(long)(gSil.wedgeResets - w0));
                          PApp(L,"  shorts+"); PAppN(L,(long)(gSil.dmaShorts - s0));
                          if (ms && okN) { PApp(L,"  "); PAppN(L,(long)((okN * 64UL * 1000UL) / ms));
                                           PApp(L," KB/s"); }
                          DWriteRaw(L); }
                    }
                    { Str255 L; L[0]=0; PApp(L,"  VERDICT RULE: control must FAIL 0/4");
                      PApp(L, ctrlOk ? " -- !! CONTROL PASSED, RUN VOID (v128 not reproduced)"
                                     : " (it did -- mechanism reproduced)");
                      DWriteRaw(L); }
                    D1S("    then PRD32 ok=20/20 mismatch=0 both regions = the 64 KB wall was our encoding;");
                    D1S("    PRD32 failing too = the wall is real (FIFO/bus-hold) -- chunk-chain plan stands.");
                    if (aborted) D1S("  *** 40 s ABORT -- partial result above; config restored ***");
                }
                if (got) DisposePtr(got);
                if (ref) DisposePtr(ref);
                /* restore the v155 SHIPPING posture on every exit -- and note this restore is to the
                 * CURRENT constants, not a frozen idea of them: the SIL_DMA_SHIP block's stale
                 * "restore to PIO" is exactly how v154 shipped a dead config. */
                gSilPrd32 = 0;
                gSilUsePio = 0; gPioNoFallback = 0; gDmaBroken = 0;
                gSil.dmaShorts = 0; gSil.wedgeResets = 0; gSil.pioFallbacks = 0;
                gSilMaxSect = kSilDmaChunk;
                (void)sil_pci_set_latency(kSilDmaLatency);
                if (!gSilIntLevel) { (void)sil_port_linkup(&gSil, p); }
                sil_program_port_cfg(&gSil, p);
                D1S("  (v155 shipping config restored: DMA<=128 task-level, cap 24, latency 128, PRD 16-bit)");
            }
#endif /* SIL_DMA_PRD32 */

#if SIL_DMA_CURVE
            /* ---- v157: THE SINGLE-COMMAND SIZE CURVE, BOTH REGIMES, 31-BIT PRD. ---------------
             * v156 split the world in two: the 31-bit encoding is PROVEN (mapped 20/20 byte-clean at
             * 64 KB) and the FIFO/bus-hold wall is REAL (unmapped 0/20 at 64 KB, vs ~3% at 24-sector
             * chunks). Two numbers decide the shipping shape and neither exists yet:
             *   1. the LARGEST ALWAYS-CLEAN single command in the UNMAPPED regime -- the knee between
             *      24 blocks (~3%) and 128 (100%). Shipping past the knee turns DFA-style unmapped
             *      workloads into fail-then-fallback grinders (the v131/v132 class).
             *   2. the MAPPED throughput curve vs command size -- v156 measured ONE 128-blk command
             *      at 6.9 MB/s while v149's 4x24 chunk trains hit 22 MB/s. If chunk trains beat big
             *      single commands on this silicon, the chunk plan stays primary and PRD32 merely
             *      removed a false ceiling. Measure, don't theorize.
             * SHAPE: sizes {24,48,96,128} x {mapped, unmapped}, n=10 per cell, 3-consecutive-fail
             * early-out, full-buffer PIO byte-compare every 4th ok read. 24 is the anchor cell tying
             * this run to v149's validated config. gSilPrd32=1 throughout (for 24-blk requests the
             * two encodings write identical dwords, so the anchor is still comparable).
             * BOUNDS (hand-counted, worst path): a failing unmapped cell = 3 fails x ~3.05 s = 9.2 s;
             * if unmapped 48/96/128 ALL fail out = 27.6 s; unmapped-24 ~4 s; four mapped cells ~1 s;
             * oracles ~1 s. Worst ~34 s inside a 45 s hard abort. v155 posture restored on EVERY exit. */
            {
                extern int gSilPrd32;
                static const UInt32 kSizes[4] = { 24UL, 48UL, 96UL, 128UL };
                const UInt32 kAbortUs = 45000000UL;
                UInt32 cap3 = gSil.port[p].nSectors;
                UInt32 tStart = sil_usec_now();
                UInt32 regions[2]; int nr = 0, ri, si; int aborted = 0;
                Ptr ref = NewPtrSysClear(128UL * 512UL);
                Ptr got = NewPtrSysClear(128UL * 512UL);
                D1S("--- v157 CURVE: single-command size ladder x both regimes, 31-bit PRD ---");
                if (!ref || !got) D1S("  (alloc failed -- skipped)");
                else if (cap3 < 1000000UL) D1S("  (capacity implausible -- skipped)");
                else {
                    regions[nr++] = 4460608UL;         /* MAPPED   (v134/v149 anchor)            */
                    regions[nr++] = cap3 / 2UL;        /* UNMAPPED (the truncation regime)       */
                    (void)sil_pci_set_latency(kSilDmaLatency);
                    gSilFifoCfg = 0x0202UL; sil_program_port_cfg(&gSil, p);
                    gSilUsePio = 0; gPioNoFallback = 1; gDmaBroken = 0;   /* DMA means DMA */
                    gSilPrd32 = 1;
                    for (si = 0; si < 4 && !aborted; si++) {
                        for (ri = 0; ri < nr && !aborted; ri++) {
                            UInt32 sz = kSizes[si], base = regions[ri];
                            UInt32 k, okN = 0, badN = 0, mism = 0, consec = 0;
                            UInt32 w0 = gSil.wedgeResets, s0 = gSil.dmaShorts;
                            UInt32 t0 = sil_usec_now(), el;
                            if (base + 10UL * sz > cap3) continue;
                            gSilMaxSect = sz;          /* one command per request, exactly sz    */
                            for (k = 0; k < 10UL; k++) {
                                if ((UInt32)(sil_usec_now() - tStart) > kAbortUs) { aborted = 1; break; }
                                if (!disk_rw(p, base + k * sz, sz, (UInt8 *)got, 0)) {
                                    badN++;
                                    if (++consec >= 3) break;   /* the cell's answer is NO */
                                    continue;
                                }
                                consec = 0; okN++;
                                if ((k & 3UL) == 0UL) {
                                    UInt32 i2; int prdSave = gSilPrd32;
                                    gSilPrd32 = 0; gSilUsePio = 1; gPioNoFallback = 0;
                                    if (disk_rw(p, base + k * sz, sz, (UInt8 *)ref, 0)) {
                                        for (i2 = 0; i2 < sz * 512UL; i2++)
                                            if (((UInt8 *)got)[i2] != ((UInt8 *)ref)[i2]) { mism++; break; }
                                    }
                                    gSilUsePio = 0; gPioNoFallback = 1; gSilPrd32 = prdSave;
                                }
                            }
                            el = (UInt32)(sil_usec_now() - t0);
                            { Str255 L; UInt32 ms = el / 1000UL; L[0]=0;
                              PApp(L,"  sz="); PAppN(L,(long)sz);
                              PApp(L, ri ? " UNMAPPED" : " MAPPED  ");
                              PApp(L," ok="); PAppN(L,(long)okN); PApp(L,"/10  fail="); PAppN(L,(long)badN);
                              PApp(L,"  mismatch="); PAppN(L,(long)mism);
                              PApp(L,"  wedges+"); PAppN(L,(long)(gSil.wedgeResets - w0));
                              PApp(L,"  shorts+"); PAppN(L,(long)(gSil.dmaShorts - s0));
                              if (ms && okN) { PApp(L,"  ");
                                  PAppN(L,(long)((okN * sz * 500UL) / ms));   /* blk*0.5KB*1000/ms */
                                  PApp(L," KB/s"); }
                              DWriteRaw(L); }
                            /* a failing cell leaves the engine wedged -- clean up before the next */
                            if (badN) { gDmaBroken = 0; gSil.dmaShorts = 0;
                                        if (!gSilIntLevel) { (void)sil_port_linkup(&gSil, p); }
                                        sil_program_port_cfg(&gSil, p); }
                        }
                    }
                    D1S("  READ IT AS: the largest UNMAPPED size with ok=10/10 = the shipping single-");
                    D1S("    command ceiling; the MAPPED KB/s column vs v149's 22 MB/s chunk trains");
                    D1S("    decides whether big commands or chunk trains carry bulk reads.");
                    if (aborted) D1S("  *** 45 s ABORT -- partial result above; config restored ***");
                }
                if (got) DisposePtr(got);
                if (ref) DisposePtr(ref);
                /* restore the v155 SHIPPING posture on every exit (current constants, per the v154
                 * stale-restore lesson) */
                gSilPrd32 = 0;
                gSilUsePio = 0; gPioNoFallback = 0; gDmaBroken = 0;
                gSil.dmaShorts = 0; gSil.wedgeResets = 0; gSil.pioFallbacks = 0;
                gSilMaxSect = kSilDmaChunk;
                (void)sil_pci_set_latency(kSilDmaLatency);
                if (!gSilIntLevel) { (void)sil_port_linkup(&gSil, p); }
                sil_program_port_cfg(&gSil, p);
                D1S("  (curve done; v155 shipping config restored -- cap 24, latency 128, PRD 16-bit)");
            }
#endif /* SIL_DMA_CURVE */

#if SIL_DMA_THRU
            /* ---- v158: HONEST THROUGHPUT -- THE ORACLE LEAVES THE TIMED WINDOW. -----------------
             * v157's cells put the PIO byte-compare INSIDE the timing: three ~1.9 MB/s oracle reads
             * per 10-read cell dominated every elapsed time, so every KB/s this project has printed
             * from v149/v156/v157 was mostly ORACLE, not DMA. (sz=24 mapped: 20 ms elapsed, ~19 ms of
             * it oracle PIO -- the ten DMA commands took ~1 ms.) Time the mechanism, not the oracle.
             * WHAT THIS MEASURES (all fallback-ARMED = production shape, task level, 31-bit PRD):
             *   M1  32 x 128-blk requests, maxSect=128 -> single 64 KB commands   (4 MB mapped)
             *   M2  32 x 128-blk requests, maxSect=24  -> 6-chunk trains          (4 MB mapped)
             *   M3  32 x  96-blk requests, maxSect=96  -> single 48 KB commands   (3 MB mapped)
             *   U   6  x 128-blk requests, maxSect=128, UNMAPPED -> the per-event COST of the
             *       fallback in production shape (mean + worst el, fallbacks counted)
             * Oracle: AFTER each M phase, OUTSIDE timing, re-read first+last request PIO + memcmp.
             * DECIDES: single commands vs chunk trains for bulk mapped reads, and whether the
             * unmapped fallback cost is livable (vs plain PIO ~34 ms per 64 KB).
             * BOUNDS (hand-counted): clean M phases ~0.2-1 s each; all-fallback M worst ~6.4 s each;
             * U worst 6 x 3.05 s = 18.3 s; realistic total ~5-15 s, pathological capped by a 35 s
             * hard abort checked in every request loop. v155 posture restored on EVERY exit. */
            {
                extern int gSilPrd32;
                const UInt32 kAbortUs = 35000000UL;
                UInt32 cap4 = gSil.port[p].nSectors;
                UInt32 tStart = sil_usec_now();
                int aborted = 0, ph;
                Ptr ref = NewPtrSysClear(128UL * 512UL);
                Ptr got = NewPtrSysClear(128UL * 512UL);
                D1S("--- v158 THRU: DMA-only timing, oracle outside the window, fallback armed ---");
                if (!ref || !got) D1S("  (alloc failed -- skipped)");
                else if (cap4 < 1000000UL) D1S("  (capacity implausible -- skipped)");
                else {
                    /* phase table: {request blocks, maxSect, request count, unmapped?} */
                    static const struct { UInt32 req, cap, n, unm; const char *tag; } PH[4] = {
                        { 128UL, 128UL, 32UL, 0, "M1 single-64KB " },
                        { 128UL,  24UL, 32UL, 0, "M2 chunk-train " },
                        {  96UL,  96UL, 32UL, 0, "M3 single-48KB " },
                        { 128UL, 128UL,  6UL, 1, "U  unmapped-cost" } };
                    (void)sil_pci_set_latency(kSilDmaLatency);
                    gSilFifoCfg = 0x0202UL; sil_program_port_cfg(&gSil, p);
                    gSilUsePio = 0; gPioNoFallback = 0; gDmaBroken = 0;   /* PRODUCTION SHAPE */
                    gSilPrd32 = 1;
                    for (ph = 0; ph < 4 && !aborted; ph++) {
                        UInt32 base = PH[ph].unm ? (cap4 / 2UL) : 4460608UL;
                        UInt32 k, okN = 0, badN = 0, mism = 0;
                        UInt32 fb0 = gSil.pioFallbacks, w0 = gSil.wedgeResets, s0 = gSil.dmaShorts;
                        UInt32 sumUs = 0, maxUs = 0;
                        if (base + PH[ph].n * PH[ph].req > cap4) continue;
                        gSilMaxSect = PH[ph].cap;
                        for (k = 0; k < PH[ph].n; k++) {
                            UInt32 t0, el1;
                            if ((UInt32)(sil_usec_now() - tStart) > kAbortUs) { aborted = 1; break; }
                            t0 = sil_usec_now();
                            if (disk_rw(p, base + k * PH[ph].req, PH[ph].req, (UInt8 *)got, 0)) okN++;
                            else badN++;
                            el1 = (UInt32)(sil_usec_now() - t0);
                            sumUs += el1; if (el1 > maxUs) maxUs = el1;
                        }
                        /* oracle AFTER the clock stops: first and last request, PIO, full compare */
                        if (okN && !PH[ph].unm) {
                            UInt32 lasts[2]; int oi;
                            lasts[0] = base; lasts[1] = base + (PH[ph].n - 1UL) * PH[ph].req;
                            for (oi = 0; oi < 2; oi++) {
                                UInt32 i3; int prdSave = gSilPrd32;
                                gSilPrd32 = 0; gSilUsePio = 1;
                                if (disk_rw(p, lasts[oi], PH[ph].req, (UInt8 *)ref, 0)) {
                                    /* got holds only the LAST request's data; compare that one */
                                    if (oi == 1) {
                                        for (i3 = 0; i3 < PH[ph].req * 512UL; i3++)
                                            if (((UInt8 *)got)[i3] != ((UInt8 *)ref)[i3]) { mism++; break; }
                                    }
                                }
                                gSilUsePio = 0; gSilPrd32 = prdSave;
                            }
                        }
                        { Str255 L; UInt32 ms = sumUs / 1000UL;
                          UInt32 kb = (okN + badN) ? ((okN + badN) * PH[ph].req) / 2UL : 0;
                          L[0]=0; PApp(L,"  "); PApp(L, PH[ph].tag);
                          PApp(L," ok="); PAppN(L,(long)okN); PApp(L,"/"); PAppN(L,(long)PH[ph].n);
                          PApp(L,"  fb+"); PAppN(L,(long)(gSil.pioFallbacks - fb0));
                          PApp(L,"  wedge+"); PAppN(L,(long)(gSil.wedgeResets - w0));
                          PApp(L,"  short+"); PAppN(L,(long)(gSil.dmaShorts - s0));
                          PApp(L,"  mism="); PAppN(L,(long)mism);
                          if (ms) { PApp(L,"  "); PAppN(L,(long)((kb * 1000UL) / ms)); PApp(L," KB/s"); }
                          PApp(L,"  worst-op="); PAppN(L,(long)(maxUs / 1000UL)); PApp(L," ms");
                          DWriteRaw(L); }
                        /* clean slate between phases so one phase's latches never shape the next */
                        gDmaBroken = 0; gSil.dmaShorts = 0;
                        if (badN && !gSilIntLevel) { (void)sil_port_linkup(&gSil, p); }
                        sil_program_port_cfg(&gSil, p);
                    }
                    D1S("  READ IT AS: M1 vs M2 KB/s picks single commands or chunk trains for bulk;");
                    D1S("    U's KB/s + worst-op is the production price of an unmapped stretch");
                    D1S("    (plain PIO serves 64 KB in ~34 ms -- U must not be far above that).");
                    if (aborted) D1S("  *** 35 s ABORT -- partial result above; config restored ***");
                }
                if (got) DisposePtr(got);
                if (ref) DisposePtr(ref);
                gSilPrd32 = 0;
                gSilUsePio = 0; gPioNoFallback = 0; gDmaBroken = 0;
                gSil.dmaShorts = 0; gSil.wedgeResets = 0; gSil.pioFallbacks = 0;
                gSilMaxSect = kSilDmaChunk;
                (void)sil_pci_set_latency(kSilDmaLatency);
                if (!gSilIntLevel) { (void)sil_port_linkup(&gSil, p); }
                sil_program_port_cfg(&gSil, p);
                D1S("  (thru done; v155 shipping posture back -- cap 24, latency 128, PRD 16-bit)");
            }
#endif /* SIL_DMA_THRU */

#if SIL_DMA_L2R
            /* ---- v159: drive the level-2 recovery harness (proc + rationale above scan_and_add).
             * PHASE 1: forced shorts at level 2 -- recovery must complete THERE (recovAtLvl2 +3).
             * PHASE 2: the latch time-bound -- phase 1's third short latches gDmaBroken; after a
             * 2.2 s task-level spin one mapped read must go DMA again (witness: pioFallbacks does
             * NOT move; a still-latched read would take PIO-primary and increment it).
             * BOUNDS: DT ops are spin-bounded (linkup 250 ms + ready 500 ms + PIO ~34 ms per short,
             * ~1 s worst per op x3); the task-level wait times out at 15 s; phase 2 adds 2.2 s + one
             * op. Worst ~18 s, typical ~6 s. v155 posture restored on every exit. */
            {
                extern int gSilPrd32;
                extern UInt32 gRecovAtLvl2;
                const UInt32 kAbortUs = 15000000UL;
                UInt32 cap5 = gSil.port[p].nSectors;
                UInt32 base = cap5 / 2UL;
                D1S("--- v159 L2R: forced shorts at DEFERRED level; recovery must run at level 2 ---");
                gL2RbufP = NewPtrSysClear(128UL * 512UL);
                if (!gL2RbufP) D1S("  (alloc failed -- skipped)");
                else if (cap5 < 1000000UL) D1S("  (capacity implausible -- skipped)");
                else {
                    UInt32 w0 = gSil.wedgeResets, s0 = gSil.dmaShorts;
                    UInt32 r0 = gRecovAtLvl2,     f0 = gSil.pioFallbacks;
                    (void)sil_pci_set_latency(kSilDmaLatency);
                    gSilFifoCfg = 0x0202UL; sil_program_port_cfg(&gSil, p);
                    gSilUsePio = 0; gPioNoFallback = 0; gDmaBroken = 0;
                    gSilPrd32 = 1; gSilMaxSect = 128UL; gL2Rport = p;
                    if (gL2RUPP == 0) gL2RUPP = NewDeferredTaskUPP(sil_l2r_proc);  /* task level: legal */
                    gL2Rdone = 0; gL2Rok = 0; gL2Rfails = 0; gL2RsumUs = 0; gL2RmaxUs = 0;
                    gL2RDT.qLink = 0; gL2RDT.qType = dtQType; gL2RDT.dtFlags = 0;
                    gL2RDT.dtAddr = gL2RUPP; gL2RDT.dtParam = (long)base; gL2RDT.dtReserved = 0;
                    gLogQuiet = 1;              /* the DT must not reach FSWrite (iron rule) */
                    if (DTInstall(&gL2RDT) != noErr) {
                        gLogQuiet = 0;
                        D1S("  !! DTInstall failed -- harness skipped");
                    } else {
                        UInt32 t0 = sil_usec_now();
                        while (!gL2Rdone && (UInt32)(sil_usec_now() - t0) <= kAbortUs)
                            ;                   /* interrupts stay on; the next VBL drains the DT */
                        gLogQuiet = 0;          /* back at task level: logging legal again */
                        { Str255 L; L[0]=0;
                          PApp(L,"  PHASE 1 (level 2): ");
                          if (!gL2Rdone) PApp(L,"!! DT NEVER FINISHED (15 s) -- ");
                          PApp(L,"ok="); PAppN(L,(long)gL2Rok); PApp(L,"/3  fail=");
                          PAppN(L,(long)gL2Rfails);
                          PApp(L,"  wedge+"); PAppN(L,(long)(gSil.wedgeResets - w0));
                          PApp(L,"  short+"); PAppN(L,(long)(gSil.dmaShorts - s0));
                          PApp(L,"  fb+"); PAppN(L,(long)(gSil.pioFallbacks - f0));
                          PApp(L,"  recovAtLvl2+"); PAppN(L,(long)(gRecovAtLvl2 - r0));
                          PApp(L,"  worst-op="); PAppN(L,(long)(gL2RmaxUs / 1000UL)); PApp(L," ms");
                          DWriteRaw(L); }
                        { Str255 L; L[0]=0;
                          PApp(L, (gL2Rok == 3UL && (gRecovAtLvl2 - r0) >= 1UL)
                                    ? "  PHASE 1 VERDICT: recovery COMPLETED at level 2; ops served by fallback"
                                    : "  PHASE 1 VERDICT: !! NOT PROVEN -- do not enable deferred DMA");
                          DWriteRaw(L); }
                        /* ---- PHASE 2: the latch must self-clear and the next read must go DMA. */
                        { UInt32 fbBefore; int wasBroken = gDmaBroken; Str255 L;
                          sil_spin_ms(2200);
                          fbBefore = gSil.pioFallbacks;
                          (void)disk_rw(p, 4460608UL, 128UL, (UInt8 *)gL2RbufP, 0);
                          L[0]=0; PApp(L,"  PHASE 2 (latch probe): latched-after-phase1=");
                          PAppN(L,(long)wasBroken);
                          PApp(L,"  probe went "); PApp(L, (gSil.pioFallbacks == fbBefore)
                                                              ? "DMA (fb unchanged)" : "!! PIO (still latched)");
                          PApp(L,"  broken-now="); PAppN(L,(long)gDmaBroken);
                          DWriteRaw(L); }
                    }
                }
                if (gL2RbufP) { DisposePtr(gL2RbufP); gL2RbufP = 0; }
                gSilPrd32 = 0;
                gSilUsePio = 0; gPioNoFallback = 0; gDmaBroken = 0; gDmaShortsRun = 0;
                gSil.dmaShorts = 0; gSil.wedgeResets = 0; gSil.pioFallbacks = 0;
                gSilMaxSect = kSilDmaChunk;
                (void)sil_pci_set_latency(kSilDmaLatency);
                if (!gSilIntLevel) { (void)sil_port_linkup(&gSil, p); }
                sil_program_port_cfg(&gSil, p);
                D1S("  (l2r done; v155 shipping posture back -- cap 24, latency 128, PRD 16-bit)");
            }
#endif /* SIL_DMA_L2R */

#if SIL_DMA_STREAM
            /* ---- v163: THE SUSTAINED-STREAM SHORT RATE, AND WHAT A SHORT ACTUALLY COSTS. --------
             * v162's copy-only census (the first one NOT polluted by QuickBench traffic) priced the
             * real bottleneck: on a 547 MB Finder copy, 3,117 of ~44,300 chunks SHORTED -- a 7%
             * per-chunk rate, 105x the 0.067% I computed from the v161 MIXED census -- and each short
             * pays ~30 ms of frozen-remain confirmation plus an ~86 ms COMRESET. 3,117 x ~116 ms is
             * ~360 s of that copy. QuickBench reported 69 MB/s the same boot because its access
             * pattern never streams 41 back-to-back chunks across freshly-written extents.
             * ⇒ TWO THINGS ARE UNMEASURED AND BOTH ARE ON THE CRITICAL PATH:
             * PHASE A -- THE FIFO THRESHOLD UNDER SUSTAINED STREAMING. v142 swept FIFO/latency with
             *   ISOLATED reads at mapped addresses; the overrun regime is SUSTAINED sequential
             *   delivery, which that sweep never entered. Our threshold is 0x0202 -- Linux's
             *   (cacheline/8)+1 for the 8-byte line we program -- so the chip requests the PCI bus in
             *   small bursts, and on a contended 33 MHz bus each grant costs arbitration, so small
             *   bursts can fall behind the SATA fill and overrun. A HIGHER threshold bursts larger.
             *   If some threshold drives the short rate toward zero, that is the whole fix.
             * PHASE B -- IS THE COMRESET AFTER A SHORT NEEDED AT ALL? A short has IRQ ASSERTED: the
             *   device COMPLETED its command; only our engine was left owed data. The v82 comment
             *   justifying the reset says "the device is stalled mid-command" -- that describes a
             *   TIMEOUT (no IRQ), not this. If the device is usable without it, a short costs ~1 ms
             *   instead of ~86. ⚠ ORACLE-GATED: a desynced link would corrupt data SILENTLY (the v129
             *   scar), so every no-reset PIO read is byte-compared against a post-COMRESET read of the
             *   same chunk. One mismatch and the reset stays.
             * BOUNDS (hand-counted): Phase A = 4 configs, each capped at 200 chunks OR 40 shorts;
             * worst config 40 x ~116 ms = 4.6 s => 18.4 s. Phase B = at most 40 attempts, stopping at
             * 20 shorts, each ~86 ms reset + 2 PIO chunks + compare ~= 2.5 s. Worst ~25 s inside a
             * 50 s hard abort checked in every loop. Read-only; v162 posture restored on every exit. */
            {
                extern int gSilPrd32;
                extern UInt32 gSilFifoCfg;
                static const UInt32 kFifos[4] = { 0x0202UL, 0x0303UL, 0x0505UL, 0x0909UL };
                const UInt32 kAbortUs = 50000000UL;
                const UInt32 kChunk = 24UL;          /* the production chunk -- change ONE variable */
                UInt32 cap6 = gSil.port[p].nSectors;
                UInt32 tStart = sil_usec_now();
                UInt32 base = cap6 / 2UL;            /* the regime that shorts */
                int fi, aborted = 0;
                Ptr bufA = NewPtrSysClear(kChunk * 512UL);
                Ptr bufB = NewPtrSysClear(kChunk * 512UL);
                D1S("--- v163 STREAM: sustained-stream short rate vs FIFO, + the no-reset oracle ---");
                if (!bufA || !bufB) D1S("  (alloc failed -- skipped)");
                else if (cap6 < 1000000UL || base + 200UL * kChunk > cap6) D1S("  (capacity -- skipped)");
                else {
                    (void)sil_pci_set_latency(kSilDmaLatency);
                    gSilPrd32 = 1; gSilMaxSect = kChunk;
                    gSilUsePio = 0; gPioNoFallback = 1; gDmaBroken = 0;   /* DMA means DMA */
                    /* ---- PHASE A: short rate per FIFO threshold, streaming back-to-back ---- */
                    for (fi = 0; fi < 4 && !aborted; fi++) {
                        UInt32 k = 0, ok = 0, sh = 0, shorts0 = gSil.dmaShorts, t0, el, ms;
                        gSilFifoCfg = kFifos[fi];
                        sil_program_port_cfg(&gSil, p);
                        gDmaBroken = 0;
                        t0 = sil_usec_now();
                        for (k = 0; k < 200UL; k++) {
                            if ((UInt32)(sil_usec_now() - tStart) > kAbortUs) { aborted = 1; break; }
                            if (disk_rw(p, base + k * kChunk, kChunk, (UInt8 *)bufA, 0)) ok++;
                            sh = gSil.dmaShorts - shorts0;
                            if (sh >= 40UL) { k++; break; }   /* this config's answer is already "bad" */
                        }
                        el = (UInt32)(sil_usec_now() - t0); ms = el / 1000UL;
                        { Str255 L; UInt32 done = k ? k : 1UL; L[0]=0;
                          PApp(L,"  FIFO=0x"); PAppHex(L, kFifos[fi]);
                          PApp(L,"  chunks="); PAppN(L,(long)done);
                          PApp(L,"  ok="); PAppN(L,(long)ok);
                          PApp(L,"  shorts="); PAppN(L,(long)sh);
                          PApp(L,"  rate="); PAppN(L,(long)((sh * 100UL) / done)); PApp(L,"%");
                          if (ms) { PApp(L,"  "); PAppN(L,(long)((done * kChunk * 500UL) / ms));
                                    PApp(L," KB/s"); }
                          DWriteRaw(L); }
                        gSil.dmaShorts = shorts0;      /* per-config accounting */
                        gDmaBroken = 0; gDmaShortsRun = 0;
                        if (!gSilIntLevel) (void)sil_port_linkup(&gSil, p);
                        sil_program_port_cfg(&gSil, p);
                    }
                    /* ---- PHASE B IS DELETED. THE v163 CRASH ANSWERED IT: NO. -----------------
                     * v163 ran this as a no-reset oracle and took a PowerPC access exception at
                     * sil_r8 reading the ATA STATUS register (R3=0xF2000440 = the port-0 taskfile
                     * I/O base, R4=7 = STATUS), from tf_wait inside a PIO read inside disk_rw --
                     * the v60/v93 APERTURE-GATING crash class. tf_blocked() cannot see that state:
                     * it checks BMDMA ACTIVE, and this project already knew the taskfile aperture is
                     * gated SEPARATELY ("at mount everything is healthy EXCEPT the taskfile
                     * aperture", v60). So the COMRESET after a short is not removable overhead --
                     * IT IS WHAT RE-OPENS THE TASKFILE APERTURE. ~86 ms per short is a floor for
                     * this recovery, and the only way to win is to stop needing it (Phase A) or to
                     * find a CHEAPER reset that also re-opens the aperture (an ATA soft reset via
                     * the device-control register, which is what libata tries before a hard reset --
                     * the next lever if Phase A comes back empty).
                     * ⚠ gSilShortNoReset is removed with it: a knob proven to fault the machine has
                     * no business remaining in the tree, even defaulted off. The shortWithIrq /
                     * timeoutNoIrq counters STAY -- they are free telemetry and they are what let a
                     * future run tell the two failure modes apart without provoking either. */
                    if (aborted) D1S("  *** 50 s ABORT -- partial result above; config restored ***");
                }
              streamDone:
                if (bufA) DisposePtr(bufA);
                if (bufB) DisposePtr(bufB);
                gSilPrd32 = 0;
                gSilFifoCfg = 0x0202UL;
                gSilUsePio = 0; gPioNoFallback = 0; gDmaBroken = 0; gDmaShortsRun = 0;
                gSil.dmaShorts = 0; gSil.wedgeResets = 0; gSil.pioFallbacks = 0;
                gSilMaxSect = kSilDmaChunk;
                (void)sil_pci_set_latency(kSilDmaLatency);
                if (!gSilIntLevel) { (void)sil_port_linkup(&gSil, p); }
                sil_program_port_cfg(&gSil, p);
                D1S("  (stream done; v162 posture back -- cap 24, latency 128, FIFO 0x0202)");
            }
#endif /* SIL_DMA_STREAM */

#if SIL_DMA_POLL
            /* ---- v169: DOES OUR OWN POLLING CAUSE THE TRUNCATION? --------------------------------
             * v168 declared the ceiling physical. The user rejected that, correctly, and the objection
             * that broke it is ours: OUR USB2 EHCI DRIVER sustains 25-35 MB/s of bus-master DMA on
             * this SAME 33 MHz bus. So the bus is not the wall. The difference is that EHCI is
             * descriptor/interrupt-driven and NEVER POLLS A LIVE TRANSFER, while our completion loop
             * reads BMDMA status as fast as the CPU can issue MMIO -- ~1.05 us each, measured by this
             * project, each one a PCI transaction competing with the very DMA it is watching. A 12 KB
             * chunk at 40 MB/s is ~307 us, so we fire ~293 competing reads INTO it.
             * ⇒ HYPOTHESIS: the FIFO overrun v167 proved real (mean 4,977 of 12,288 bytes lost) is
             * partly SELF-INFLICTED bus starvation. Throttling the poll should cut the short rate.
             * ⚠ MEASURED IN THE MAPPED REGION, NOT cap/2 -- the rule v166 taught: cap/2 saturates at
             * 42% and cannot show an improvement, while mapped sits near production's 7% and has room
             * to FALL. Measuring a fix where the metric cannot move is how v166 shipped a regression.
             * Cell 1 (gap=0) is the control and must reproduce roughly the production rate.
             * BOUNDS: 4 cells x 400 chunks, each early-outing at 40 shorts. Worst cell = 40 x ~40 ms
             * = 1.6 s; a clean cell is far faster. ~7 s total inside a 45 s abort checked in every
             * loop. Read-only, always resets -- the v162/v168 data path. */
            {
                extern int gSilPrd32;
                extern UInt32 gSilPollGapUs, gSilFifoCfg;
                static const UInt32 kGaps[4] = { 0UL, 10UL, 50UL, 200UL };
                const UInt32 kAbortUs = 45000000UL;
                const UInt32 kChunk = 24UL;
                UInt32 cap8 = gSil.port[p].nSectors;
                UInt32 tStart = sil_usec_now();
                UInt32 base = 4460608UL;      /* MAPPED: production-like, ~7% -- room to improve */
                UInt32 savedGap = gSilPollGapUs;
                int gi, aborted = 0;
                Ptr buf = NewPtrSysClear(kChunk * 512UL);
                D1S("--- v169 POLL: does our own MMIO polling starve the DMA? (mapped region) ---");
                if (!buf) D1S("  (alloc failed -- skipped)");
                else if (cap8 < 1000000UL || base + 400UL * kChunk > cap8) D1S("  (capacity -- skipped)");
                else {
                    (void)sil_pci_set_latency(kSilDmaLatency);
                    gSilFifoCfg = 0x0202UL; gSilPrd32 = 1; gSilMaxSect = kChunk;
                    gSilUsePio = 0; gPioNoFallback = 1; gDmaBroken = 0;   /* DMA means DMA */
                    for (gi = 0; gi < 4 && !aborted; gi++) {
                        UInt32 k = 0, ok = 0, sh = 0, s0 = gSil.dmaShorts, t0, el, ms;
                        gSilPollGapUs = kGaps[gi];
                        sil_program_port_cfg(&gSil, p);
                        gDmaBroken = 0; gDmaShortsRun = 0;
                        t0 = sil_usec_now();
                        for (k = 0; k < 400UL; k++) {
                            if ((UInt32)(sil_usec_now() - tStart) > kAbortUs) { aborted = 1; break; }
                            if (disk_rw(p, base + k * kChunk, kChunk, (UInt8 *)buf, 0)) ok++;
                            sh = gSil.dmaShorts - s0;
                            if (sh >= 40UL) { k++; break; }
                        }
                        el = (UInt32)(sil_usec_now() - t0); ms = el / 1000UL;
                        { Str255 L; UInt32 done = k ? k : 1UL; L[0]=0;
                          PApp(L,"  poll-gap="); PAppN(L,(long)kGaps[gi]); PApp(L," us");
                          PApp(L,"  chunks="); PAppN(L,(long)done);
                          PApp(L,"  ok="); PAppN(L,(long)ok);
                          PApp(L,"  shorts="); PAppN(L,(long)sh);
                          PApp(L,"  rate="); PAppN(L,(long)((sh * 100UL) / done)); PApp(L,"%");
                          if (ms) { PApp(L,"  "); PAppN(L,(long)((done * kChunk * 500UL) / ms));
                                    PApp(L," KB/s"); }
                          DWriteRaw(L); }
                        gSil.dmaShorts = s0;
                        gDmaBroken = 0; gDmaShortsRun = 0;
                        if (!gSilIntLevel) (void)sil_port_linkup(&gSil, p);
                        sil_program_port_cfg(&gSil, p);
                    }
                    D1S("  READ IT AS: gap=0 is the control. If the RATE FALLS and KB/s RISES as the");
                    D1S("    gap grows, our own polling was starving the DMA engine -- self-inflicted,");
                    D1S("    and the fix is either this throttle or true interrupt completion.");
                    D1S("    If the rate is FLAT across all four gaps, polling is exonerated and the");
                    D1S("    truncation is genuinely the card/bus -- then v168's verdict stands.");
                    if (aborted) D1S("  *** 45 s ABORT -- partial result above; config restored ***");
                }
                if (buf) DisposePtr(buf);
                gSilPollGapUs = savedGap;     /* the SHIPPING gap */
                gSilPrd32 = 0;
                gSilFifoCfg = 0x0202UL;
                gSilUsePio = 0; gPioNoFallback = 0; gDmaBroken = 0; gDmaShortsRun = 0;
                gSil.dmaShorts = 0; gSil.wedgeResets = 0; gSil.pioFallbacks = 0;
                gSilMaxSect = kSilDmaChunk;
                (void)sil_pci_set_latency(kSilDmaLatency);
                if (!gSilIntLevel) { (void)sil_port_linkup(&gSil, p); }
                sil_program_port_cfg(&gSil, p);
                D1S("  (poll sweep done; shipping posture back -- cap 24, latency 128, gap live)");
            }
#endif /* SIL_DMA_POLL */

/* v166's SIL_DMA_CONF sweep is RETIRED: it answered its question (ms/short falls with the window:
 * 40/20/13/11 at 30/10/3/1 ms) but the answer was USELESS because it measured the rate in a
 * SATURATED region. Production then tripled its short rate at 3 ms. The lesson is recorded at
 * gSilShortConfirmUs in sil3512_ata.c; the block is gone so it cannot mislead a future run. */

#if SIL_DMA_MAPTEST
            /* ---- v138: address-vs-mapping, then bisect, then reproducibility ---- */
            {
                const UInt32 kN = 24UL;
                UInt32 cap  = gSil.port[p].nSectors;
                UInt32 pEnd = gDrives[0].partStart + gDrives[0].partCount;
                /* ★★★★★ v139 -- THE BEYOND-PARTITION IDEA WAS WRONG, AND THE GUARD CAUGHT IT.
                 * v138 reported: device cap=234441648, partition ends=234441632. SIXTEEN blocks of
                 * slack, not the ~262k I had inferred from the drive-queue size -- so phase 1 skipped
                 * itself and the address-vs-mapping question went unanswered. The guard did its job;
                 * my premise was simply false.
                 * ⇒ The target is now free space just above the MEASURED boundary (v138 bisect:
                 * 57,493,731 OK / 57,493,744 FAIL). That is ~27.4 GiB into a volume that was freshly
                 * erased and holds almost nothing, so it is free space -- and the original is saved and
                 * restored via the proven PIO path with the restore verified, so even an allocated
                 * block would come back byte-identical.
                 * ⚠ Treat this disk as EXPENDABLE for this run: if the machine dies between the write
                 * and the restore, 24 blocks of (almost certainly free) space are left holding the
                 * pattern. DFA would repair it and the volume has no data worth keeping. */
                UInt32 safe = 57493800UL;              /* just above the v138 boundary, in free space */
                UInt32 known = 117220824UL;           /* failed at op 0 in BOTH v134 and v137 */
                Ptr sv = NewPtrSysClear(kN * 512UL);
                Ptr pt = NewPtrSysClear(kN * 512UL);
                Ptr rd = NewPtrSysClear(kN * 512UL);
                int dmaKnown = 0, dmaBefore = 0, dmaAfter = 0, pioSave = 0, pioWrote = 0, restored = 0;
                int patOk = 0;
                D1S("--- v138 PHASE 1: ADDRESS or MAPPING? (write a failing LBA, then DMA-read it) ---");
                { Str255 L; L[0]=0; PApp(L,"  device cap="); PAppN(L,(long)cap);
                  PApp(L,"  partition ends="); PAppN(L,(long)pEnd);
                  PApp(L,"  safe target="); PAppN(L,(long)safe);
                  PApp(L, (safe + kN < cap) ? "  (inside device: OK)"
                                            : "  (target outside the device -- phase 1 skipped)");
                  DWriteRaw(L); }
                if (!sv || !pt || !rd) D1S("  (alloc failed -- phase 1 skipped)");
                else if (safe + kN >= cap) D1S("  (target outside the device -- phase 1 skipped)");
                else {
                    UInt32 i;
                    /* 1a. continuity: the known-bad LBA must still fail, or this drive changed */
                    gSilUsePio = 0; gPioNoFallback = 1; gDmaBroken = 0; gSilMaxSect = kN;
                    dmaKnown = disk_rw(p, known, kN, (UInt8 *)rd, 0);
                    if (!dmaKnown) { (void)sil_port_linkup(&gSil, p); sil_program_port_cfg(&gSil, p); }
                    /* 1b. baseline at the safe target, by DMA */
                    gSilUsePio = 0; gPioNoFallback = 1; gDmaBroken = 0;
                    dmaBefore = disk_rw(p, safe, kN, (UInt8 *)rd, 0);
                    if (!dmaBefore) { (void)sil_port_linkup(&gSil, p); sil_program_port_cfg(&gSil, p); }
                    /* 1c. save the original via the PROVEN transport */
                    gSilUsePio = 1; gPioNoFallback = 0;
                    pioSave = disk_rw(p, safe, kN, (UInt8 *)sv, 0);
                    /* 1d. write an LBA-STAMPED pattern via PIO (a mis-addressed write is detectable) */
                    if (pioSave) {
                        for (i = 0; i < kN * 512UL; i += 4UL) {
                            UInt32 v = safe ^ (i * 2654435761UL);
                            ((UInt8 *)pt)[i+0] = (UInt8)(v >> 24); ((UInt8 *)pt)[i+1] = (UInt8)(v >> 16);
                            ((UInt8 *)pt)[i+2] = (UInt8)(v >> 8);  ((UInt8 *)pt)[i+3] = (UInt8)v;
                        }
                        gSilUsePio = 1; gPioNoFallback = 0;
                        pioWrote = disk_rw(p, safe, kN, (UInt8 *)pt, 1);
                    }
                    /* 1e. THE QUESTION: DMA-read the now-WRITTEN block at the same failing address */
                    if (pioWrote) {
                        for (i = 0; i < kN * 512UL; i++) ((UInt8 *)rd)[i] = 0;
                        gSilUsePio = 0; gPioNoFallback = 1; gDmaBroken = 0;
                        dmaAfter = disk_rw(p, safe, kN, (UInt8 *)rd, 0);
                        if (!dmaAfter) { (void)sil_port_linkup(&gSil, p); sil_program_port_cfg(&gSil, p); }
                        else {
                            patOk = 1;
                            for (i = 0; i < kN * 512UL; i++)
                                if (((UInt8 *)rd)[i] != ((UInt8 *)pt)[i]) { patOk = 0; break; }
                        }
                    }
                    /* 1f. restore + verify, always, via PIO */
                    if (pioSave) {
                        gSilUsePio = 1; gPioNoFallback = 0;
                        if (disk_rw(p, safe, kN, (UInt8 *)sv, 1)) {
                            for (i = 0; i < kN * 512UL; i++) ((UInt8 *)rd)[i] = 0;
                            if (disk_rw(p, safe, kN, (UInt8 *)rd, 0)) {
                                restored = 1;
                                for (i = 0; i < kN * 512UL; i++)
                                    if (((UInt8 *)rd)[i] != ((UInt8 *)sv)[i]) { restored = 0; break; }
                            }
                        }
                    }
                    { Str255 L; L[0]=0;
                      PApp(L,"  known-bad lba "); PAppN(L,(long)known);
                      PApp(L," DMA="); PApp(L, dmaKnown ? "ok" : "FAIL");
                      PApp(L,"   safe lba DMA before write="); PApp(L, dmaBefore ? "ok" : "FAIL");
                      DWriteRaw(L);
                      L[0]=0;
                      PApp(L,"  PIO save="); PApp(L, pioSave ? "ok" : "FAIL");
                      PApp(L,"  PIO write="); PApp(L, pioWrote ? "ok" : "FAIL");
                      PApp(L,"  DMA read AFTER write="); PApp(L, dmaAfter ? "ok" : "FAIL");
                      PApp(L,"  pattern="); PApp(L, patOk ? "MATCHES" : "no/na");
                      PApp(L,"  restore+verify="); PApp(L, restored ? "ok" : "FAILED");
                      DWriteRaw(L);
                      L[0]=0;
                      if (!pioSave || !pioWrote)
                          PApp(L,"  *** INCONCLUSIVE: the PIO write path did not run -- cannot judge ***");
                      else if (!dmaBefore && dmaAfter && patOk)
                          PApp(L,"  *** VERDICT: MAPPING, NOT ADDRESSING -- DMA works at this very LBA once"
                                 " it has been written. A bisect would only find where the data ends. ***");
                      else if (!dmaBefore && !dmaAfter)
                          PApp(L,"  *** VERDICT: ADDRESSING -- writing the block did not help, so the"
                                 " address itself is the problem. The bisect below is meaningful. ***");
                      else if (dmaBefore)
                          PApp(L,"  *** UNEXPECTED: DMA SUCCEEDED at a high LBA that failed twice before"
                                 " -- the effect is not reproducible; treat all of it as suspect. ***");
                      else
                          PApp(L,"  *** DMA read after write succeeded but the CONTENT was wrong ***");
                      DWriteRaw(L);
                      /* ★ v140: gate this on pioWrote. v139 printed "RESTORE FAILED -- 24 blocks
                       * still hold the test pattern" when the PIO WRITE had never run, so nothing had
                       * been written and nothing needed restoring. A warning that cries wolf about
                       * user data is worse than no warning. */
                      if (!pioWrote)
                          D1S("  (no write was performed, so there is nothing to restore -- disk untouched)");
                      else if (!restored)
                          D1S("  !! RESTORE FAILED and a pattern WAS written -- 24 blocks at the target"
                              " hold it. Free space on an expendable volume; DFA will repair.");
                    }
                }
                if (rd) DisposePtr(rd);
                if (pt) DisposePtr(pt);
                if (sv) DisposePtr(sv);
                gSilUsePio = 1; gPioNoFallback = 0; gDmaBroken = 0; gSil.dmaShorts = 0;
                gSilMaxSect = kSilDmaChunk;   /* v151: restore the VALIDATED cap */
                (void)sil_port_linkup(&gSil, p); sil_program_port_cfg(&gSil, p);
                D1S("  (PIO path restored after phase 1)");
            }
#endif /* SIL_DMA_MAPTEST */

#if SIL_DMA_BISECT
            /* ---- v135: bisect the DMA address boundary + autopsy each failure. READ-ONLY. ---- */
            {
                const UInt32 kN = 24UL;
                UInt32 lo = 4460608UL;        /* v134: 400/400 clean here            */
                UInt32 hi = 58610412UL;       /* v134: failed on op 0 here           */
                Ptr dB = NewPtrSysClear(kN * 512UL);
                int step;
                D1S("--- v135 DMA BOUNDARY BISECT + FAILURE AUTOPSY (read-only) ---");
                if (!dB) D1S("  (alloc failed -- skipped)");
                else {
                  for (step = 0; step < 24 && (hi - lo) > 16UL; step++) {
                    UInt32 mid = lo + ((hi - lo) / 2UL);
                    int ok = 1, k;
                    for (k = 0; k < 4 && ok; k++) {
                        UInt32 t0, el; int dok;
                        gSilUsePio = 0; gPioNoFallback = 1; gDmaBroken = 0; gSilMaxSect = kN;
                        t0 = sil_usec_now();
                        dok = disk_rw(p, mid, kN, (UInt8 *)dB, 0);
                        el = (UInt32)(sil_usec_now() - t0);
                        if (!dok) {
                            extern UInt32 gTfSite;
                            Str255 L; ok = 0;
                            L[0]=0;
                            PApp(L,"    AUTOPSY lba "); PAppN(L,(long)mid);
                            PApp(L,"  tfSite="); PAppN(L,(long)gTfSite);
                            PApp(L,"  elapsed_us="); PAppN(L,(long)el);
                            PApp(L,"  SStatus=0x");
                            PAppHex(L, sil_scr_read(&gSil, p, SIL_SCR_STATUS));
                            PApp(L,"  SError=0x");
                            PAppHex(L, sil_scr_read(&gSil, p, SIL_SCR_ERROR));
                            PApp(L,"  bmSt=0x");
                            PAppHex(L, (unsigned long)sil_r8(gSil.bar5,
                                        kSilPort[p].bmdma + SIL_BMDMA_STATUS));
                            /* ★★★★★ v139 -- HOW MUCH DID THE DRIVE ACTUALLY DELIVER? The driver has
                             * captured this at the failure point since v94 and I never printed it,
                             * which left the single most diagnostic number in the whole investigation
                             * sitting unused in the softc.
                             * The failures are GENUINE short transfers, not impatience: the
                             * frozen-remain detector only runs inside
                             *     if ((st & IRQ) && (st & ACTIVE))
                             * which is the SFF-8038i "device sent fewer bytes than the PRD described"
                             * signature. A merely-slow drive shows ACTIVE with IRQ clear, never enters
                             * that branch, and would run to the 3 s deadline -- elapsed was 55 ms.
                             * ⇒ remain == the full request means the drive delivered NOTHING (the
                             * command was effectively refused). remain < full means it delivered part
                             * and truncated, which is the FIFO/bus-hold story from v96. Those are
                             * different bugs with different fixes, and this one line separates them. */
                            PApp(L,"  bmStAtFail=0x"); PAppHex(L, gSil.lastBmSt);
                            PApp(L,"  dmaAddr=0x");    PAppHex(L, gSil.lastDmaAddr);
                            PApp(L,"  remain=0x");     PAppHex(L, gSil.lastDmaRemain);
                            PApp(L,"  (req="); PAppN(L,(long)(kN * 512UL)); PApp(L," B)");
                            PApp(L,"  shorts="); PAppN(L,(long)gSil.dmaShorts);
                            PApp(L,"  wedges="); PAppN(L,(long)gSil.wedgeResets);
                            DWriteRaw(L);
                            (void)sil_port_linkup(&gSil, p);
                            sil_program_port_cfg(&gSil, p);
                            (void)sil_port_ready(&gSil, p);
                        }
                    }
                    { Str255 L; L[0]=0; PApp(L,"  probe lba "); PAppN(L,(long)mid);
                      PApp(L, ok ? "  -> OK" : "  -> FAIL"); DWriteRaw(L); }
                    if (ok) lo = mid; else hi = mid;
                  }
                  { Str255 L; L[0]=0;
                    PApp(L,"  *** BOUNDARY: highest OK = "); PAppN(L,(long)lo);
                    PApp(L,"   lowest FAIL = "); PAppN(L,(long)hi); PApp(L," ***"); DWriteRaw(L);
                    L[0]=0; PApp(L,"  for reference: 2^23="); PAppN(L,(long)8388608UL);
                    PApp(L,"  2^24="); PAppN(L,(long)16777216UL);
                    PApp(L,"  2^25="); PAppN(L,(long)33554432UL); DWriteRaw(L);
                    D1S("  (a power-of-two boundary implicates our arithmetic; anything else the drive)");
                    D1S("  !! bisection assumed monotonic -- every probe point above is printed so a");
                    D1S("    non-monotonic result is visible rather than hidden by the final answer."); }
                }
                if (dB) DisposePtr(dB);
                gSilUsePio = 1; gPioNoFallback = 0; gDmaBroken = 0; gSil.dmaShorts = 0;
                gSilMaxSect = kSilDmaChunk;   /* v151: restore the VALIDATED cap */
                (void)sil_port_linkup(&gSil, p);
                sil_program_port_cfg(&gSil, p);
                D1S("  (link re-established + shipping PIO path restored before the mount)");
            }
#endif /* SIL_DMA_BISECT */

#if SIL_DMA_RELY
            /* ---- v134: DMA reliability at cap=24, with recovery measured. READ-ONLY. ---- */
            {
                UInt32 cap = gSil.port[p].nSectors;
                const UInt32 kN = 24UL;            /* the v96 FIFO-drain-validated command size */
                const UInt32 kOpsPerRegion = 400UL;
                const UInt32 kMaxFailPerRegion = 12UL;
                const UInt32 kWallAbortUs = 45000000UL;   /* 45 s hard stop */
                UInt32 regions[5]; int nr = 0, ri;
                UInt32 t00 = sil_usec_now();
                Ptr dB = NewPtrSysClear(kN * 512UL);
                Ptr rB = NewPtrSysClear(kN * 512UL);
                UInt32 totOps = 0, totFail = 0, totRecOk = 0, totRecFail = 0, totMismatch = 0;
                D1S("--- v134 DMA RELIABILITY @ cap=24 (sustained, recovery measured, READ-ONLY) ---");
                if (!dB || !rB) D1S("  (alloc failed -- skipped)");
                else if (cap < 100000UL) D1S("  (capacity implausible -- skipped)");
                else {
                    regions[nr++] = 4460608UL;
                    regions[nr++] = cap / 4UL;
                    regions[nr++] = cap / 2UL;
                    regions[nr++] = (cap / 4UL) * 3UL;
                    regions[nr++] = cap - (kOpsPerRegion * kN) - 64UL;
                    for (ri = 0; ri < nr; ri++) {
                        UInt32 base = regions[ri], op;
                        UInt32 fails = 0, recOk = 0, recFail = 0, mism = 0;
                        UInt32 s0 = gSil.dmaShorts, w0 = gSil.wedgeResets;
                        UInt32 tr0 = sil_usec_now(), trEl;
                        UInt32 firstFailLba = 0, firstFailOp = 0;
                        for (op = 0; op < kOpsPerRegion; op++) {
                            UInt32 lb = base + (op * kN);
                            int dok;
                            if (lb + kN > cap) break;
                            if ((UInt32)(sil_usec_now() - t00) > kWallAbortUs) {
                                D1S("  *** WALL-CLOCK ABORT -- stopping the reliability run ***");
                                op = kOpsPerRegion; break;
                            }
                            /* DMA, cap 24, no rescue -- a failure must look like a failure */
                            gSilUsePio = 0; gPioNoFallback = 1; gDmaBroken = 0; gSilMaxSect = kN;
                            dok = disk_rw(p, lb, kN, (UInt8 *)dB, 0);
                            totOps++;
                            if (!dok) {
                                if (!fails) { firstFailLba = lb; firstFailOp = op; }
                                fails++; totFail++;
                                /* ★ EXPLICIT RECOVERY, and we RECORD whether it worked. This is what
                                 * v132 never did, which is why its cascade read as an address limit. */
                                { int lu = sil_port_linkup(&gSil, p);
                                  sil_program_port_cfg(&gSil, p);
                                  if (lu && sil_port_ready(&gSil, p)) { recOk++; totRecOk++; }
                                  else { recFail++; totRecFail++; } }
                                if (fails >= kMaxFailPerRegion) {
                                    D1S("  (region failure cap reached -- moving on)");
                                    break;
                                }
                                continue;
                            }
                            /* content oracle, sampled: every 16th op also read by PIO and compared */
                            if ((op & 15UL) == 0UL) {
                                int pok; UInt32 i;
                                gSilUsePio = 1; gPioNoFallback = 0;
                                pok = disk_rw(p, lb, kN, (UInt8 *)rB, 0);
                                if (pok)
                                    for (i = 0; i < kN * 512UL; i++)
                                        if (((UInt8 *)dB)[i] != ((UInt8 *)rB)[i]) { mism++; totMismatch++; break; }
                            }
                        }
                        trEl = (UInt32)(sil_usec_now() - tr0);
                        { Str255 L; UInt32 ms = trEl / 1000UL;
                          UInt32 kb = (op * kN) / 2UL;
                          L[0]=0; PApp(L,"  region base "); PAppN(L,(long)base);
                          PApp(L,"  ops="); PAppN(L,(long)op);
                          PApp(L,"  fail="); PAppN(L,(long)fails);
                          PApp(L,"  recovered="); PAppN(L,(long)recOk);
                          PApp(L,"/"); PAppN(L,(long)(recOk + recFail));
                          PApp(L,"  mismatch="); PAppN(L,(long)mism);
                          PApp(L,"  shorts+"); PAppN(L,(long)(gSil.dmaShorts - s0));
                          PApp(L,"  wedges+"); PAppN(L,(long)(gSil.wedgeResets - w0));
                          /* v137: WHAT DID THE DEVICE COME BACK AS? Printed, not inferred. 0x51 =
                           * BSY0/DRDY1/ERR1 means the COMRESET left ERR latched, which is exactly the
                           * state that used to make every following entry poll refuse instantly. */
                          { extern UInt32 gLastRecovStatus;
                            PApp(L,"  recovStatus=0x"); PAppHex(L, gLastRecovStatus);
                            PApp(L, (gLastRecovStatus == 0xFFFFUL) ? " (no recovery ran)"
                                  : (gLastRecovStatus & 0x01UL) ? " (ERR STILL SET)" : " (ERR clear)"); }
                          if (ms) { PApp(L,"  "); PAppN(L,(long)((kb * 1000UL) / ms)); PApp(L," KB/s"); }
                          DWriteRaw(L);
                          if (fails) { L[0]=0; PApp(L,"    first failure at lba ");
                                       PAppN(L,(long)firstFailLba); PApp(L," (op ");
                                       PAppN(L,(long)firstFailOp); PApp(L,")"); DWriteRaw(L); } }
                    }
                    { Str255 L; L[0]=0;
                      PApp(L,"  TOTAL ops="); PAppN(L,(long)totOps);
                      PApp(L,"  failures="); PAppN(L,(long)totFail);
                      PApp(L,"  recovered="); PAppN(L,(long)totRecOk);
                      PApp(L,"  unrecovered="); PAppN(L,(long)totRecFail);
                      PApp(L,"  content mismatches="); PAppN(L,(long)totMismatch);
                      DWriteRaw(L);
                      L[0]=0;
                      if (totMismatch)
                          PApp(L,"  *** VERDICT: DMA returns WRONG DATA -- unusable at any rate ***");
                      else if (totFail == 0)
                          PApp(L,"  *** VERDICT: clean across every region -- cap=24 DMA looks RELIABLE ***");
                      else if (totRecFail == 0)
                          PApp(L,"  *** VERDICT: failures occur but EVERY ONE RECOVERED -- viable WITH retry ***");
                      else
                          PApp(L,"  *** VERDICT: failures that do NOT recover -- DMA unusable as it stands ***");
                      DWriteRaw(L); }
                }
                if (rB) DisposePtr(rB);
                if (dB) DisposePtr(dB);
                gSilUsePio = 1; gPioNoFallback = 0; gDmaBroken = 0; gSil.dmaShorts = 0;
                gSilMaxSect = kSilDmaChunk;   /* v151: restore the VALIDATED cap */
                (void)sil_port_linkup(&gSil, p);
                sil_program_port_cfg(&gSil, p);
                D1S("  (link re-established + shipping PIO path restored before the mount)");
            }
#endif /* SIL_DMA_RELY */

#if SIL_HIGH_LBA
            /* ---- v132: the high-LBA ladder. See the header note above. READ-ONLY. ---- */
            {
                UInt32 cap = gSil.port[p].nSectors;
                UInt32 tst[6]; int nt = 0, ti;
                Ptr aB = NewPtrSysClear(8UL * 512UL);
                Ptr bB = NewPtrSysClear(8UL * 512UL);
                D1S("--- v132 HIGH-LBA LADDER (read-only; PIO vs DMA, byte-compared) ---");
                { Str255 L; L[0]=0; PApp(L,"  device capacity = "); PAppN(L,(long)cap);
                  PApp(L," blocks; highest LBA ever proven before this run = 4460608");
                  DWriteRaw(L); }
                if (!aB || !bB) D1S("  (alloc failed -- ladder skipped)");
                else if (cap < 1000UL) D1S("  (capacity implausible -- ladder skipped)");
                else {
                    tst[nt++] = 4460608UL;        /* the last known-good LBA (TEST 2)        */
                    tst[nt++] = cap / 4UL;
                    tst[nt++] = cap / 2UL;
                    tst[nt++] = cap - 1000UL;
                    tst[nt++] = cap - 100UL;
                    tst[nt++] = cap - 8UL;        /* the final 8 sectors of the device       */
                    for (ti = 0; ti < nt; ti++) {
                        UInt32 lb = tst[ti]; UInt32 i; int pok, dok, same = 1;
                        if (lb + 8UL > cap) continue;
                        for (i = 0; i < 8UL * 512UL; i++) { ((UInt8 *)aB)[i] = 0; ((UInt8 *)bB)[i] = 0; }
                        gSilUsePio = 1; gPioNoFallback = 0; gDmaBroken = 0;
                        pok = disk_rw(p, lb, 8UL, (UInt8 *)aB, 0);
                        gSilUsePio = 0; gPioNoFallback = 1; gDmaBroken = 0; gSil.dmaShorts = 0;
                        dok = disk_rw(p, lb, 8UL, (UInt8 *)bB, 0);
                        if (pok && dok)
                            for (i = 0; i < 8UL * 512UL; i++)
                                if (((UInt8 *)aB)[i] != ((UInt8 *)bB)[i]) { same = 0; break; }
                        { Str255 L; L[0]=0;
                          PApp(L,"  lba "); PAppN(L,(long)lb);
                          PApp(L,"  PIO="); PApp(L, pok ? "ok " : "FAIL");
                          PApp(L,"  DMA="); PApp(L, dok ? "ok " : "FAIL");
                          PApp(L,"  compare=");
                          PApp(L, (pok && dok) ? (same ? "IDENTICAL" : "DIFFER") : "n/a");
                          PApp(L,"  wedges="); PAppN(L,(long)gSil.wedgeResets);
                          PApp(L,"  shorts="); PAppN(L,(long)gSil.dmaShorts);
                          DWriteRaw(L); }
                    }
                    D1S("  READ THIS AS: both FAIL high = addressing defect, not DMA. DMA FAIL where");
                    D1S("  PIO ok = transport. Both ok to the last sector = look at odd/unaligned sizes.");
                }
                if (bB) DisposePtr(bB);
                if (aB) DisposePtr(aB);
                gSilUsePio = 0; gPioNoFallback = 0; gDmaBroken = 0; gSil.dmaShorts = 0;
                sil_program_port_cfg(&gSil, p);
                D1S("  (transports restored: DMA reads task-level, PIO writes)");
            }
#endif /* SIL_HIGH_LBA */

#if SIL_DMA_SWEEP
            /* ---- v128: the UDMA single-chunk ceiling sweep. See the header note above. ---- */
            {
                static const UInt32 caps[] = { 8UL,16UL,24UL,32UL,48UL,64UL,96UL,128UL };
                const int nCaps = (int)(sizeof(caps)/sizeof(caps[0]));
                Ptr refB = NewPtrSysClear(65536UL);
                Ptr dmaB = NewPtrSysClear(65536UL);
                UInt32 base = ps + 2048UL;          /* clear of the MDB and of TEST 2's LBAs */
                D1S("--- v128 UDMA SINGLE-CHUNK CEILING SWEEP (oracle: byte-compare vs PIO) ---");
                if (!refB || !dmaB) D1S("  (alloc failed -- sweep skipped)");
                else if (base + 256UL >= gDrives[0].partCount)
                    D1S("  (partition too small -- sweep skipped)");
                else {
                    int ci; UInt32 bestOk = 0, bestKbps = 0;
                    for (ci = 0; ci < nCaps; ci++) {
                        UInt32 n = caps[ci];
                        UInt32 ok = 0, tries = 6, k, t0, el, w0, d0, f0;
                        int same = 1;
                        /* 1. PIO reference for THIS size -- the oracle. Fallback armed, PIO primary. */
                        gSilUsePio = 1; gPioNoFallback = 0; gDmaBroken = 0;
                        if (!disk_rw(p, base, n, (UInt8 *)refB, 0)) {
                            Str255 L; L[0]=0; PApp(L,"  cap="); PAppN(L,(long)n);
                            PApp(L," sect: PIO REFERENCE READ FAILED -- cannot judge DMA at this size");
                            DWriteRaw(L); continue;
                        }
                        /* 2. DMA, single chunk of exactly n sectors, NO rescue. */
                        gSilUsePio = 0; gPioNoFallback = 1; gDmaBroken = 0; gSil.dmaShorts = 0;
                        gSilMaxSect = n;
                        w0 = gSil.wedgeResets; d0 = gSil.dmaShorts; f0 = gSil.pioFallbacks;
                        t0 = sil_usec_now();
                        for (k = 0; k < tries; k++) {
                            UInt32 i;
                            for (i = 0; i < n * 512UL; i++) ((UInt8 *)dmaB)[i] = 0;
                            if (!disk_rw(p, base, n, (UInt8 *)dmaB, 0)) break;
                            for (i = 0; i < n * 512UL; i++)
                                if (((UInt8 *)dmaB)[i] != ((UInt8 *)refB)[i]) { same = 0; break; }
                            ok++;
                        }
                        el = (UInt32)(sil_usec_now() - t0);
                        {   Str255 L; UInt32 kb = (n * tries) / 2UL;
                            UInt32 ms = el / 1000UL;
                            UInt32 kbps = ms ? (kb * 1000UL) / ms : 0;
                            L[0]=0; PApp(L,"  cap="); PAppN(L,(long)n);
                            PApp(L," sect ("); PAppN(L,(long)(n*512UL)); PApp(L," B): ");
                            PAppN(L,(long)ok); PApp(L,"/"); PAppN(L,(long)tries);
                            PApp(L, ok == tries ? " by DMA" : " *** DMA FAILED ***");
                            PApp(L,"  chunk="); PAppN(L,(long)sil_dma_eff_chunk(p, n));
                            PApp(L, sil_dma_eff_chunk(p, n) == n ? " (SINGLE)" : " (MULTI -- not a single-chunk result!)");
                            PApp(L,"  content="); PApp(L, same ? "MATCHES PIO" : "DIFFERS");
                            PApp(L,"  "); PAppN(L,(long)kbps); PApp(L," KB/s");
                            PApp(L,"  wedges+"); PAppN(L,(long)(gSil.wedgeResets - w0));
                            PApp(L,"  shorts+"); PAppN(L,(long)(gSil.dmaShorts - d0));
                            PApp(L,"  fellback+"); PAppN(L,(long)(gSil.pioFallbacks - f0));
                            DWriteRaw(L);
                            if (ok == tries && same && (gSil.pioFallbacks - f0) == 0) {
                                bestOk = n; if (kbps > bestKbps) bestKbps = kbps;
                            }
                        }
                    }
                    { Str255 L; L[0]=0;
                      if (bestOk) {
                          PApp(L,"  *** CEILING: "); PAppN(L,(long)bestOk);
                          PApp(L," sectors ("); PAppN(L,(long)(bestOk*512UL));
                          PApp(L," B) single-chunk DMA, correct, no fallback; best ");
                          PAppN(L,(long)bestKbps); PApp(L," KB/s ***");
                      } else {
                          PApp(L,"  *** NO SIZE PASSED -- single-chunk DMA is broken at every size,");
                          PApp(L," so the wedge is not a multi-chunk problem ***");
                      }
                      DWriteRaw(L);
                      L[0]=0;
                      PApp(L, bestOk >= 128UL
                              ? "  >>> 128 sectors = the whole staging buffer: ordinary requests need NO multi-chunk <<<"
                              : "  (requests larger than the ceiling still need multi-chunk, which v127 proved wedges)");
                      DWriteRaw(L); }
                }
                if (dmaB) DisposePtr(dmaB);
                if (refB) DisposePtr(refB);
                /* ⚠ restore the shipping path, unconditionally, before anything mounts */
                gSilUsePio = 0; gPioNoFallback = 0; gDmaBroken = 0; gSil.dmaShorts = 0;
                gSilMaxSect = kSilDmaChunk;   /* v151: restore the VALIDATED cap */
                sil_program_port_cfg(&gSil, p);
                D1S("  (shipping PIO path + cap 24 restored -- this build only measures)");
            }
#endif /* SIL_DMA_SWEEP */

            /* ★★★★★ v105 -- THE SUSTAINED-READ SOAK, WITH AN ORACLE, UNDER OUR OWN CONTROL.
             * Disk Copy's 521 MB checksum verify crashed once and then did not reproduce -- and the
             * health block shows why it did not: only 23 MB (44,936 blocks) ever went through the
             * driver on the retry, so the workload never ran. Chasing an intermittent fault through a
             * third-party app whose I/O pattern we cannot see, on a machine that costs a reboot per
             * attempt, is the worst possible instrument. So reproduce it ourselves: a long sequential
             * read, in the SAFE scan context, with a CONTENT ORACLE and a throughput number.
             * Two passes over the same region, checksummed and compared. That catches what a
             * single-pass "did it return an error" test cannot: intermittent SILENT corruption, which
             * is exactly what a 521 MB checksum verify would have caught and nothing else here does.
             * At the measured ~1.85 MB/s, 24 MB per pass is ~13 s each -- long enough to be a real
             * soak, short enough not to dominate the run. Failures are logged, never fatal. */
            {
                const UInt32 kSoakMB = 24UL;
                UInt32 blocksTotal = kSoakMB * 2048UL;          /* MB -> 512-byte blocks */
                UInt32 startBlk = ps + 1024UL;
                Ptr sbuf = (SIL_SELFTEST || SIL_DMA_MEASURE) ? NewPtrSysClear(65536UL) : NULL;
                D1S("--- v105 SUSTAINED-READ SOAK (2 passes, checksum compared) ---");
                if (!SIL_SELFTEST && !SIL_DMA_MEASURE)
                    D1S("  (skipped -- shipping build; 24 s of boot stall lived here)");
                else if (!sbuf) D1S("  (alloc failed -- soak skipped)");
                else if (startBlk + blocksTotal >= gDrives[0].partCount)
                    D1S("  (partition too small for the soak -- skipped)");
                else {
                    /* 2 passes normally; 4 in A/B mode = PIO, PIO, DMA, DMA. Two of each so a
                     * one-off timing artefact cannot be mistaken for a mode difference. */
                    const int kPasses = SIL_DMA_MEASURE ? 4 : 2;
                    UInt32 sum[4]; UInt32 pass, t0, el[4], fb[4]; int failed = 0; UInt32 failLba = 0;
                    int failPass = 0;
                    for (pass = 0; pass < (UInt32)kPasses && !failed; pass++) {
                        UInt32 done = 0; UInt32 fb0; sum[pass] = 0;
                        if (SIL_DMA_MEASURE) {
                            /* passes 0,1 = PIO with its normal fallback; 2,3 = DMA with the fallback
                             * DISABLED so a failure is a failure, not a slow rescue. */
                            gSilUsePio     = (pass < 2) ? 1 : 0;
                            gPioNoFallback = (pass < 2) ? 0 : 1;
                            gDmaBroken     = 0;          /* never let pass 2 poison pass 3 */
                            gSil.dmaShorts = 0;
                        }
                        fb0 = gSil.pioFallbacks;
                        t0 = sil_usec_now();
                        while (done < blocksTotal) {
                            UInt32 n = blocksTotal - done; UInt32 i;
                            if (n > 128UL) n = 128UL;
                            if (!disk_rw(p, startBlk + done, n, (UInt8 *)sbuf, 0)) {
                                failed = 1; failLba = startBlk + done; break;
                            }
                            /* cheap rolling checksum: every 64th long, so the CPU cost stays far
                             * below the I/O cost and the number still changes if any block differs */
                            for (i = 0; i < n * 128UL; i += 64UL)
                                sum[pass] += ((UInt32 *)sbuf)[i] + i;
                            done += n;
                        }
                        el[pass] = (UInt32)(sil_usec_now() - t0);
                        fb[pass] = gSil.pioFallbacks - fb0;
                        if (failed) failPass = (int)pass;
                        /* ★ v128 -- REPORT EACH PASS AS IT COMPLETES. v127's reporting was
                         * all-or-nothing: pass 3 failed and the table was never printed, so that run
                         * threw away the PIO baseline and the per-pass fallback counts it had already
                         * collected. A later failure must never destroy earlier evidence. */
                        { Str255 L; UInt32 ms = el[pass] / 1000UL; UInt32 kb = blocksTotal / 2UL;
                          L[0]=0; PApp(L,"  pass "); PAppN(L,(long)(pass+1));
                          if (SIL_DMA_MEASURE) PApp(L, (pass < 2) ? " [PIO]" : " [DMA]");
                          PApp(L, failed ? ": FAILED after " : ": ");
                          PAppN(L,(long)ms); PApp(L," ms");
                          if (!failed) { PApp(L," = ");
                              PAppN(L,(long)(ms ? (kb * 1000UL) / ms : 0)); PApp(L," KB/s"); }
                          PApp(L,"  sum=0x"); PAppHex(L,sum[pass]);
                          PApp(L,"  fallbacks="); PAppN(L,(long)fb[pass]);
                          PApp(L,"  wedges="); PAppN(L,(long)gSil.wedgeResets);
                          DWriteRaw(L); }
                    }
                    /* ⚠ RESTORE THE SHIPPING DATA PATH BEFORE THE MOUNT, unconditionally -- including
                     * after a failure. The File Manager must never meet a mode this run has just
                     * proven broken. */
                    if (SIL_DMA_MEASURE) {
                        gSilUsePio = 1; gPioNoFallback = 0; gDmaBroken = 0; gSil.dmaShorts = 0;
                        sil_program_port_cfg(&gSil, p);
                        D1S("  (shipping PIO path restored for the mount -- this build only measures)");
                    }
                    { Str255 L;
                      if (failed) {
                          L[0]=0; PApp(L,"  *** SOAK FAILED at lba "); PAppN(L,(long)failLba);
                          PApp(L," (pass "); PAppN(L,(long)(failPass+1));
                          if (SIL_DMA_MEASURE) PApp(L, (failPass < 2) ? " [PIO]" : " [DMA] -- DMA CANNOT DO THIS WORKLOAD");
                          PApp(L,") ***"); DWriteRaw(L);
                      } else {
                          UInt32 kb = blocksTotal / 2UL; int q; int allSame = 1;
                          UInt32 kbps[4];
                          for (q = 0; q < kPasses; q++) {
                              UInt32 ms = el[q] / 1000UL;
                              kbps[q] = ms ? (kb * 1000UL) / ms : 0;
                              L[0]=0; PApp(L,"  pass "); PAppN(L,(long)(q+1));
                              if (SIL_DMA_MEASURE) PApp(L, (q < 2) ? " [PIO]" : " [DMA]");
                              PApp(L,": "); PAppN(L,(long)kb); PApp(L," KB in ");
                              PAppN(L,(long)ms); PApp(L," ms = "); PAppN(L,(long)kbps[q]);
                              PApp(L," KB/s  sum=0x"); PAppHex(L,sum[q]);
                              PApp(L,"  pioFallbacks="); PAppN(L,(long)fb[q]);
                              DWriteRaw(L);
                              if (sum[q] != sum[0]) allSame = 0;
                          }
                          L[0]=0;
                          PApp(L, allSame
                                  ? "  *** CONTENT ORACLE PASSED -- every pass read identical bytes ***"
                                  : "  *** MISMATCH -- SILENT CORRUPTION; the differing pass is above ***");
                          DWriteRaw(L);
                          if (SIL_DMA_MEASURE && allSame) {
                              /* The verdict, stated so it cannot be misread. A DMA pass that needed
                               * ANY fallback is not a DMA measurement, and says so. */
                              UInt32 bestPio = kbps[0] > kbps[1] ? kbps[0] : kbps[1];
                              UInt32 bestDma = kbps[2] > kbps[3] ? kbps[2] : kbps[3];
                              L[0]=0; PApp(L,"  VERDICT: PIO "); PAppN(L,(long)bestPio);
                              PApp(L," KB/s vs DMA "); PAppN(L,(long)bestDma); PApp(L," KB/s = ");
                              PAppN(L,(long)(bestPio ? (bestDma * 100UL) / bestPio : 0));
                              PApp(L,"% of PIO"); DWriteRaw(L);
                              L[0]=0;
                              if (fb[2] || fb[3])
                                  PApp(L,"  !! a DMA pass FELL BACK TO PIO -- the DMA number above is not a DMA number");
                              else if (bestDma > bestPio + (bestPio / 5UL))
                                  PApp(L,"  >>> DMA IS FASTER AND CORRECT -- worth making the default <<<");
                              else
                                  PApp(L,"  DMA is correct but NOT meaningfully faster -- keep PIO, look elsewhere");
                              DWriteRaw(L);
                          }
                      }
                    }
                    DisposePtr(sbuf);
                }
            }
        }
    }
    { extern UInt32 gTfSite; Str255 L; L[0]=0;
      PApp(L,"tf beacon site="); PAppN(L,(long)gTfSite);
      PApp(L,"  wedgeResets="); PAppN(L,(long)gSil.wedgeResets);
      PApp(L,"  dmaShorts="); PAppN(L,(long)gSil.dmaShorts);
      PApp(L,"  pioFallbacks="); PAppN(L,(long)gSil.pioFallbacks);
      PApp(L,"  dmaBroken="); PAppN(L,(long)gDmaBroken); DWriteRaw(L); }
    /* v129: how the hybrid gate actually split the traffic. If dmaReqs is ~0 the gate is admitting
     * nothing and the speedup is imaginary; if wedgeResets is nonzero it is admitting too much. */
    { Str255 L; L[0]=0; PApp(L,"v130 hybrid census (SCAN ONLY -- Finder I/O happens later): dmaRd=");
      PAppN(L,(long)gDmaReqs); PApp(L,"  pioRd="); PAppN(L,(long)gPioReqs);
      PApp(L,"  dmaWr="); PAppN(L,(long)gDmaWrites); PApp(L,"  pioWr="); PAppN(L,(long)gPioWrites);
      PApp(L,"  gate=<="); PAppN(L,(long)kSilDmaMaxReq);
      PApp(L,"  cap="); PAppN(L,(long)gSilMaxSect); DWriteRaw(L); }
    { Str255 L; L[0]=0;
      /* ★ v150: print the ACTUAL gate, not a hardcoded "96". The literal said 96 while
       * kSilDmaMaxReq was raised to 128 -- the same self-misdescribing-log problem as the v125b
       * banner and the v141 cap=128 note. A log that states a number must read it from the source
       * of truth. */
      PApp(L,"v150 transports: reads=");
      if (kSilDmaReadProven) { PApp(L,"DMA<="); PAppN(L,(long)kSilDmaMaxReq); PApp(L," blk/PIO above"); }
      else                     PApp(L,"PIO only");
      PApp(L,"  writes=");
      if (kSilDmaWriteProven) { PApp(L,"DMA<="); PAppN(L,(long)kSilDmaMaxReq); PApp(L," blk/PIO above"); }
      else                       PApp(L,"PIO ONLY (DMA writes UNMEASURED)");
      PApp(L, kSilDmaAllowDeferred ? "  DMA at task+deferred (never at hw-interrupt)"
                                   : "  DMA at TASK LEVEL ONLY");
      DWriteRaw(L); }
    /* ★ v130: 'Si3W' -- the census in MEMORY, so it can be read AFTER a Finder copy. v129's census
     * printed at scan end, before any real I/O, so the run that corrupted a volume produced a census
     * describing six scan reads and nothing else. Read it with:  dm 'Si3W'  (dmaRd,pioRd,dmaWr,pioWr,
     * wedgeResets,dmaShorts) or via the probe. A counter that stops before the interesting part is not
     * a counter. */
    { extern UInt32 gCensusBlk[39];
      gCensusBlk[0] = gDmaReqs; gCensusBlk[1] = gPioReqs;
      gCensusBlk[2] = gDmaWrites; gCensusBlk[3] = gPioWrites;
      gCensusBlk[4] = gSil.wedgeResets; gCensusBlk[5] = gSil.dmaShorts;
      gCensusBlk[6] = gPioByLevel; gCensusBlk[7] = gDmaLatchEvents;
      gCensusBlk[8] = gSil.shortRemZero; gCensusBlk[9] = gSil.shortRemNonZero;
      gCensusBlk[10] = gSil.shortRemSum;
      if (NewGestaltValue('Si3W', (long)&gCensusBlk[0]) != noErr)
          (void)SetGestaltValue('Si3W', (long)&gCensusBlk[0]); }
    /* ★ v180: 'Si3F' -- the failure snapshots. Published next to 'Si3W' rather than folded into the
     * health block, so the census's hand-kept SilHealth mirror cannot desynchronise (its own comment
     * warns in capitals that one inserted field silently corrupts every value after it). The magic
     * word sits immediately before the array so a reader can validate before trusting a raw cast. */
    { gFailBlk.magic = SIL_FAILSNAP_MAGIC; gFailBlk.nslots = kSilFailSnaps;
      if (NewGestaltValue('Si3F', (long)&gFailBlk) != noErr)
          (void)SetGestaltValue('Si3F', (long)&gFailBlk); }
    D1Global("global block BASELINE (healthy, scan end):");
    { Str255 L; UInt32 off;   /* v77: SATA block baseline (SControl..SIEN..sfis) */
      for (off = 0x100; off < 0x160; off += 0x10) {
        L[0]=0; PApp(L,"  +"); PAppHex(L,off); PApp(L,": ");
        PAppHex(L, sil_r32(gSil.bar5, off));      PApp(L," ");
        PAppHex(L, sil_r32(gSil.bar5, off+4));    PApp(L," ");
        PAppHex(L, sil_r32(gSil.bar5, off+8));    PApp(L," ");
        PAppHex(L, sil_r32(gSil.bar5, off+12));   DWriteRaw(L); }
      L[0]=0; PApp(L,"reinitCount="); PAppN(L,(long)gSil.reinitCount); DWriteRaw(L);
      L[0]=0; PApp(L,"*** AFTER A CRASH: in MacsBug do  dm ");
      PAppHex(L,(unsigned long)&gPreOp); PApp(L," 100   (the pre-op stash: 'Si3S', seq, glob[24], sata0[24], sata1, cfg) ***");
      DWriteRaw(L); }

    /* v50 diagnostic (crash-free, pre-mount): dump the HFS Master Directory Block (partition block 2)
     * of the first added partition, to confirm it's an HFS/HFS+ volume that reads clean through our
     * bounced path before the built-in mounter runs. 'BD'=HFS, 'H+'=HFS+; drEmbedSigWord@124='H+'
     * indicates an HFS-wrapped HFS+ volume. */
    if (gNDrives > 0) {
        int p = gDrives[0].port; UInt32 ps = gDrives[0].partStart;
        DS("--- HFS MDB (partition block 2) ---");
        if (disk_rw(p, ps + 2, 1, blk, 0)) {
            DHex("MDB@0   ", blk+0,   16);
            DHex("MDB@120 ", blk+120, 16);
        } else DS("  MDB read FAIL");
    }

#if SIL_DRIVER_SELF_MOUNTS
    /* M6.2b: arm the deferred auto-mount NM (fires post-boot at top level, File Manager
     * ready; no app). M6.2a proved AddDrive works at boot but the OS won't mount that early. */
    if (gNDrives > 0) arm_mount_nm(refNum);
#else
    /* v57: the faceless Startup-Items app owns the mount (post-settle, real-process
     * context). The driver only brings up + AddDrive here. */
#endif

    /* v41: keep the mount QUIET — re-entrant FSWrite during PBMountVol hangs the File Manager (v47).
     * All logging above ran at task level (kInitialize), before this. */
    gLogQuiet = 1;

    return noErr;
}

/* ---- kRead / kWrite: partition-offset block I/O ----
 * ONE consolidated log line per op. Every DWrite is an FSWrite+FlushVol, i.e. a
 * File Manager re-entry from inside the File Manager's own mount read — unsafe in
 * principle (v22-v24 survived it, but it's a latent corruptor). v24 logged 6
 * lines per read (~36 re-entries per mount); folding to 1 line cuts that ~6x.
 * Logged AFTER the transfer so the line carries the result and marks the last
 * op that fully completed (a crash inside disk_rw shows as a missing next line). */
static OSStatus disk_io(void *pbv, int isWrite)
{
    ParmBlkPtr pb = (ParmBlkPtr)pbv;
    sil_drive *d = find_drive(pb->ioParam.ioVRefNum);
    UInt32 lba, nblk; int ok, doLog; Str255 L;
    if (d == 0) d = (gNDrives > 0) ? &gDrives[0] : 0;    /* single-drive fallback */
    if (d == 0) { DS("  NO DRIVE"); REJ(SIL_REJ_NODRIVE); return paramErr; }
    /* ★ v71 (USB2 n25): the medium being GONE is not the medium being BAD, and the File Manager
     * tells the two apart purely by our error code. offLinErr (-65, "R/W requested for an off-line
     * drive") => the FM treats the medium as ABSENT and stays quiet; ioErr (-36) is its cue that
     * the disk is DAMAGED, which is what produces the "there may be a problem with the disk" alert
     * on a drive that is merely unplugged. Report absence honestly BEFORE touching any MMIO -- this
     * also keeps a departed device off the taskfile entirely. */
    /* ★ v101: ask SStatus, do not trust the cached flag -- see sil_port_ready(). A latched 0 from a
     * transfer-level COMRESET is what made every v100 file copy fail with -65 while the ring showed
     * 473 consecutive SUCCESSES. */
    if (!gSil.inited || !sil_port_ready(&gSil, d->port)) { DS("  MEDIA ABSENT -> offLinErr");
        REJ(SIL_REJ_ABSENT); return offLinErr; }
    /* ★ v85: RE-ENTRANCY COUNTER. This driver is not re-entrant: if the File Manager ever has two
     * requests in flight, the second would arm a DMA while the first is mid-transfer -- taskfile
     * access during DMA, the exact erratum. gInIo>1 at any point proves it; 1 throughout exonerates
     * concurrency. Memory only, stashed. */
    gInIo++;
    if (gInIo > gInIoMax) gInIoMax = gInIo;
    /* ★★★★★ v104 -- REFUSE RE-ENTRY RATHER THAN INTERLEAVE. If a second request arrives while one is
     * mid-transfer, the two would drive the SAME taskfile on the SAME port at once: one command's
     * register setup landing inside another's DRQ stream. That is data corruption at best and a wedged
     * controller at worst, and it is a plausible cause of the Disk Copy crash -- a 521 MB sustained
     * read is the longest workload this driver has ever seen, and Disk Copy issues asynchronous reads.
     * ioErr asks the File Manager to retry, which is exactly right: the first request will have
     * finished by then. Counted, so the dump says whether this ever actually fires -- if
     * reentryRefused stays 0 across a crashing run, concurrency is EXONERATED and the cause is
     * elsewhere. Either way the driver no longer has an interleaving failure mode. */
    if (gInIo > 1) { gReentryRefused++; REJ(SIL_REJ_REENTRY); gInIo--; return ioErr; }
    /* ★★★★★ v113 -- REFUSE TO RUN BELOW TASK LEVEL. A grey screen with no cursor and NO MacsBug means
     * nothing faulted -- the machine stopped. This driver's tf_wait is a tight poll with a 600 ms
     * budget and no yield: fine at task level, fatal below it, because the cursor is VBL-driven and a
     * blocked machine stops drawing it. Failing one request is survivable; wedging the machine with
     * writes in flight is not.
     * ⚠ Fires ONLY if the condition actually occurs, so if execLevelMax stays 0 this changed nothing
     * and the grey screen is elsewhere -- which is exactly the discriminator this run needs. */
    { UInt32 lvl = sil_exec_level();
      gHealth.execLevel = lvl;
      if (lvl > gHealth.execLevelMax) gHealth.execLevelMax = lvl;
      /* ★★★★★ v114 -- SERVE INTERRUPT-LEVEL REQUESTS, BOUNDED, INSTEAD OF REFUSING THEM.
       * v113 measured execLevelMax = 6 (kHardwareInterruptLevel): the OS really does hand this driver
       * File Manager writes from interrupt context, which is why a folder copy grey-screened and a
       * single large file never did. v113 refused them, which saved the machine but broke folder copies.
       * The same measurement shows refusing is not necessary: the op before it was ONE BLOCK IN 222
       * MICROSECONDS. A small PIO transfer at interrupt level costs nothing; it is the 600 ms TIMEOUT
       * path that wedges the machine. So at interrupt level we shorten the budget to 10 ms (see
       * TF_WAIT_MS in sil3512_ata.c), cap the size, and forbid every recovery path -- because those call
       * sil_port_linkup / sil_remount_recover, which call Delay(), which is TASK LEVEL ONLY and would
       * hang exactly as badly as the spin did. That reachability is a real landmine the static audit
       * CLAUDE.md mandates turned up, and it is closed here.
       * ⚠ This is an INTERIM. The architecturally correct answer is DMA plus interrupt-driven completion
       * via IOCommandIsComplete (already wired in sil3512_driver.c): program the engine, return without
       * completing, let the card's interrupt finish the job. PIO can never be that, because PIO needs
       * the CPU to move every word. So the grey screen has turned DMA from a speed optimisation into a
       * correctness requirement -- the M4/M5 work this driver has deferred since Milestone 3. */
      /* ⚠ The SIZE cap lives further down, immediately after nblk is computed. Putting it here would
       * read nblk BEFORE ITS OWN ASSIGNMENT -- which is precisely the v97 defect that made the pre-op
       * crash stash record uninitialised stack for ten builds. Once is enough. */
      if (gSilInDeferred) {
          /* already running inside the deferred task: serve inline, level 2 budget, no recovery */
          gSilIntLevel = 2UL;
      } else if (lvl != 0) {
          gHealth.nonTaskOps++;
          /* ★★★★★ v115 -- DEFER IT. Asynchronous requests that arrive below task level go to a
           * Deferred Task, which runs after interrupt handling WITH INTERRUPTS ENABLED -- the context
           * a polled PIO transfer actually needs. We return without completing; the task completes via
           * IOCommandIsComplete. ⚠ SYNC requests must NOT be deferred: the caller is blocked waiting
           * for us and deferring would deadlock, so those keep v114's bounded-inline treatment. */
          if ((gSilCurKind & 0x00000002UL) /* kAsynchronousIOCommandKind */
              && sil_defer_request(pbv, isWrite, gSilCurCmdID)) {
              gSilDeferred = 1;
              gInIo--;
              return noErr;          /* completion comes from the deferred task */
          }
          gSilIntLevel = 1UL;        /* sync, or the defer slot was busy: bounded inline */
      } else {
          gSilIntLevel = 0UL;
      } }
    /* ★ v97: compute lba/nblk BEFORE stashing them. They were read one line above their own
     * assignment, so the pre-op stash -- the crash-forensics capture whose whole purpose is to say
     * which operation was in flight -- has been recording UNINITIALISED STACK for ten builds. The
     * compiler warned about it on every single build (-Wmaybe-uninitialized on gOpLba/gOpNblk) and
     * the warning was scrolled past. Any conclusion drawn from a stashed opLba/opNblk is void. */
    lba  = d->partStart + pb_block(pb);          /* v75: wide-aware (see pb_block) */
    nblk = (UInt32)(pb->ioParam.ioReqCount / 512);
    /* ★ v114: the interrupt-level SIZE cap, now that nblk is real. A big PIO transfer at interrupt
     * level would block interrupts for milliseconds per sector; 8 blocks is ~2 ms at the measured
     * 1.9 MB/s, which is affordable. Anything larger is refused and the File Manager can retry it at
     * task level, where the full budget applies. */
    /* ★★★★★ v119 -- THE CAP APPLIES AT TRUE INTERRUPT LEVEL ONLY. This one-character class of bug is
     * what has been failing every folder copy, and the driver named it itself once I finally read it:
     *     *** LAST REJECTION: TOO BIG for interrupt level
     *         code=4  refusals=1  lba=315568 nblk=1024  WRITE
     *         deferred: queued=2 busy-drops=0  intTooBig=1
     * The OS issued a 1024-block (512 KB) write at interrupt level. v115's deferral did its job -- the
     * request WAS handed to the Deferred Task, twice over -- and then this test killed it inside that
     * task, because gSilIntLevel is 2 there and `if (gSilIntLevel && ...)` is true for 2 as well as 1.
     * ⇒ The whole POINT of the deferred task is that it runs with INTERRUPTS ENABLED, so a full-size
     * transfer is exactly what it is for. Capping it there is self-defeating: it refuses the work in the
     * one context that can safely do it, and reports a disk error to the Finder.
     * ⇒ Level 1 (real hardware-interrupt context) still gets the 8-block cap, because there the CPU
     * cost genuinely does block the VBL. Level 2 gets no cap at all.
     * ⚠ Both levels keep the recovery paths blocked -- Delay() is illegal at deferred-task time too --
     * so those guards deliberately stay on truthiness. Only the SIZE cap distinguishes 1 from 2. */
    if (gSilIntLevel == 1 && nblk > kSilIntLevelMaxBlk) {
        gIntTooBig++; REJOP(SIL_REJ_INTTOOBIG); gSilIntLevel = 0; gInIo--; return ioErr;
    }
    gOpLba = lba; gOpNblk = nblk;                         /* v87 */
    gOpChunks = (nblk + 31UL) / 32UL;                     /* v87: 32-block bounce = chunk size */
    preop_stash();   /* v77: crash-proof capture BEFORE any taskfile touch (see SilPreOpStash) */
    /* ★★★★★ v106 -- A REQUEST SMALLER THAN A BLOCK RETURNED "SUCCESS, ZERO BYTES", AND THAT IS ALMOST
     * CERTAINLY THE DISK FIRST AID CRASH.
     * nblk = ioReqCount / 512 TRUNCATES. Ask for 200 bytes and nblk is 0, and this line then reported
     * noErr with ioActCount = 0 -- so the caller was told its read SUCCEEDED while its buffer was never
     * touched. It then parses whatever was already in that buffer as volume metadata.
     * ⇒ THAT MATCHES THE CRASH SCREEN EXACTLY. The MacsBug capture shows BlockMoveData faulting on
     * R3 = 0x77777777 with R28 = 0x00007777 -- a FILL PATTERN being used as a pointer, i.e. an
     * uninitialised buffer parsed as data, which is precisely what a silent zero-byte "success"
     * produces. Disk First Aid was the current app, and it crashed IMMEDIATELY on Verify this time
     * rather than running to completion as it did before.
     * ⇒ It also explains why HFS itself never tripped over this: OS 9's HFS+ code does all of its I/O
     * in whole 512-byte blocks (the ring shows only nblk 1 and 16, never a partial), so the bug is
     * invisible to normal use and only a raw-access tool like DFA reaches it.
     * ⚠ RULE: NEVER report success for a transfer that moved no data. Under-reporting bytes is a
     * survivable error; claiming bytes that were never written is undefined behaviour in the caller.
     * A zero-length request is legitimate and still returns noErr; a NON-zero one never can. */
    if (nblk == 0) {
        pb->ioParam.ioActCount = 0;
        gInIo--; gSilIntLevel = 0;                         /* v159b: op-scoped, see the epilogue note */
        if (pb->ioParam.ioReqCount == 0) return noErr;     /* a genuine no-op */
        gSubBlockReqs++;                                   /* counted in the health block */
        REJOP(SIL_REJ_SUBBLOCK);
        return paramErr;      /* honest refusal beats a lie the caller cannot detect */
    }
    if (isWrite && !gSilWriteEnabled) { DS("kW write-protected"); REJOP(SIL_REJ_WRPROT);
                                        gInIo--; return wPrErr; }
    /* Log EVERY read (few, during mount) but only every 256th write: DIZero does a
     * full-volume zero pass and each DWrite is an FSWrite+FlushVol that would both
     * flood the log and cripple throughput. Failures are always logged. Logging
     * BEFORE the transfer means a crash inside disk_rw shows as a before with no
     * after. */
    doLog = (int)(gWrLogCtr++, 1);   /* v47: log EVERY op (read + write) to localize the freeze */
    if (doLog) {
        L[0]=0;
        PApp(L, isWrite ? "kW> vref=" : "kR> vref="); PAppN(L, (long)pb->ioParam.ioVRefNum);
        PApp(L, " pos="); PAppN(L, pb->ioParam.ioPosOffset);
        PApp(L, " cnt="); PAppN(L, pb->ioParam.ioReqCount);
        PApp(L, " lba="); PAppN(L, (long)lba);
        PApp(L, " n=");   PAppN(L, (long)nblk);
        DWrite(L);
    }
    /* v98: measure every op; log the first few unconditionally. */
    if (gMountT0 == 0) gMountT0 = sil_usec_now();
    { UInt32 opT0 = sil_usec_now();
      /* ★ v106: the aligned, whole-block case is the PROVEN path (48 MB soak, 521 MB copy, every ring
       * row ever recorded) and is left exactly as it was. Only a genuinely unaligned or partial
       * request takes the new route. */
      UInt32 skew = pb_skew(pb), reqBytes = (UInt32)pb->ioParam.ioReqCount;
      if (skew != 0 || (reqBytes & 511UL) != 0) {
          gUnalignedReqs++;
          if (isWrite) REJOP(SIL_REJ_UNALIGNED_W);   /* unaligned writes are refused by design */
          ok = disk_rw_unaligned(d->port, lba, skew, reqBytes,
                                 (UInt8 *)pb->ioParam.ioBuffer, isWrite);
          gIoUsec = (UInt32)(sil_usec_now() - opT0);
          iolog(lba, (short)(700 + gIoStage), IOLOG_DETAIL(nblk, ok,
                pb->ioParam.ioPosMode & kUseWidePositioning, isWrite), gIoUsec);
          pb->ioParam.ioActCount = (ok > 0) ? (long)reqBytes : 0;
          gInIo--; gSilIntLevel = 0;         /* v159b: op-scoped, see the epilogue note */
          if (ok > 0) { gConsecFail = 0; gIoOps++; }
          return (ok > 0) ? noErr : (isWrite ? paramErr : ioErr);
      }
      ok = disk_rw(d->port, lba, nblk, (UInt8 *)pb->ioParam.ioBuffer, isWrite);
      gIoUsec = (UInt32)(sil_usec_now() - opT0); }
    /* ★★★★★ v132 -- LOG EVERY FAILURE, NOT JUST THE FIRST 24 OPERATIONS. The existing trace stops at
     * kSilLogFirstOps, so the read DFA actually fails on -- deep into a verify pass, thousands of ops
     * in -- has been invisible in every run of this investigation. Three builds were reasoned about
     * from a log that structurally could not contain the failure. Bounded at 12 so a failing volume
     * cannot turn this into the 190 ms-per-line boot stall all over again.
     * This prints the PER-REQUEST transport (gPioThisReq), the execution level and the LBA, which is
     * precisely the tuple needed to tell a high-LBA addressing defect from a transport defect. */
    /* ★★★★★ v152 -- LOG THE FIRST PRODUCTION OPERATIONS, TRANSPORT AND LEVEL, PAST gLogQuiet.
     * v151's log contained NO per-op lines at all: the existing trace is gated on
     * gIoOps < kSilLogFirstOps AND suppressed by gLogQuiet after kInitialize, so real Finder I/O has
     * been completely invisible for this entire investigation. I diagnosed a 2 MB/s copy by inference
     * from a scan-end census, which is exactly the "reasoned from a log that could not contain the
     * failure" mistake I made at v132.
     * 8 lines, unconditional, bounded -- enough to see the transport and execution level of real I/O
     * without recreating the 190 ms-per-line boot stall. */
    /* ★★★★★ v153 -- THE v152 PRODUCTION LOGGER IS REMOVED, AND IT WAS A LATENT HANG.
     * It called DWriteRaw from disk_io, which is reachable from the DEFERRED path -- a File Manager
     * call from inside a File Manager call chain. This project has hung a machine three times on
     * exactly that ([[reference_os9_no_filemgr_at_interrupt]]), and the CMakeLists says it plainly:
     * "sil_disk_status/control/read/write are called BY THE FILE MANAGER, so any logging reachable
     * from DoDriverIO is inside an FM call chain, not merely at task level."
     * It never fired only because DWriteRaw begins "if (!gDLog || gLogQuiet) return" and gLogQuiet is
     * set at the end of kInitialize. An existing safety gate caught my mistake; that is luck, not
     * design, and it is also why NO per-operation line has appeared in any log this whole
     * investigation -- I have been diagnosing production I/O from a scan-end census.
     * ⇒ Production behaviour is now recorded in MEMORY (pure writes, hang-safe) and dumped once from
     * sil_disk_shutdown, which runs at close and already calls FSClose, so logging there is legal. */
    if (ok <= 0 && gFailLogged < 12) {
        Str255 M; M[0]=0; gFailLogged++;
        PApp(M,"!! I/O FAILED #"); PAppN(M,(long)gFailLogged);
        PApp(M, isWrite ? "  WRITE" : "  READ");
        PApp(M,"  lba="); PAppN(M,(long)lba);
        PApp(M,"  n="); PAppN(M,(long)nblk);
        PApp(M,"  via "); PApp(M, gPioThisReq ? "PIO" : "DMA");
        PApp(M,"  intLevel="); PAppN(M,(long)gSilIntLevel);
        PApp(M,"  wide="); PAppN(M,(long)(pb->ioParam.ioPosMode & kUseWidePositioning ? 1 : 0));
        PApp(M,"  ret="); PAppN(M,(long)ok);
        PApp(M,"  wedges="); PAppN(M,(long)gSil.wedgeResets);
        PApp(M,"  shorts="); PAppN(M,(long)gSil.dmaShorts);
        DWriteRaw(M);
    }
    if (gIoOps < kSilLogFirstOps) {
        Str255 M; M[0]=0;
        PApp(M, isWrite ? "  FM kW #" : "  FM kR #"); PAppN(M,(long)gIoOps);
        PApp(M," lba="); PAppN(M,(long)lba);
        PApp(M," n=");   PAppN(M,(long)nblk);
        PApp(M," via "); PApp(M, gPioThisReq ? "PIO" : "DMA");   /* v132: the PER-REQUEST transport, not
                                                                  * the global -- with the hybrid gate the
                                                                  * global no longer says what was used */
        PApp(M," ret="); PAppN(M,(long)ok);
        PApp(M," usec="); PAppN(M,(long)gIoUsec);
        if (gIoUsec > 0 && nblk > 0) {
            PApp(M,"  KB/s="); PAppN(M,(long)((nblk * 512UL * 1000UL) / (gIoUsec ? gIoUsec : 1)));
        }
        DWriteRaw(M);
    }
    iolog(lba, (short)(700 + gIoStage),    /* v67: trace outcome/stage of each FM-routed op (hang-safe ring) */
          IOLOG_DETAIL(nblk, ok, pb->ioParam.ioPosMode & kUseWidePositioning, isWrite), gIoUsec);
    pb->ioParam.ioActCount = (ok > 0) ? (long)(nblk * 512UL) : 0;
    if (ok <= 0)      DS(isWrite ? "kW< FAIL" : "kR< FAIL");   /* always log failures */
    else if (doLog)   DHex(isWrite ? "kW< OK " : "kR< OK ", (UInt8 *)pb->ioParam.ioBuffer, 16);
    gInIo--;                               /* v85 */
    /* ★ v159b: the level is OP-SCOPED state -- put it back to 0 on the way out. Before v159 nothing
     * read gSilIntLevel between ops, so a level-1 inline op leaving it stale was harmless. v159's
     * level-aware linkup budget reads it from OUTSIDE ops too (rescan Control, remount_recover), and
     * a stale 1 there would silently cut the link-train budget from 1.7 s to 250 ms. Found by the
     * pre-boot verification pass, not by a wasted boot. (Rejection early-returns can still leave it
     * stale; the only consequence is that same 250 ms budget on the next out-of-op linkup, which
     * covers every link train ever observed -- noted, accepted.) */
    gSilIntLevel = 0;
    /* v104: refresh the health block every op -- memory stores only, safe at any level. */
    gHealth.inIo = (UInt32)gInIo;          gHealth.inIoMax = (UInt32)gInIoMax;
    gHealth.reentryRefused = gReentryRefused;
    gHealth.wedgeResets = gSil.wedgeResets; gHealth.dmaShorts = gSil.dmaShorts;
    gHealth.pioFallbacks = gSil.pioFallbacks; gHealth.tfRefused = gSil.tfRefused;
    gHealth.consecFail = gConsecFail;      gHealth.ioOps = gIoOps;
    gHealth.ioBlocks = gIoBytes;           gHealth.writeEnabled = (UInt32)gSilWriteEnabled;
    gHealth.usePio = (UInt32)gSilUsePio;   gHealth.maxSect = gSilMaxSect;
    gHealth.lastLba = lba;                 gHealth.lastNblk = nblk;
    gHealth.lastWasWrite = (UInt32)(isWrite ? 1 : 0); gHealth.lastUsec = gIoUsec;
    gHealth.subBlockReqs = gSubBlockReqs;  gHealth.unalignedReqs = gUnalignedReqs;
    gHealth.intTooBig = gIntTooBig;
    gHealth.rejReason = gRejReason; gHealth.rejCount = gRejCount; gHealth.rejLba = gRejLba;
    gHealth.rejNblk = gRejNblk;     gHealth.rejWasWrite = gRejWasWrite;
    gHealth.deferQueued = gSilDeferQueued; gHealth.deferBusyDrops = gSilDeferBusyDrops;
    /* ★★★★★ v97 -- THE CIRCUIT BREAKER. PBMountVol has now hung indefinitely twice (v95, v96) and both
     * times the driver log was COMPLETE through the scan -- so the driver was alive and the mount was
     * spinning. The File Manager retries a failing read, and with a slow enough failure path that is
     * indistinguishable from a lockup: unbounded patience inside an FM call IS a hang.
     * ioErr (-36) invites a retry; offLinErr (-65) tells the FM the medium is ABSENT and it stops.
     * So: count CONSECUTIVE failures, and once it is clear we are not recovering, report absence and
     * let PBMountVol return. A failed mount with counters in the log is a diagnosis; a hang is not.
     * ⚠ This deliberately fails OPEN in the sense that matters here -- it never turns a working volume
     * off (any success resets the counter), it only refuses to spin forever on a broken one. */
    /* ★★★★★ v102 -- THE "MOUNT BUDGET" IS DELETED. IT WAS THE -65. It was mine, added in v98, and it
     * is the entire reason file copies failed in v99, v100 and v101.
     * What it actually did: gMountT0 was stamped on the FIRST File-Manager operation EVER and never
     * reset, so `elapsed > 45 s` became true 45 seconds after the volume mounted -- and gBudgetBlown
     * LATCHED FOREVER. From then on every single operation ran to completion successfully and then
     * returned offLinErr anyway, because the check sits AFTER the transfer and after iolog(). That is
     * not a mount budget; it is a 45-second self-destruct on the whole volume.
     * ⇒ AND IT EXPLAINS THE ONE THING THAT MADE NO SENSE: the v100 ring showing 473 consecutive
     * successes while every copy failed with -65. Both were true. disk_rw succeeded and logged ret=1,
     * then this line threw the result away. I read that contradiction as "the failure must be upstream
     * of the logging point", concluded `present` was being poisoned, and shipped v101 against a
     * mechanism that was real but not what was firing. The evidence was pointing at code I had written
     * two builds earlier and had stopped thinking of as suspect.
     * ⚠ RULE: a guard that LATCHES and DOWNGRADES the device must be treated as a prime suspect for
     * exactly the symptom it produces. Cumulative-since-boot deadlines have no place in a per-request
     * path -- if a bound is wanted it must be PER REQUEST and must never persist past that request.
     * The hang this was written to catch was Delay(1)'s 16.7 ms granularity, fixed properly in v98's
     * other half; this guard has been pure liability ever since. The per-request PIO waits are already
     * bounded on a real microsecond clock (tf_wait), the circuit breaker still catches genuine
     * sustained failure, and both of those reset on success. Nothing needs a global latch. */
    if (ok > 0) { gConsecFail = 0; gIoOps++; gIoBytes += nblk; }
    else {
        /* ★ v180: snapshot BEFORE the rejection reason is chosen, so every hard failure is captured --
         * breaker, link-down and plain transfer-failed alike -- rather than only the branch I picked. */
        fail_snap(lba, nblk, isWrite, ok, (d != 0) ? (int)d->port : -1);
        gIoOps++;
        if (++gConsecFail == kSilMaxConsecFail) {
            Str255 M; M[0]=0;
            PApp(M,"*** CIRCUIT BREAKER: "); PAppN(M,(long)gConsecFail);
            PApp(M," consecutive failures -> reporting the medium ABSENT so the File Manager stops"
                   " retrying. ops="); PAppN(M,(long)gIoOps);
            PApp(M," blocks-ok="); PAppN(M,(long)gIoBytes);
            PApp(M," lastLba="); PAppN(M,(long)lba);
            PApp(M," n="); PAppN(M,(long)nblk); DWriteRaw(M);
        }
        /* ⚠ v102: the breaker reports ABSENT only while failures are still consecutive, and ANY
         * success resets gConsecFail to 0 -- so unlike the deleted mount budget it can never strand a
         * working volume. That property is the whole difference between a circuit breaker and a
         * self-destruct, and it is why this one stays. */
        if (gConsecFail >= kSilMaxConsecFail) { REJOP(SIL_REJ_BREAKER); return offLinErr; }
        REJOP(SIL_REJ_RWFAILED);   /* the transfer itself failed; disk_rw's stage says where */
    }
    if (ok < 0) { REJOP(SIL_REJ_LINKDOWN); return offLinErr; }  /* v75: unreachable = ABSENT, not damaged */
    return (ok > 0) ? noErr : ioErr;
}
OSStatus sil_disk_read(void *pb)  { return disk_io(pb, 0); }
OSStatus sil_disk_write(void *pb) { return disk_io(pb, 1); }

/* v31 diagnostic: log EVERY DoDriverIO command code + kind at dispatch entry, so
 * commands we don't otherwise log (kOpen=0/kClose=1/kKillIO=6/kFinalize=8/...)
 * become visible right up to the mount hang. Skip read(2)/write(3) — disk_io
 * logs those (throttled) and DIZero's bulk writes would flood this. If NOTHING
 * from here appears after the last MDB read, OS 9 hung with no driver call at all
 * (=> the hang is purely internal; points at the interrupt-completion theory). */
void sil_disk_logcmd(unsigned long code, unsigned long kind)
{
    Str255 L;
    /* v32: log ALL commands incl. read(2)/write(3) with their kind (sync=1/async=2/
     * immediate=4). Safe now because this run SKIPS DIZero (no bulk-write flood);
     * the read kinds tell us if the mount reads are async (=> completion-timing) if
     * the drive-status fix doesn't land. */
    L[0]=0; PApp(L,"DoIO code="); PAppN(L,(long)code);
    PApp(L," kind="); PAppN(L,(long)kind); DWrite(L);
}

/*
 * Status: we implement NO Status selectors, so decline every one with statusErr.
 * This is the crux of the v24 crash fix. csCode 43 = DriverGestalt: the mount
 * queries selectors ('devt','sync','boot',...) whose driverGestaltResponse the
 * driver is expected to fill; several are POINTERS. v24 returned noErr WITHOUT
 * filling it, so the mount dereferenced whatever garbage sat in the param block
 * -> "application quit unexpectedly". statusErr is the documented "I don't
 * support this selector" answer -> the File Manager uses safe defaults (exactly
 * how pre-DriverGestalt drivers behave). Log the gestalt selector so we can see
 * which ones the mount wanted, in case any needs a real answer later.
 */
OSStatus sil_disk_status(void *pbv)
{
    ParmBlkPtr pb = (ParmBlkPtr)pbv;
    short cs = pb->cntrlParam.csCode;
    cslog(1, pb);                                     /* v44: record every Status csCode */
    if (cs == kDriveStatus) {                         /* 8 — the Disk Init Manager
        * (DIZero/DIFormat) and the mounter query drive state. Fill a DrvSts:
        * disk present + nonejectable + installed, write-enabled per the lockout.
        * Clear the whole csParam FIRST so the DrvSts fields we don't set
        * (qLink/dQDrive/dQFSID/...) are zero, not leftover garbage a caller
        * might dereference. */
        DrvSts *ds = (DrvSts *)&pb->cntrlParam.csParam[0];
        int k; for (k = 0; k < 11; k++) pb->cntrlParam.csParam[k] = 0;
        ds->track       = 0;
        ds->writeProt   = gSilWriteEnabled ? 0 : (char)0x80;  /* bit7=1 => locked */
        ds->diskInPlace = 8;                          /* nonejectable disk in place */
        ds->installed   = 1;                          /* drive installed            */
        ds->sides       = 0;
        DN("kStatus DriveStatus -> ok, wp=", gSilWriteEnabled ? 0 : 1);
        return noErr;
    }
    if (cs == kDriverGestaltCode) {                  /* 43 */
        DriverGestaltParam *dg = (DriverGestaltParam *)pbv;
        OSType sel = dg->driverGestaltSelector;
        /* v56: answer 'lpwr' (kdgSupportsSwitching) = FALSE => declare NO power-switching
         * support, so the OS/family expert leaves us in D0 and never issues the PCI D3 that
         * Audio CD Access triggers (the v51-v55 sil_r8/bar5+0x87 bus-error root cause).
         * Documented opt-out: "Designing PCI Cards and Drivers for Power Macintosh" p.240
         * ("drivers that do not support these calls should return false to 'lpwr' ... and
         * controlErr to SetPowerMode") + p.470 ("a card's driver may elect to ignore power
         * switching commands ... by returning the DriverGestalt selector 'lpwr'"). The Boolean
         * response is a SCALAR written into the param block (no pointer to deref) => safe,
         * unlike the v24 pointer-type-selector crash that forced decline-all. */
        if (sel == 'lpwr') { dg->driverGestaltResponse = 0; return noErr; }
        /* ★★★★★ v111 -- THE AUTHORITATIVE DEVICE-TYPE GATE, taken verbatim from the sibling USB2 block
         * driver (usb2-ehci/src/usb_disk.c r37), which is hardware-validated on three machines and had
         * ALREADY paid for this lesson. Its comment is worth quoting because it describes our situation
         * exactly: a clean mount "still came up READ-ONLY as 'Audio CD 1' -- File-Mgr writes to it
         * failed with wPrErr (-44). Mechanism (CSLOG): the OS probed DriverGestalt('devt') =
         * kdgDeviceType on our drive and we DECLINED (statusErr), so the CD Foreign File Access plugin
         * claimed our volume. Answering 'devt' = hard disk (+ 'intf') asserts a writable fixed disk."
         * ⇒ THIS IS ALSO, ALMOST CERTAINLY, THIS PROJECT'S OWN LONG-OPEN AUDIO CD ACCESS PROBLEM. Our
         * notes have said since v43 that "the likely cause is the OS CD subsystem probing our SiI3512
         * as a CD-ROM", and the bar5+0x87 crashes only ever appeared with ACA installed. We have been
         * declining the one call whose entire purpose is to say "I am a hard disk, not a CD".
         * ⇒ And it is a live candidate for the Disk First Aid launch crash: DFA enumerates drives at
         * launch, and a drive the CD plugin has claimed gets queried as a CD-ROM.
         * ⚠ SAFETY RULE, also from that driver: only ever answer selectors we can FULLY fill. Returning
         * noErr for a selector whose response is a POINTER or HANDLE and leaving it unset was the
         * original "DriverGestalt crash". Every response below is a scalar, fully written. */
        /* ★ v115: SIL_NO_DEVT builds this answer OUT, as a one-variable bisect. Answering 'devt' is what
         * fixed the Disk First Aid launch crash and stopped the CD plugin claiming us -- but it is also
         * what made the OS treat this volume as a cached fixed disk, which is where the interrupt-level
         * writes (and the grey screen) came from. Building it out isolates that single cause and yields a
         * usable-if-DFA-less fallback. Everything else in the build is identical. */
#if !SIL_NO_DEVT
        if (sel == kdgDeviceType) { dg->driverGestaltResponse = kdgDiskType; return noErr; }
#endif
        if (sel == kdgInterface)  { dg->driverGestaltResponse = kdgATAIntf;  return noErr; }
        /* ★ kdgWide: we support 64-bit positioning and it is PROVEN -- v99's self-test checked pb_block
         * at 2 GiB / 2.4 GiB / 4 GiB, and the ring has recorded wide reads AND writes landing correctly
         * at the volume's last block. Advertising it is also protective: USB2's note records that
         * without it "the FM uses the 32-bit ioPosOffset, which wraps past 4GB -> writes to wrong
         * blocks -> the silent corruption". A boolean response, fully filled. */
        if (sel == kdgWide)       { dg->driverGestaltResponse = 1;           return noErr; }
        /* ★★★★ v112 -- THE COLOUR ICON, AT LAST, VIA THE PATH THAT ACTUALLY CARRIES ONE.
         * The user's own observation ("its icon is the 1-bit version rather than the 32-bit version")
         * was precisely right, and the cause was structural: v75 wired their artwork into the old
         * kDriveIcon/kMediaIcon Control (csCode 21/22), whose response is a 256-byte ICN# plus a Pascal
         * location string -- 1-bit BY DEFINITION, no colour anywhere in it. Modern Mac OS asks through
         * these two DriverGestalt selectors instead ("formerly csCode 22 / csCode 21") and wants an
         * IconFamily. We declined, so the Finder fell back to the 1-bit ICN#.
         * The response is a fully-filled POINTER to static driver data that is resident for the life of
         * the driver, so it does not hit the "half-filled pointer response = crash" trap that the
         * device-type gate note above warns about. Control 21/22 stays as the fallback for callers that
         * still use it (Disk First Aid renders its location line from that one). */
        if (sel == kdgMediaIconSuite || sel == kdgPhysDriveIconSuite) {
            dg->driverGestaltResponse = (UInt32)(unsigned long)gESataIcns;
            return noErr;
        }
        /* ★★★ v71 (USB2 b14, hardware-validated): ANSWER kdgFlush ('flus') honestly. Disk First Aid
         * asks it up to three times per drive per run BEFORE listing a volume, and a statusErr is why
         * USB2's volumes listed late or not at all. We keep NO software write-cache (our DMA path is
         * polled and a write completes only once the device has taken it), so canFlush = false and
         * needsFlush = false is the truthful answer.
         * ⚠ WHY THIS IS SAFE DESPITE OUR OWN SCAR: v39 answered 'minf' and PBMountVol FROZE, which is
         * why v40/v49 went back to declining every selector. But the danger was never "answering" --
         * it was answering a POINTER-type selector without fully filling what it points at (the v24
         * crash). kdgFlush's two booleans live INSIDE the response field: no pointer, nothing to
         * half-fill. Same reasoning that makes the 'lpwr' scalar above safe. */
        if (sel == kdgFlush) {
            DriverGestaltFlushResponse *fr = GetDriverGestaltFlushResponse(dg);
            fr->canFlush = false; fr->needsFlush = false;
            dg->driverGestaltResponse2 = 0;          /* belt: zero the second response word too */
            return noErr;
        }
        /* v49: REMOVED the v46 'devt'='disk' answer. It never stopped the audio-CD claim (Audio CD
         * Access claims via the CD Controls, not 'devt'), and it is the one mount-path behavior added
         * since v42's clean PC Exchange MS-DOS mount — the prime suspect for the v48-Audio-CD-removed
         * crash. Revert to declining EVERY DriverGestalt (exactly v42's Status behavior) so PC Exchange
         * gets the same defaults it successfully mounted with. */
        /* v40: decline EVERY DriverGestalt selector (INCLUDING 'minf'/kdgMediaInfo)
         * with statusErr, matching the sibling USB2 driver whose FAT/PC-Exchange mount
         * SUCCEEDED. v39 ANSWERED 'minf' (numberBlocks/blockSize/mediaType) — the one
         * behavioral difference from that proven config — and PBMountVol froze in OS 9's
         * FSM at the SAME point the HFS mount did (recognizer probes complete, then no
         * further driver call). Declining 'minf' lets the File Manager use safe defaults
         * and take PC Exchange's foreign-FS path instead. statusErr is the documented
         * "selector unsupported" answer (pre-DriverGestalt drivers behave identically). */
        { char s[6]; Str255 L;
          s[0]=(char)(sel>>24); s[1]=(char)(sel>>16); s[2]=(char)(sel>>8); s[3]=(char)sel; s[4]=0;
          L[0]=0; PApp(L,"kStatus DriverGestalt '"); PApp(L,s); PApp(L,"' -> statusErr"); DWrite(L); }
        return statusErr;
    }
    DN("kStatus csCode= (decline) ", (long)cs);
    return statusErr;
}

/* Control: acknowledge (noErr). Control calls set state and carry no response
 * buffer for us to corrupt; v24's csCode 70 was ack'd and the mount proceeded. */
OSStatus sil_disk_control(void *pbv)
{
    ParmBlkPtr pb = (ParmBlkPtr)pbv;
    short cs = pb->cntrlParam.csCode;
    cslog(2, pb);                                     /* record every Control csCode (pure memory) */
    /* v51: decline the CD-ROM Controls 104/125 with controlErr so Audio CD Access backs off. On the
     * HFS path this is SAFE (unlike the FAT v44 freeze): the v50a ring proved OS 9's built-in HFS
     * mounter uses cs=70/8/23/43/22/21/20 and NEVER 104/125 — those are ONLY Audio CD Access's CD
     * probes, and v50b showed they arrive AFTER PBMountVol returns (mount done), when Audio CD Access
     * probes the already-mounted drive as a CD and crashes the system. controlErr => "not a CD" => it
     * backs off => no post-mount crash, with Audio CD Access left ENABLED (no user workaround needed). */
    if (cs == 104 || cs == 125) return controlErr;
    /* v56: decline SetPowerMode (csCode 70) for any LOW-power mode (pmStandby/pmIdle/pmSleep =>
     * csParam[0] != 0) so nothing can put us into D3; still ACK pmActive (csParam[0]==0) exactly
     * as before (the built-in mounter's cs=70 during mount is pmActive, per the v50a ring, so the
     * working mount path is untouched). Pairs with the 'lpwr'=false gate in sil_disk_status. */
    if (cs == 70 && pb->cntrlParam.csParam[0] != 0) return controlErr;
    /* ★ v71 (from USB2's h87 fix 2 + its b14 DFA run): ANSWER kDriveInfo (23) instead of letting
     * it fall through to the blanket noErr below. The v50a ring proved OS 9's built-in HFS mounter
     * DOES issue cs=23 during a mount, and "return noErr with the caller's buffer untouched" is the
     * exact disease h87 named at the Device Manager layer -- the caller then parses whatever
     * happened to be in csParam as a drive-attribute word. USB2 validated these deterministic
     * values empirically: high word = no attribute bits asserted, low word = drive type 1
     * (unspecified). Deterministic and sane where garbage lived. */
    if (cs == kDriveInfo) {
        pb->cntrlParam.csParam[0] = 0;   /* attributes: assert nothing */
        pb->cntrlParam.csParam[1] = 1;   /* drive type 1 = unspecified drive */
        return noErr;
    }
    /* ★★★ v71 (USB2 b15, hardware-validated on three machines): FILL kDriveIcon (21) / kMediaIcon (22).
     * The response is csParam[0..1] = POINTER to a 256-byte 'ICN#' (32x32 1-bit icon + mask) followed
     * IMMEDIATELY by a Pascal "where" string describing the drive's physical location -- the line Disk
     * First Aid renders under each volume. Acking these with the blanket noErr below leaves csParam
     * UNTOUCHED, so the caller dereferences its own leftover stack long and renders the bytes 256 past
     * it as a Pascal string: USB2 saw deterministic garbage identically across drives, builds, days and
     * machines, and b15 proved this Control -- not kDriveInfo or kdgFlush -- was its source.
     * ⚠ FILL, DO NOT DECLINE: our own v50a ring recorded the built-in HFS mounter issuing cs=21 and 22
     * during a mount, and v44/v45 proved that blanket-declining Controls the mount path uses breaks it.
     * The blob is static driver data (resident) so the pointer stays valid after we return, and it is
     * filled by byte copies only -- no allocation, no File Manager -- so it is safe at any level.
     * The where-string is PER DRIVE: byte-identical location responses for two drives make them look
     * like one physical drive to a caller that groups volumes that way. */
    if (cs == kDriveIcon || cs == kMediaIcon) {
        sil_drive *d = find_drive(pb->cntrlParam.ioVRefNum);
        int dv = 0, i; unsigned long a;
        if (d) { for (i = 0; i < gNDrives; i++) if (&gDrives[i] == d) { dv = i; break; } }
        if (dv < 0 || dv >= (int)(sizeof(gIconWhere)/sizeof(gIconWhere[0]))) dv = 0;
        icon_where_fill(dv);
        a = (unsigned long)&gIconWhere[dv];
        pb->cntrlParam.csParam[0] = (short)(a >> 16);
        pb->cntrlParam.csParam[1] = (short)(a & 0xFFFF);
        return noErr;
    }
    /* ★★★★★ v111 -- REJECT CONTROL 104 AND 125, the CD-claiming pair. Also lifted from the proven USB2
     * block driver, where it is kept as "defence in depth" behind the 'devt' gate above. These are the
     * Controls the CD / Foreign File Access path issues at a drive it wants to treat as a CD-ROM, and
     * answering them with the blanket noErr below tells that subsystem we accepted -- so it proceeds.
     * ⚠ This is SURGICAL, and deliberately not a blanket hardening: v44/v45 declined Controls wholesale
     * and BROKE THE MOUNT, because csCodes the working mount path needs were among them. Exactly two
     * csCodes are refused here, both named by a driver that shipped with them refused. */
    /* ★ v122: the private RE-SCAN control. Reports partitions found and drives rebound in csParam so the
     * caller can say what happened without needing the log. Task level only by construction -- a
     * Control from an application -- which is what makes sil_hc_init's Delay() legal inside it. */
    if (cs == kSilRescanControl) {
        OSStatus rs = sil_disk_rescan(pb->cntrlParam.ioCRefNum);
        pb->cntrlParam.csParam[0] = (short)gRescanFound;
        pb->cntrlParam.csParam[1] = (short)gRescanBound;
        pb->cntrlParam.csParam[2] = (short)(gSil.port[0].present ? 1 : 0);
        pb->cntrlParam.csParam[3] = (short)(gSil.port[1].present ? 1 : 0);
        pb->cntrlParam.csParam[4] = (short)gRescanStep[0];   /* v123: how far port 0 got */
        pb->cntrlParam.csParam[5] = (short)gRescanStep[1];
        return rs;
    }
    if (cs == 104 || cs == 125) { DN("kControl CD-claim csCode REFUSED: ", (long)cs); return controlErr; }
    /* ⚠ THE DEFAULT STAYS noErr -- DO NOT "harden" IT TO controlErr. This is the proven config:
     * USB2's shipping block driver deliberately keeps "accept every other control query with
     * noErr" (usb_disk.c: "r24 keeps that EXACT behavior"), and eSATA has its own scar here --
     * v44/v45 blanket-declined Controls and BROKE the mount, because csCodes the working mount
     * path uses were among them. Honest-error hardening belongs at the DoDriverIO command level
     * (already done: paramErr default) and at Status (statusErr default), not here. */
    return noErr;
}
