/*
 * sil3512_os.c — Mac OS 9 glue for the SiI3512 NDRV (Milestone 2).
 *
 * The only file that pulls in the OS 9 driver headers. Responsibilities:
 *   - extract the card's Name Registry node from the DriverInitInfo
 *   - enable the PCI device (Memory Space + Bus Master in the Command register)
 *   - map the BAR5 MMIO register block by correlating "assigned-addresses"
 *     (find the entry for config register 0x24 = BAR5, memory space) with the
 *     OF-mapped logical address in "AAPL,address"
 *   - run controller bring-up (sil_hc_init)
 *
 * PCI-enable + register-mapping idioms follow ../usb2-ehci/src/ehci_os.c and
 * ../usb2-ehci/M2-GLUE-SPEC.md (confirmed against Apple's OHCI UIMInitialize).
 */
#include <MacTypes.h>
#include <Devices.h>
#include <NameRegistry.h>
#include <PCI.h>
#include <DriverServices.h>
#include <MacMemory.h>
#include <OSUtils.h>          /* Delay() */
#include <Timer.h>            /* v98: Microseconds() -- the real clock for data-path waits */
#include <Resources.h>        /* Get1Resource (M6.2a boot self-install) */
#include <Files.h>            /* FSWrite boot log (M6.2a) */
#include <Folders.h>          /* FindFolder (v71 DCE log)                       */
#include <Script.h>           /* smSystemScript (v71 DCE log)                   */
#include <MixedMode.h>        /* v71: NewRoutineDescriptor for the DCE dispatch UPP */
#include <Notification.h>     /* v71: NMInstall retry trampoline                */
#include <Gestalt.h>       /* v72: the kInitialize-ran marker                */

#include "sil3512.h"

sil_softc gSil;

/* One wired PRD (scatter/gather) table, reused across the polled, single-
 * threaded DMA ops. Each SFF-8038i entry is 8 bytes: LE base address, then
 * LE (byteCount | EOT<<31). The SATL chunks large transfers to fit this table,
 * so its size only bounds per-command size, never total request size. 256
 * entries => worst-case (one 4 KB page each) 1 MB / 2048 sectors per command. */
#define SIL_PRD_ENTRIES  256
#define SIL_PRD_EOT      0x80000000UL
static struct { UInt8 *base; UInt32 basePhys; } gPRD;

/* Conservative sectors-per-command the PRD table guarantees, assuming the
 * worst case of one 4 KB page per entry (GetPhysical coalesces contiguous
 * pages, so real capacity is usually far higher). */
UInt32 sil_dma_max_sectors(void)
{
    return (SIL_PRD_ENTRIES * 4096UL) / 512UL;      /* = SIL_PRD_ENTRIES * 8 */
}

/* PCI config space */
#define kPCICommandReg    0x04
#define kPCICacheLineReg  0x0C
#define kPCILatencyReg    0x0D    /* v95: master latency timer, in PCI clocks */
#define kPCIBAR5Reg       0x24    /* config offset of BAR5 (our MMIO window) */
#define kPCICmdIOSpace    0x0001   /* v80: never set before -- the I/O BARs were never armed */
#define kPCICmdMemSpace   0x0002
#define kPCICmdBusMaster  0x0004
/* v54: PCI capability list + Power-Management capability (to see/undo a D3 power-down) */
#define kPCIStatusReg      0x06
#define kPCIStatusCapList  0x0010
#define kPCICapPtrReg      0x34
#define kPCICapIDPowerMgmt 0x01
#define kPCIPMCSROffset    0x04
#define kPCIPMCSRStateMask 0x0003

/* OF "assigned-addresses" entry = 5 x UInt32; phys.hi low byte = BAR config
 * offset, bits 24-25 = address space (2=mem32, 3=mem64). */
#define kAddrEntryWords   5
#define AA_REG(physhi)    ((physhi) & 0xFF)
#define AA_SPACE(physhi)  (((physhi) >> 24) & 0x3)

/* --- small helpers --------------------------------------------------------- */

/* ★★★★★ v98 -- A REAL MICROSECOND CLOCK, because sil_delay_ms's granularity IS the hang.
 * sil_delay_ms(1) is Delay(1) = ONE 60 Hz TICK = ~16.7 ms, and its own comment blesses that as "fine
 * for reset/link-up polling" -- which it is. But it was also being used as the poll delay inside the
 * PIO DATA LOOP and the DMA completion loop, where every unit is 16.7x larger than the number in the
 * source says:
 *   - wait_drq(600) is not a 600 ms bound, it is 600 ticks = 10 SECONDS. Per sector.
 *   - the DMA poll's `for (i = 0; i < 1200; i++) { ...; sil_delay_ms(1); }` is 20 SECONDS, not 1.2.
 *   - v94's "confirmed short transfer in ~50 ms" early exit is 50 ticks = 835 ms.
 * A sequential PIO read asserts DRQ for the next sector within MICROSECONDS of finishing the last, so
 * any poll that misses on its first status read pays 16.7 ms for nothing. Mounting a 112 GiB HFS+
 * volume touches thousands of sectors; at even a fraction of those missing once, the mount takes
 * minutes. THAT is the "indefinite hang" of v95, v96 and v97 -- and it is also why v94 did NOT hang:
 * its byte-swapped data made the mounter give up after a handful of reads.
 * Microseconds() is a cheap counter read, safe at task and interrupt level. Returning a wrapping
 * 32-bit microsecond value is deliberate: only DIFFERENCES are ever used, and unsigned subtraction
 * handles the wrap correctly. Lives here because sil3512_ata.c is OS-header-free by design. */
/* ★★★★★ v113 -- WHICH EXECUTION LEVEL ARE WE ON? This is the one question that fits a GREY SCREEN WITH
 * NO CURSOR AND NO MacsBug, which is a categorically worse failure than everything before it: MacsBug
 * catches CPU exceptions, so if it never appeared then nothing FAULTED -- the machine simply stopped.
 * A machine that stops without faulting, with the cursor frozen (the cursor is VBL-driven), is a machine
 * spinning with interrupts blocked.
 * ⇒ AND THIS DRIVER SPINS. tf_wait is a tight poll with a 600 ms budget and no yield, which is correct
 * and harmless at task level and CATASTROPHIC below it.
 * ⇒ WHY NOW: v111 answered kdgDeviceType = kdgDiskType for the first time, so the OS has begun treating
 * this volume as a genuine FIXED HARD DISK rather than something the CD plugin had claimed. That
 * unlocks paths never exercised here -- write-behind caching among them -- and those can deliver
 * requests at deferred-task or interrupt level. Copying a FOLDER (many small metadata writes) is
 * exactly the workload that would trigger it, and copying a single large FILE never did.
 * kTaskLevel is 0; anything else means we must not spin. */
UInt32 sil_exec_level(void)
{
    return (UInt32)CurrentExecutionLevel();
}

/* ★★★★★ v115 -- THE DEFERRED TASK: the documented Mac OS answer to "I was called at interrupt level
 * and the work I must do cannot be done here."
 * v113 MEASURED execution level 6 (kHardwareInterruptLevel) on a File Manager write. A polled PIO
 * driver cannot serve that: PIO needs the CPU to move every word, and doing it with interrupts blocked
 * stops the VBL, freezes the cursor, faults nothing and never reaches MacsBug -- the grey screen. v113
 * refused those requests (disk error) and v114 served only tiny ones (still a disk error above 8
 * blocks). Both were patches on an architectural mismatch.
 * DTInstall is the fix. A deferred task runs AFTER interrupt handling completes, WITH INTERRUPTS
 * ENABLED, which is exactly the context a polled transfer needs. So at interrupt level we stash the
 * request, install the task, and return WITHOUT completing; the task performs the transfer and calls
 * IOCommandIsComplete(cmdID, result), which sil3512_driver.c's epilogue already implements.
 * ⚠ ONLY ASYNCHRONOUS COMMANDS MAY BE DEFERRED. A synchronous caller is blocked waiting for us, so
 * deferring one would deadlock. Sync requests at interrupt level keep v114's bounded-inline treatment.
 * ⚠ THE UPP IS BUILT AT BRING-UP, NEVER AT INTERRUPT LEVEL -- NewDeferredTaskUPP allocates, and
 * allocating below task level is its own landmine.
 * ⚠ Delay() is STILL illegal at deferred-task time, so the recovery paths stay blocked there too
 * (gSilIntLevel == 2 keeps them off while granting a longer wait budget than interrupt level). */
static DeferredTask     gDT;
static DeferredTaskUPP  gDTUPP  = 0;
static void            *gDTCmdID = 0;
static void            *gDTPb    = 0;
static int              gDTIsWrite = 0;
static UInt8            gDTBusy  = 0;
UInt32                  gSilInDeferred = 0;   /* 1 while the deferred task is running the transfer */
UInt32                  gSilDeferred   = 0;   /* set when we queued: suppresses the dispatch epilogue */
UInt32                  gSilDeferQueued = 0, gSilDeferBusyDrops = 0;   /* counters for the health block */

/* IOCommandIsComplete is already prototyped by <DriverServices.h>; do not redeclare it. */

static pascal void sil_dt_proc(long dtParam)
{
    OSStatus err;
    (void)dtParam;
    gSilInDeferred = 1;
    gSilIntLevel   = 2;              /* longer budget than interrupt level, recovery still forbidden */
    err = gDTIsWrite ? sil_disk_write(gDTPb) : sil_disk_read(gDTPb);
    gSilIntLevel   = 0;
    gSilInDeferred = 0;
    (void)IOCommandIsComplete((IOCommandID)gDTCmdID, (OSErr)err);
    gDTBusy = 0;
}

void sil_defer_init(void)
{
    if (gDTUPP == 0) gDTUPP = NewDeferredTaskUPP(sil_dt_proc);
}

int sil_defer_request(void *pb, int isWrite, void *cmdID)
{
    if (gDTUPP == 0 || gDTBusy) { gSilDeferBusyDrops++; return 0; }
    gDTCmdID = cmdID; gDTPb = pb; gDTIsWrite = isWrite; gDTBusy = 1;
    gDT.qLink = 0; gDT.qType = dtQType; gDT.dtFlags = 0;
    gDT.dtAddr = gDTUPP; gDT.dtParam = 0; gDT.dtReserved = 0;
    if (DTInstall(&gDT) != noErr) { gDTBusy = 0; gSilDeferBusyDrops++; return 0; }
    gSilDeferQueued++;
    return 1;
}

UInt32 sil_usec_now(void)
{
    UnsignedWide t;
    Microseconds(&t);
    return t.lo;
}

void sil_delay_ms(UInt32 ms)
{
    /* Classic Delay() — 60 Hz ticks, task-level, bulletproof. (DelayForHardware
     * with a UpTime()+ms deadline HUNG on hardware — v6 isolated it — so we use
     * Delay instead.) Granularity is ~16.7 ms, which is fine for reset/link-up
     * polling. TODO(resident driver): an interrupt-safe spin (Delay must not be
     * called at interrupt time) once we move off task level. */
    unsigned long fin;
    unsigned long ticks = (ms * 60UL + 999UL) / 1000UL;   /* ms -> ticks, round up */
    if (ticks < 1) ticks = 1;
    Delay(ticks, &fin);
}

/* v80: current PCI command register, for the I/O-window probe's arm check (disk.c has no PCI.h). */
UInt16 sil_pci_cmd_read(void)
{
    UInt16 v = 0;
    (void)ExpMgrConfigReadWord((RegEntryIDPtr)&gSil.node, (LogicalAddress)kPCICommandReg, &v);
    return v;
}

/* Raw PCI cache-line-size register (in 32-bit dwords) — sata_sil.c derives the
 * per-port FIFO cls value from this. */
UInt8 sil_pci_cacheline(void)
{
    /* ★★★★★ v91 -- A BIG-ENDIAN ALIASING BUG THAT HAS BEEN HERE SINCE MILESTONE 2, and it is the
     * reason large DMAs never complete. This used to declare `UInt32 v = 0` and pass `(UInt8 *)&v`:
     * ExpMgrConfigReadByte writes ONE byte at that pointer, which on big-endian PowerPC is the MOST
     * significant byte of the UInt32 -- while `return (UInt8)v` takes the LEAST significant byte.
     * So this function returned 0 on EVERY call, forever, whatever the register actually held.
     * Consequence: sil_program_fifo's `if (clsRaw)` never fired, so each port's FIFO configuration
     * register (bar5+0x40 / +0x44) stayed ZERO -- confirmed on hardware by the v90 global-block dump.
     * With no FIFO arbitration a 512-byte transfer squeezes through, but a 4 KB transfer stalls
     * forever: exactly the v90 signature (1 block completes with bmdma-st 0x04; 8 blocks never
     * completes at all). sata_sil.c warns about precisely this state -- "cache line size not set.
     * Driver may not function" -- and we walked into it via a pointer cast. */
    UInt8 v = 0;
    (void)ExpMgrConfigReadByte((RegEntryIDPtr)&gSil.node,
                               (LogicalAddress)kPCICacheLineReg, &v);
    return v;
}

/* ★ v94: WRITE the PCI cache-line-size register, then read it back and return what stuck.
 * v93 measured this register at 1 -- one dword, a 4-byte "cache line", which is nonsense on a G4
 * (32-byte lines) and is what drove the FIFO threshold to its 0x0101 floor. The register is
 * read/write per the PCI spec (devices that do not implement Memory-Write-and-Invalidate may
 * hardwire it to 0), so the readback is the only honest report: it says whether the card accepted
 * the value or ignored us. Config space is the racy CONFIG_ADDR/CONFIG_DATA pair on this bridge
 * (see the v78 note), so this is called ONCE at bring-up, never in the hot path. */
/* ★★★★★ v95 -- THE PCI STATUS REGISTER. Untouched for 94 builds, and it is the ONE register whose
 * whole job is to say why a bus-master transfer stopped early. Latched bits (all write-1-to-clear):
 *   0x0100 master data parity error   0x0800 signalled target abort   0x1000 received target abort
 *   0x2000 received MASTER abort      0x4000 signalled SERR           0x8000 detected parity error
 * v94 established that the truncation is NOT on the SATA side (SError = 0 at every stall, link clean
 * at Gen1) and NOT the chip's own view of a PCI fault (the BMDMA ERR bit never sets). That leaves the
 * PCI transaction itself, and this register is its verdict. Read it AFTER a short transfer, then
 * clear it, so each attempt reports its own bits rather than an accumulated smear. */
UInt16 sil_pci_status(void)
{
    UInt16 v = 0;
    (void)ExpMgrConfigReadWord((RegEntryIDPtr)&gSil.node,
                               (LogicalAddress)kPCIStatusReg, &v);
    return v;
}
void sil_pci_status_clear(UInt16 bits)
{
    (void)ExpMgrConfigWriteWord((RegEntryIDPtr)&gSil.node,
                                (LogicalAddress)kPCIStatusReg, bits);
}

/* ★★★ v95 -- THE LATENCY TIMER (PCI config 0x0D), also never read. This is the prime suspect now.
 * v94 measured the cache-line register at 1 dword -- a 4-byte "cache line" on a 32-byte-line G4 --
 * which is proof that NOTHING ever configured this card's config space: OS 9 does not, because no
 * driver claimed the card, and the FCode only set up enough to exist. The latency timer is the other
 * half of that same neglect, and if it is 0 the card is thrown off the bus after a single data phase
 * per arbitration. On a bus it shares with the EHCI card, the internal ATA controller and video, its
 * FIFO would then overrun after a RANDOM amount of data in a NARROW BAND -- which is exactly what
 * v92-v94 measured (2792, 3324, 3836, 4508, 4860 bytes moved, never past ~4.9 KB, whether we asked
 * for 4 KB, 8 KB or 16 KB) -- while a single 512-byte sector, which fits the FIFO outright, always
 * completes. Returns the readback so we learn whether the card accepts the value. */
UInt8 sil_pci_latency(void)
{
    UInt8 v = 0;
    (void)ExpMgrConfigReadByte((RegEntryIDPtr)&gSil.node,
                               (LogicalAddress)kPCILatencyReg, &v);
    return v;
}
UInt8 sil_pci_set_latency(UInt8 clocks)
{
    (void)ExpMgrConfigWriteByte((RegEntryIDPtr)&gSil.node,
                                (LogicalAddress)kPCILatencyReg, clocks);
    return sil_pci_latency();
}

UInt8 sil_pci_set_cacheline(UInt8 dwords)
{
    UInt8 v = 0;
    (void)ExpMgrConfigWriteByte((RegEntryIDPtr)&gSil.node,
                                (LogicalAddress)kPCICacheLineReg, dwords);
    (void)ExpMgrConfigReadByte((RegEntryIDPtr)&gSil.node,
                               (LogicalAddress)kPCICacheLineReg, &v);
    return v;
}

/* Read a Name Registry property into a pool buffer (freed by caller). */
static OSStatus get_prop(RegEntryIDPtr node, const char *name,
                         void **outBuf, ByteCount *outSize)
{
    OSStatus err;
    ByteCount size = 0;
    void *buf;

    err = RegistryPropertyGetSize(node, name, &size);
    if (err != noErr) return err;
    buf = PoolAllocateResident(size, false);
    if (buf == NULL) return memFullErr;
    err = RegistryPropertyGet(node, name, buf, &size);
    if (err != noErr) { PoolDeallocate(buf); return err; }
    *outBuf = buf; *outSize = size;
    return noErr;
}

/* Map BAR5: find the assigned-addresses entry for config register 0x24 in
 * memory space, then take its OF-mapped logical address from AAPL,address. */
static OSStatus map_bar5(sil_softc *sc, RegEntryIDPtr node)
{
    OSStatus err, result = paramErr;
    UInt32 *aa = NULL, *la = NULL;
    ByteCount aaSize = 0, laSize = 0;
    UInt32 i, nEntries;

    err = get_prop(node, "assigned-addresses", (void **)&aa, &aaSize);
    if (err != noErr) return err;
    err = get_prop(node, "AAPL,address", (void **)&la, &laSize);
    if (err != noErr) { PoolDeallocate(aa); return err; }

    nEntries = aaSize / (kAddrEntryWords * sizeof(UInt32));
    for (i = 0; i < nEntries && (i * sizeof(UInt32)) < laSize; i++) {
        UInt32 physHi = aa[i * kAddrEntryWords];   /* registry values host-endian */
        if (AA_REG(physHi) == kPCIBAR5Reg && AA_SPACE(physHi) >= 2) {
            sc->bar5 = (volatile void *)la[i];
            result = noErr;
            break;
        }
    }
    PoolDeallocate(aa);
    PoolDeallocate(la);
    return result;
}

/* ★ v79: enumerate every BAR's (config-reg, space, phys, OF logical) pairing from
 * assigned-addresses + AAPL,address -- the generalization of map_bar5's walk, for the I/O-window
 * feasibility probe. Fills up to maxOut rows; returns the count. space: 1=I/O, >=2=memory. */
long sil_bar_table(void *nodeArg, SilBarInfo *out, long maxOut)
{
    RegEntryIDPtr node = (RegEntryIDPtr)nodeArg;
    UInt32 *aa = NULL, *la = NULL; ByteCount aaSize = 0, laSize = 0;
    UInt32 i, nEntries; long n = 0;
    if (get_prop(node, "assigned-addresses", (void **)&aa, &aaSize) != noErr) return 0;
    if (get_prop(node, "AAPL,address", (void **)&la, &laSize) != noErr) { PoolDeallocate(aa); return 0; }
    nEntries = aaSize / (kAddrEntryWords * sizeof(UInt32));
    for (i = 0; i < nEntries && (i * sizeof(UInt32)) < laSize && n < maxOut; i++) {
        UInt32 physHi = aa[i * kAddrEntryWords];
        out[n].cfgReg  = AA_REG(physHi);
        out[n].space   = ((physHi) >> 24) & 0x3;
        out[n].phys    = aa[i * kAddrEntryWords + 2];   /* phys.lo */
        out[n].logical = la[i];
        n++;
    }
    PoolDeallocate(aa); PoolDeallocate(la);
    return n;
}

/* ★★★★ v88 -- THE PERMANENT STAGING BUFFER, and the reason it exists.
 * The v87 size ladder produced the sharpest signature of the whole hunt: 1 block OK, 8 blocks OK
 * (4096 B = exactly ONE page), 16 blocks FAULTS (8192 B = MULTIPLE pages) -- both single-chunk, so
 * chunking was never the issue. The variable is the PRD SCATTER/GATHER TABLE: sil_dma_prepare walked
 * GetPhysical over gBounce -- a STATIC, UNALIGNED array -- and built a variable multi-entry table on
 * every single op. Nothing in this project has ever validated a multi-entry PRD table, because every
 * successful transfer in its history fitted in one page. A malformed table sends the bus-master engine
 * to a physical address it should never touch, which wedges the port engine -- and a wedged engine is
 * exactly what refuses taskfile access (sata_sil.c's documented erratum) while leaving SCR/BMDMA/global
 * readable. That is every symptom we have photographed, from one cause, in our own code.
 * So v88 removes the question instead of patching it: allocate the staging buffer ONCE at bring-up --
 * page-aligned, LockMemory'd for life, GetPhysical'd a single time -- and REQUIRE that it resolves to
 * ONE physically contiguous segment. Then every DMA is a ONE-ENTRY PRD with a fixed physical base:
 * no per-op GetPhysical, no per-op LockMemory (both allocator-class calls we should not have had in
 * the hot path anyway), no alignment risk, no scatter/gather table to get wrong. Same discipline as
 * usb2-ehci's wired staging buffer and [[reference_os9_stage_fm_buffer_dma]]. */
#define SIL_STAGE_BYTES  (64UL * 1024UL)      /* 128 blocks: covers any FM request we chunk to */
static struct { UInt8 *base; UInt32 phys; UInt32 segs; } gStage;

static OSStatus stage_init(void)
{
    Ptr raw;
    LogicalAddress buf;
    LogicalToPhysicalTable tbl;
    unsigned long count = 8;
    OSStatus err;

    if (gStage.base) return noErr;                       /* once */
    raw = NewPtrSysClear(SIL_STAGE_BYTES + 0x1000);
    if (raw == NULL) return memFullErr;
    buf = (LogicalAddress)(((UInt32)raw + 0xFFF) & ~0xFFFUL);   /* page align */
    err = LockMemory(buf, SIL_STAGE_BYTES);              /* wired for the driver's life */
    if (err != noErr) return err;
    tbl.logical.address = buf;
    tbl.logical.count   = SIL_STAGE_BYTES;
    err = GetPhysical(&tbl, &count);
    if (err != noErr || count == 0) return (err != noErr) ? err : paramErr;
    gStage.base = (UInt8 *)buf;
    gStage.phys = (UInt32)tbl.physical[0].address;
    gStage.segs = (UInt32)count;                         /* 1 = contiguous; >1 is logged by the caller */
    return noErr;
}

UInt8 *sil_stage_buf(void)   { return gStage.base; }
UInt32 sil_stage_bytes(void) { return SIL_STAGE_BYTES; }
UInt32 sil_stage_segs(void)  { return gStage.segs; }
UInt32 sil_stage_phys(void)  { return gStage.phys; }

/* Allocate the wired PRD table (one contiguous, page-aligned block with a
 * stable physical address). Same wiring idiom as ../usb2-ehci alloc_framelist. */
static OSStatus prd_pool_init(void)
{
    Ptr raw;
    LogicalAddress buf;
    LogicalToPhysicalTable tbl;
    unsigned long count = 1;
    OSStatus err;
    UInt32 bytes = SIL_PRD_ENTRIES * 8;

    raw = NewPtrSysClear(bytes + 0x1000);
    if (raw == NULL) return memFullErr;
    buf = (LogicalAddress)(((UInt32)raw + 0xFFF) & ~0xFFFUL);   /* page align */

    err = LockMemory(buf, bytes);
    if (err != noErr) return err;
    tbl.logical.address = buf;
    tbl.logical.count = bytes;
    err = GetPhysical(&tbl, &count);
    if (err != noErr) return err;

    gPRD.base = (UInt8 *)buf;
    gPRD.basePhys = (UInt32)tbl.physical[0].address;
    return noErr;
}

/*
 * Wire a client data buffer and build a PRD table describing its physical
 * pages. GetPhysical resolves up to 8 segments per call, so we loop until the
 * whole buffer is covered or the table fills. Returns 1 on success and hands
 * back the PRD table's physical address; the caller must call sil_dma_complete
 * (with the same buffer) to unwire it after the transfer.
 */
int sil_dma_prepare(void *buf, UInt32 len, int isWrite,
                    UInt32 *prdPhysOut, void **cookieOut)
{
    UInt8 *cur = (UInt8 *)buf;
    /* ★ v88 FAST PATH: the staging buffer is already wired and physically contiguous, so build a
     * ONE-ENTRY PRD directly -- no GetPhysical, no LockMemory, nothing to get wrong. This is the
     * path every FM read and write now takes (disk_rw always bounces). */
    if (gStage.base && buf == (void *)gStage.base && gStage.segs == 1 &&
        len > 0 && len <= SIL_STAGE_BYTES) {
        UInt32 *p = (UInt32 *)gPRD.base;
        if (p == NULL) return 0;
        p[0] = sil_cpu_to_le32(gStage.phys);
        p[1] = sil_cpu_to_le32((len & 0xFFFFUL) | SIL_PRD_EOT);   /* 0x10000 -> 0 == 64 KB, per spec */
        *prdPhysOut = gPRD.basePhys;
        *cookieOut  = NULL;                  /* nothing to unlock: wired for life */
        return 1;
    }
    UInt32 remaining = len;
    UInt32 *prd = (UInt32 *)gPRD.base;
    int nEnt = 0;

    (void)isWrite;                                  /* LockMemory wires both ways */
    if (gPRD.base == NULL || len == 0) return 0;
    if (LockMemory(buf, len) != noErr) return 0;

    while (remaining > 0 && nEnt < SIL_PRD_ENTRIES) {
        LogicalToPhysicalTable tbl;
        unsigned long count = 8;
        unsigned long i, resolved = 0;

        tbl.logical.address = cur;
        tbl.logical.count = remaining;
        if (GetPhysical(&tbl, &count) != noErr || count == 0) {
            UnlockMemory(buf, len);
            return 0;
        }
        for (i = 0; i < count && nEnt < SIL_PRD_ENTRIES; i++) {
            UInt32 seg = (UInt32)tbl.physical[i].count;
            prd[nEnt * 2 + 0] = sil_cpu_to_le32((UInt32)tbl.physical[i].address);
            /* byteCount in low 16 bits (0 => 64 KB); EOT set later on the last */
            prd[nEnt * 2 + 1] = sil_cpu_to_le32(seg & 0xFFFF);
            resolved += seg;
            nEnt++;
        }
        cur += resolved;
        remaining -= resolved;
    }
    if (remaining > 0) {                            /* table too small for buffer */
        UnlockMemory(buf, len);
        return 0;
    }
    /* set EOT on the final entry (second dword, bit 31 — value is LE) */
    prd[(nEnt - 1) * 2 + 1] |= sil_cpu_to_le32(SIL_PRD_EOT);

    *prdPhysOut = gPRD.basePhys;
    *cookieOut = buf;
    return 1;
}

void sil_dma_complete(void *cookie, UInt32 len)
{
    if (cookie) UnlockMemory(cookie, len);
}

/* --- driver command handlers (called from DoDriverIO) ---------------------- */

/*
 * Bring the controller to the point of being register-accessible: stash the
 * node, enable PCI (Mem+BusMaster), map BAR5, allocate the PRD pool. Does NOT
 * run sil_hc_init (reset/link-up) — the caller does that next, so a diagnostic
 * loader can read registers between mapping and resetting. nodeArg is a
 * RegEntryIDPtr (kept void* so the header stays OS-free).
 */
OSStatus sil_bringup(void *nodeArg)
{
    RegEntryIDPtr node;
    OSStatus err;
    UInt16 cmd = 0;

    if (nodeArg == NULL) return paramErr;
    *(RegEntryID *)&gSil.node = *(RegEntryID *)nodeArg;
    node = (RegEntryIDPtr)&gSil.node;

    /* enable Memory Space + Bus Master, preserving other Command bits */
    err = ExpMgrConfigReadWord(node, (LogicalAddress)kPCICommandReg, &cmd);
    if (err != noErr) return err;
    /* v80: also enable I/O decode. The v79 I/O-window probe faulted on its very first byte read
     * IN THE HEALTHY STATE -- because command-register bit 0 (I/O Space Enable) had never been set
     * by anyone: the card was ignoring I/O cycles outright, which also explains every MacsBug
     * "unable to access" at F20004xx. One-time, at bring-up (task level) -- not a hot-path cycle. */
    cmd |= (kPCICmdIOSpace | kPCICmdMemSpace | kPCICmdBusMaster);
    err = ExpMgrConfigWriteWord(node, (LogicalAddress)kPCICommandReg, cmd);
    if (err != noErr) return err;

    err = map_bar5(&gSil, node);
    if (err != noErr) return err;

    /* ★ v81: resolve the per-port I/O-space taskfile bases (BAR0 = port0 cmd block, BAR2 = port1),
     * page-checked once here. Nonzero ioTF flips tf_r8/tf_w8 onto the I/O window; zero falls back
     * to the BAR5 memory window. bring-up sets command bit 0, so the window is armed. */
    gSil.ioTF[0] = gSil.ioTF[1] = 0;
    {   SilBarInfo bars[8]; long nb = sil_bar_table((void *)node, bars, 8); long bi;
        for (bi = 0; bi < nb; bi++) {
            if (bars[bi].space == 1 && bars[bi].logical != 0 &&
                (bars[bi].cfgReg == 0x10 || bars[bi].cfgReg == 0x18)) {
                UInt8 pibuf[64]; PageInformation *pi = (PageInformation *)pibuf; long j;
                for (j = 0; j < (long)sizeof(pibuf); j++) pibuf[j] = 0;
                if (GetPageInformation(kCurrentAddressSpaceID, (ConstLogicalAddress)bars[bi].logical,
                                       0x10UL, kPageInformationVersion, pi) == 0 && pi->count >= 1)
                    gSil.ioTF[bars[bi].cfgReg == 0x10 ? 0 : 1] = bars[bi].logical;
            }
        }
    }

    /* v53: stash the OF-programmed BAR5 config value (config 0x24) so sil_pci_reassert
     * can rewrite it if the card is reset post-mount. A PCI reset zeroes the BARs (not
     * just the Command register), which is why v52's command-only re-assert wasn't
     * enough. Config-space reads survive a memory-decode teardown. */
    gSil.bar5cfg = 0;
    (void)ExpMgrConfigReadLong(node, (LogicalAddress)kPCIBAR5Reg, &gSil.bar5cfg);

    /* v54: locate the PCI Power-Management capability (ID 0x01). v52/v53 proved the
     * teardown is NOT a config clear (re-writing command + BAR was ineffective); the
     * remaining config-readable-but-decode-dead suspect is a D3 power-down, which lives
     * in the PMCSR (pmCap+4). sil_pci_reassert reads/undoes it from here. */
    gSil.pmCap = 0;
    {
        UInt16 pcistat = 0;
        if (ExpMgrConfigReadWord(node, (LogicalAddress)kPCIStatusReg, &pcistat) == noErr
            && (pcistat & kPCIStatusCapList)) {
            UInt8 off = 0; int guard = 0;
            (void)ExpMgrConfigReadByte(node, (LogicalAddress)kPCICapPtrReg, &off);
            off &= 0xFC;
            while (off >= 0x40 && guard++ < 48) {
                UInt8 id = 0, next = 0;
                (void)ExpMgrConfigReadByte(node, (LogicalAddress)(UInt32)off, &id);
                (void)ExpMgrConfigReadByte(node, (LogicalAddress)(UInt32)(off + 1), &next);
                if (id == kPCICapIDPowerMgmt) { gSil.pmCap = off; break; }
                off = (UInt8)(next & 0xFC);
            }
        }
    }

    err = prd_pool_init();
    if (err != noErr) return err;
    err = stage_init();                     /* v88: wired contiguous DMA staging buffer */
    if (err != noErr) return err;

    /* v95: arm the one-shot xfer_mode capture BEFORE hc_init programs anything. 0xFF = not yet
     * captured; a real mode value is always <= 0x3F, and gSil is zero-initialized (0 would have
     * read as a legitimately-captured PIO0 mode and silently lost the baseline). */
    gSil.xferAsFound = 0xFF;
    sil_defer_init();          /* v115: build the deferred-task UPP HERE, never at interrupt level */
    gSil.inited = 1;
    return noErr;
}

/* v52: re-assert PCI Memory-Space + Bus-Master enables; return the PRE-value of the Command
 * register. The MacsBug capture (v50, Audio CD Access ON) showed our next ATA status MMIO read
 * (sil_r8 at bar5+0x87) BUS-ERRORS post-mount => the card stopped decoding its BAR. The likely
 * cause is the OS CD subsystem (Apple CD/DVD driver / ATA Mgr) probing our SiI3512 as a CD-ROM
 * candidate and clearing the Command register (or resetting the card). Config-space access works
 * even when memory decode is off, so re-asserting Mem+BusMaster here restores decode (if that's the
 * cause) and the following MMIO read succeeds instead of faulting. Pre-value bit1=MemSpace,
 * bit2=BusMaster lets the caller see whether decode had been cleared. */
UInt16 sil_pci_reassert(void)
{
    RegEntryIDPtr node = (RegEntryIDPtr)&gSil.node;
    UInt16 cmd = 0;
    UInt32 bar = 0;
    UInt16 pmcsr = 0;
    int woke = 0;
    if (!gSil.inited) return 0;

    /* v54: snapshot the AS-FOUND config state BEFORE touching anything (dm &gSil.snapSeq).
     * v52 (command bits) and v53 (BAR base) both re-established config and the read STILL
     * faulted => not a config clear. v54 confirmed the real cause: ACA power-downs the card
     * to D3 (pmCap@0x60) — config stays readable, memory decode dies. */
    (void)ExpMgrConfigReadWord(node, (LogicalAddress)kPCICommandReg, &cmd);
    (void)ExpMgrConfigReadLong(node, (LogicalAddress)kPCIBAR5Reg, &bar);
    if (gSil.pmCap)
        (void)ExpMgrConfigReadWord(node,
                (LogicalAddress)(UInt32)(gSil.pmCap + kPCIPMCSROffset), &pmcsr);
    gSil.snapCmd   = cmd;
    gSil.snapBar   = bar;
    gSil.snapPmcsr = gSil.pmCap ? (UInt32)pmcsr : 0xFFFFFFFFUL;
    gSil.snapSeq++;

    /* v54: wake to D0 — memory decode can't return while the card is in D1/D2/D3. */
    if (gSil.pmCap && (pmcsr & kPCIPMCSRStateMask) != 0) {
        (void)ExpMgrConfigWriteWord(node,
                (LogicalAddress)(UInt32)(gSil.pmCap + kPCIPMCSROffset),
                (UInt16)(pmcsr & ~kPCIPMCSRStateMask));
        woke = 1;
    }

    /* v53: restore the BAR5 base if cleared, then re-enable Mem+BusMaster (config-space
     * writes work even before the D0 recovery delay). */
    if (gSil.bar5cfg && bar != gSil.bar5cfg)
        (void)ExpMgrConfigWriteLong(node, (LogicalAddress)kPCIBAR5Reg, gSil.bar5cfg);
    if ((cmd & (kPCICmdMemSpace | kPCICmdBusMaster)) != (kPCICmdMemSpace | kPCICmdBusMaster))
        (void)ExpMgrConfigWriteWord(node, (LogicalAddress)kPCICommandReg,
                                    (UInt16)(cmd | kPCICmdMemSpace | kPCICmdBusMaster));

    /* v55: a D3->D0 transition RESETS the SiI3512 (SATA link + taskfile/DMA state lost),
     * so waking it isn't enough — v54 proved decode returns (no crash) but reads came back
     * garbage (PBMountVol badMDBErr -60). Re-establish the controller here (FIFO/quirk +
     * COMRESET link-up) so the caller's next MMIO read returns real data. Only on the wake
     * transition, so healthy I/O stays on the fast path. The mount path is task level, so
     * sil_hc_init's Delay-based link-up is safe. */
    if (woke) {
        sil_delay_ms(10);            /* PCI D3hot->D0 recovery before any MMIO */
        (void)sil_hc_init(&gSil);    /* reset + SATA link-up (re-reads DET, clears SError) */
        gSil.reinitCount++;
    }
    return cmd;
}

/* v57 (M6.2c): pure config-space snapshot — read Command(0x04), BAR5(0x24) and PMCSR into
 * the snap* fields with config cycles ONLY. Config cycles reach the card even when its memory
 * decode is dead (or it is in D3), so this never bus-errors. The caller logs the snap* fields
 * to a flushed file BEFORE any MMIO-touching recovery, so the post-boot teardown state is
 * captured on disk even if a later MMIO read faults (crash-proof; no MacsBug needed). */
void sil_pci_snapshot(void)
{
    RegEntryIDPtr node = (RegEntryIDPtr)&gSil.node;
    UInt16 cmd = 0, pmcsr = 0;
    UInt32 bar = 0;
    if (!gSil.inited) return;
    (void)ExpMgrConfigReadWord(node, (LogicalAddress)kPCICommandReg, &cmd);
    (void)ExpMgrConfigReadLong(node, (LogicalAddress)kPCIBAR5Reg,    &bar);
    if (gSil.pmCap)
        (void)ExpMgrConfigReadWord(node,
                (LogicalAddress)(UInt32)(gSil.pmCap + kPCIPMCSROffset), &pmcsr);
    gSil.snapCmd   = cmd;
    gSil.snapBar   = bar;
    gSil.snapPmcsr = gSil.pmCap ? (UInt32)pmcsr : 0xFFFFFFFFUL;
    gSil.snapSeq++;
}

/* v57 (M6.2c): one-shot FULL recovery run once at the top of the post-boot mount NM, before
 * PBMountVol issues any read. Uses the snap* values captured by sil_pci_snapshot() (call it
 * first). Goes further than the per-read sil_pci_reassert in two ways that matter for the
 * NON-ACA teardown (ACA is removed, so this is the OS's own post-INIT-parade PCI/power/ATA
 * finalization disrupting our too-early INIT install):
 *   - it RE-MAPS the logical BAR from AAPL,address (sil_pci_reassert only ever restored the
 *     CONFIG BAR at 0x24; if the OS rebuilt our CPU-side memory window, the stale logical
 *     pointer is exactly what makes sil_r8 bus-error), and
 *   - it re-inits the controller UNCONDITIONALLY (not only on a D3->D0 wake).
 * Returns a findings bitmask so the caller can log what the teardown actually did:
 *   0x01 = card was power-managed (PMCSR state != D0)
 *   0x02 = Command decode bits (MemSpace|BusMaster) were cleared
 *   0x04 = BAR5 config value (0x24) differed from the INIT value
 *   0x08 = re-mapping the logical BAR changed the address (window was rebuilt) */
UInt32 sil_remount_recover(void)
{
    RegEntryIDPtr node = (RegEntryIDPtr)&gSil.node;
    volatile void *oldBar = gSil.bar5;
    UInt32 findings = 0;
    if (!gSil.inited) return 0;

    if (gSil.pmCap && gSil.snapPmcsr != 0xFFFFFFFFUL
        && (gSil.snapPmcsr & kPCIPMCSRStateMask) != 0) findings |= 0x01;
    if ((gSil.snapCmd & (kPCICmdMemSpace | kPCICmdBusMaster))
        != (kPCICmdMemSpace | kPCICmdBusMaster)) findings |= 0x02;
    if (gSil.bar5cfg && gSil.snapBar != gSil.bar5cfg) findings |= 0x04;

    /* 1. wake to D0 first — a card in D3 responds ONLY to config cycles; re-enabling the
     *    Command MemSpace bit does nothing until it is back in D0. */
    if (findings & 0x01) {
        (void)ExpMgrConfigWriteWord(node,
                (LogicalAddress)(UInt32)(gSil.pmCap + kPCIPMCSROffset),
                (UInt16)(gSil.snapPmcsr & ~kPCIPMCSRStateMask));
        sil_delay_ms(10);                    /* PCI D3hot->D0 recovery before any MMIO */
    }
    /* 2. restore the config BAR + decode enables (config writes work pre-decode). */
    if (findings & 0x04)
        (void)ExpMgrConfigWriteLong(node, (LogicalAddress)kPCIBAR5Reg, gSil.bar5cfg);
    if (findings & 0x02)
        (void)ExpMgrConfigWriteWord(node, (LogicalAddress)kPCICommandReg,
                (UInt16)(gSil.snapCmd | kPCICmdMemSpace | kPCICmdBusMaster));
    /* 3. RE-MAP the logical BAR (the new step): re-fetch AAPL,address in case the OS rebuilt
     *    our memory window post-INIT. No MMIO — registry reads only. */
    (void)map_bar5(&gSil, node);
    if (gSil.bar5 != oldBar) findings |= 0x08;
    /* 4. re-establish the controller (FIFO/quirk + SATA link-up). FIRST MMIO happens here;
     *    the caller has already flushed the snapshot diagnostic, so a fault here still leaves
     *    the evidence on disk. */
    (void)sil_hc_init(&gSil);
    gSil.reinitCount++;
    return findings;
}

OSStatus sil_os_initialize(void *initInfo)
{
    DriverInitInfoPtr info = (DriverInitInfoPtr)initInfo;
    OSStatus err;

    if (info == NULL) return paramErr;
    err = sil_bringup(&info->deviceEntry);       /* enable + map + PRD pool */
    if (err != noErr) return err;
    err = sil_hc_init(&gSil);                     /* reset + SATA link-up    */
    if (err != noErr) return err;
    return sil_disk_scan_and_add(info->refNum);  /* AddDrive HFS partitions */
}

/* ═══════════════════════════════════════════════════════════════════════════════════════ *
 * v71 — THE DCE DISPATCH FIX: make our parcel-claimed unit-table entry OPENABLE.
 *
 * THE BUG (v64/v69 on hardware): opening the ROM-claimed driver -- whether by the OS expert
 * auto-open (flags 0x02) or explicitly via OpenInstalledDriver -- died with a PowerPC unmapped
 * memory exception, branching through a wild pointer (v69: PC=0x9141003C, dCtlWindow read back
 * as 0xFFFFFFFF). That address is in no part of our PEF, so the OS never reached our code.
 *
 * THE MECHANISM (root-caused by the sibling USB2 project, builds h87-h91, which hit the IDENTICAL
 * crash via Apple System Profiler -- ASP walks the unit table and _Open's EVERY driver):
 *   The USL's PARCEL machinery creates a claimed native driver's unit-table entry with a
 *   NEVER-FINISHED dispatch chain:  DCE -> (+0x1E dCtlWindow) -> RoutineDescriptor -> TVector
 *   whose code word is garbage. The Toolbox open path does, in effect,
 *        CallUniversalProc(*(DCE + 0x1E), procInfo 0xFFF1, ...)
 *   and so branches through whatever that unfinished chain holds. The ROM's OWN driver installer
 *   fills the field with NewRoutineDescriptor(DoDriverIO, 0xFFF1, kPowerPCISA); the parcel path
 *   never does. Apple's own parcel ndrvs survive only because their clients open them at boot.
 *   ★ VERIFIED BYTE-EXACT AGAINST OUR OWN CRASH (2026-08-13): USB2's ROM anchor for the open
 *   path's read of DCE+0x1E is MacROM base+0x18B598 = 0xFFD8B598, which is precisely the `bl`
 *   we disassembled from the v69 MacsBug photo (DriverLoaderLib code base 0xFFD8B230 + 0x368),
 *   with LR 0xFFD8B59C matching the photo to the byte. Two independent derivations, one bug.
 *
 * THE FIX: plant our own RoutineDescriptor for DoDriverIO in that slot, UNCONDITIONALLY.
 *   ⚠ DO NOT "VALIDATE THEN REPAIR". USB2 burned three hardware runs learning this: h87 assumed
 *   the field was empty (it held a real RD); h88 checked the RD's 0xAAFE magic (magic was fine,
 *   left it alone, still crashed); h89 checked the descriptor's target was a plausible pointer
 *   (it was -- and it pointed at the very TVector whose garbage code word became the faulting PC).
 *   Each check was one level too shallow. Nothing has EVER successfully dispatched through a
 *   parcel-claimed entry, so there is nothing to preserve: log the old chain and replace it.
 *   The old RD is deliberately leaked (its allocator is unknown).
 *
 * WHY THIS MATTERS EVEN IF WE MOUNT BY ANOTHER ROUTE: any ROM parcel we ship is walked and opened
 * by ASP; an unfixed entry crashes ASP exactly as USB2's did. This is mandatory for a shipping
 * parcel, not merely a route to our own I/O.
 * ═══════════════════════════════════════════════════════════════════════════════════════ */

/* ⚠ DRIVER-ONLY. The probe/host APP compiles this file too (for sil_find_node, the bring-up, the DMA
 * helpers) but NOT sil3512_driver.c, so DoDriverIO does not exist there. More importantly the fix would
 * be MEANINGLESS in an app: an app has no unit-table entry of its own to repair, and planting a
 * RoutineDescriptor that points into an application heap is the exact dangling-UPP hazard the system-zone
 * allocation below exists to avoid. So in host-app builds these become no-ops and sil_os_init_stash's
 * calls harmlessly do nothing. */
/* ═══ v72 — THE REPAIR MOVES OUT OF THE DRIVER ═══════════════════════════════════════════════
 * v71 ran on hardware and proved the fix was CORRECT BUT UNREACHABLE. The probe log showed two
 * different bindings for the same driver:
 *   · the NODE's binding (GetDriverForDevice) is HEALTHY -- fragMain 0x01CE87D0 -> {code 0x001246DC,
 *     TOC 0x01CE880C}, and 0x1246DC lies inside our PEF (loaded at driver-ptr 0x00124660).
 *   · the UNIT-TABLE entry (refNum -52, name 'SiI3512SATA', openCount 0) has fragMain 0x00211340 ->
 *     {code 0x00000080, TOC 0x00211390}, which points into property-name STRING data, not code.
 *     Branching through it gives PC=0x80 / TOC=0x00211390 -- exactly the v71 crash, both registers.
 * Because the Device Manager dispatches EVERY command through that broken fragMain, our kInitialize
 * is never delivered, so the in-driver repair never executes and the chain it exists to repair stays
 * broken. A perfect circle (and USB2's n0 finding -- "total commands 0, every boot ever" -- on our
 * hardware; USB2 escaped only because the USB Expert calls its exported dispatch table directly,
 * which a plain 'ndrv' does not have).
 * ⇒ SO THE WALK IS NOW SHARED AND TAKES ITS TARGET AS A PARAMETER. The driver passes its own
 * DoDriverIO (self-healing, if anything ever does dispatch to us); the APP passes the HEALTHY
 * fragMain it just got from GetDriverForDevice -- and the app's code definitely runs, which is what
 * breaks the circle. ════════════════════════════════════════════════════════════════════════ */

/* Plausibility gate for every pointer we chase. Deliberately narrow: RAM only. A wild value
 * (0, 0xFFFFFFFF, unaligned, MMIO/ROM space) must never be dereferenced -- we are repairing a
 * crash, not reproducing it. */
static int sil_dce_ptr_ok(UInt32 a) { return a >= 0x1000UL && a < 0x60000000UL && (a & 1) == 0; }

/* Walk the unit table, find EVERY entry whose driver name is ours, and point its dCtlWindow at a
 * RoutineDescriptor wrapping `tvector`. Returns the number of entries patched; fills *out if given.
 * Compiled into BOTH the driver and the host app -- one implementation, so the two can never drift. */
int sil_dce_plant(void *tvector, sil_dce_result *out)
{
    void **utab; int n, i, found = 0, planted = 0;
    UInt32 firstDce = 0, before = 0, after = 0;

    if (out) { out->found = 0; out->planted = 0; out->dce = 0; out->before = 0; out->after = 0; }
    if (!sil_dce_ptr_ok((UInt32)tvector)) return 0;      /* refuse to plant a bad target */

    utab = *(void ** volatile *)0x011CUL;                /* UTableBase  */
    n    = (int)*(volatile short *)0x01D2UL;             /* UnitNtryCnt */
    if (!sil_dce_ptr_ok((UInt32)utab) || n <= 0 || n > 1024) return 0;

    for (i = 0; i < n; i++) {
        void *dceh, *dce; unsigned char *drvr, *p; UInt32 v;

        dceh = utab[i];
        if (!sil_dce_ptr_ok((UInt32)dceh)) continue;
        dce = *(void * volatile *)dceh;                  /* the unit table holds DCtlHandles */
        if (!sil_dce_ptr_ok((UInt32)dce)) continue;
        drvr = *(unsigned char * volatile *)dce;         /* dCtlDriver +0x00 -> DRVR header */
        if (!sil_dce_ptr_ok((UInt32)drvr)) continue;

        /* Pascal driver name at header+0x12. The v71 log confirmed this on hardware: dCtlDriver+0x12
         * read 0x0B followed by "SiI3512SATA" -- exactly these bytes. */
        if (drvr[0x12] != 11 ||
            drvr[0x13] != 'S' || drvr[0x14] != 'i' || drvr[0x15] != 'I' || drvr[0x16] != '3' ||
            drvr[0x17] != '5' || drvr[0x18] != '1' || drvr[0x19] != '2' || drvr[0x1A] != 'S' ||
            drvr[0x1B] != 'A' || drvr[0x1C] != 'T' || drvr[0x1D] != 'A') continue;
        found++;

        p = (unsigned char *)dce + 0x1E;                 /* dCtlWindow -- the open path's UPP slot */
        v = ((UInt32)p[0] << 24) | ((UInt32)p[1] << 16) | ((UInt32)p[2] << 8) | (UInt32)p[3];
        if (!firstDce) { firstDce = (UInt32)dce; before = v; }

        {   THz oldZone = GetZone();
            UniversalProcPtr upp;
            /* SYSTEM ZONE is mandatory. When the APP plants this, the app then QUITS -- an RD in an
             * application heap would dangle the instant it does, and the driver stays installed. */
            SetZone(SystemZone());
            upp = NewRoutineDescriptor((ProcPtr)tvector, 0x0000FFF1UL, kPowerPCISA);
            SetZone(oldZone);
            if (!upp) continue;
            v = (UInt32)upp;
            /* Byte math, not a struct store: Toolbox structures are mac68k-aligned. */
            p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16);
            p[2] = (unsigned char)(v >> 8);  p[3] = (unsigned char)v;
            planted++;
            if (!after) after = v;
        }
        /* No break: patch EVERY matching entry, not just the first. */
    }
    if (out) { out->found = found; out->planted = planted;
               out->dce = firstDce; out->before = before; out->after = after; }
    return planted;
}

#ifdef SIL_HOST_APP
void sil_os_fix_native_dce(void) { }
void sil_dce_arm_retry(void)     { }
#else

/* Our driver's unified entry point (sil3512_driver.c). Declared with the same opaque-pointer
 * ABI that file uses, so taking its address here is exact. */
extern OSStatus DoDriverIO(void *spaceID, void *cmdID, void *contents,
                           UInt32 code, UInt32 kind);

/* A REPORTING CHANNEL THAT CANNOT BE SILENCED. The driver log goes quiet at the end of
 * kInitialize (gLogQuiet) and the mount log only opens around PBMountVol, so a fix that lands
 * post-boot would be invisible in both -- and "an instrument that cannot report is how a miss
 * hides" (USB2 h87 lost a run exactly that way). Bounded by construction: a handful of lines,
 * once per boot, never from an interrupt and never from inside a File Manager call chain. */
/* ⚠ BOOT SAFETY -- the invariant that made v65/v69 boot to a stable desktop is that the
 * ROM-claimed driver's kInitialize does NOTHING risky: no hardware, no Delay, no DMA, and no
 * File Manager. kInitialize runs at EARLY boot, before the File Manager is up at top level.
 * So the kInitialize pass of the DCE fix runs SILENT: gDceMayLog stays 0 until the post-boot
 * NM response sets it, which is the same "the File Manager is ready now" moment sil3512_disk.c
 * already relies on to mount. A log line is not worth reintroducing a boot hang.
 * ⇒ CONSEQUENCE FOR READING A RUN: if "SiI3512 DCE Log" does not exist at all after a boot,
 * the post-boot NM never fired (NMInstall failed at kInitialize) -- that absence is itself the
 * diagnosis, not a missing instrument. */
#ifndef SIL_LOG_LEVEL
#define SIL_LOG_LEVEL 2        /* default = full; the build sets it (see CMakeLists) */
#endif
static int gDceMayLog = 0;
static short gXLog = 0, gXVol = 0;
static void XWrite(const char *s)
{
    /* v71: this is the "!!" findings channel -- level 1 and up. It is what documents whether the
     * DCE fix landed, so it must be present in a LEVEL 1 diagnostic build: USB2's h87 miss hid
     * precisely because it reported into a level-0 log ("an instrument that cannot report is how a
     * miss hides"). Bounded by construction: a handful of lines, once per boot. */
#if SIL_LOG_LEVEL >= 1
    long n = 0, one = 1, d; char cr = '\r'; FSSpec sp;
    if (!gDceMayLog) return;
    if (!gXLog) {
        if (FindFolder(kOnSystemDisk, kSystemFolderType, kDontCreateFolder, &gXVol, &d) != noErr) return;
        if (FSMakeFSSpec(gXVol, d, "\pSiI3512 DCE Log", &sp) == noErr) FSpDelete(&sp);
        if (FSpCreate(&sp, 'ttxt', 'TEXT', smSystemScript) != noErr) return;
        if (FSpOpenDF(&sp, fsRdWrPerm, &gXLog) != noErr) { gXLog = 0; return; }
    }
    if (gXLog) { while (s[n]) n++; (void)FSWrite(gXLog, &n, (Ptr)s);
        (void)FSWrite(gXLog, &one, (Ptr)&cr); (void)FlushVol(NULL, gXVol); }
#else
    (void)s;
#endif
}
static void XWriteX(const char *label, unsigned long v)
{
    char b[112]; int i = 0, j; static const char hx[] = "0123456789ABCDEF";
    while (label[i] && i < 88) { b[i] = label[i]; i++; }
    b[i++] = ' '; b[i++] = '0'; b[i++] = 'x';
    for (j = 28; j >= 0; j -= 4) b[i++] = hx[(v >> j) & 0xF];
    b[i] = 0; XWrite(b);
}

static int gDceDone = 0;   /* latches only on a successful plant, so a miss stays re-callable */

/* Driver-side wrapper: plant OUR OWN DoDriverIO. v71 proved this can only ever fire if something
 * has already dispatched a command to us -- which, with the unit entry broken, nothing can. It is
 * kept because it costs nothing and becomes a self-healing path the moment that changes (e.g. once
 * the app or an INIT has repaired the entry, a later reload fixes itself). The APP is now the
 * primary vehicle; see sil_dce_plant. */
void sil_os_fix_native_dce(void)
{
    sil_dce_result r;
    if (gDceDone) return;
    if (!sil_dce_plant((void *)DoDriverIO, &r)) {
        if (r.found == 0)
            XWrite("!! DCE pass found no SiI3512SATA unit entry yet -- expected at kInitialize; "
                   "the post-boot retry must catch it");
        else
            XWrite("!! DCE entry found but NewRoutineDescriptor failed -- entry left as found");
        return;
    }
    XWriteX("!! DCE found our unit entry; DCE", r.dce);
    XWriteX("!!   dCtlWindow (+0x1E) BEFORE -- the vector the open dies through", r.before);
    XWriteX("!!   dCtlWindow AFTER  -- DoDriverIO UPP planted (procInfo 0xFFF1, PowerPC)", r.after);
    gDceDone = 1;
    XWrite("!! DCE fix LANDED -- the claimed driver should now be openable (and ASP-safe)");
}

/* THE RETRY. USB2 h88 proved the kInitialize-time pass usually finds NOTHING, because the USL
 * registers the unit entry only AFTER kInitialize returns -- so a fix called once at init is a
 * fix that never lands. USB2 retried from its periodic task-level pump; we have no pump, so we
 * arm a Notification Manager request, which fires POST-BOOT at task level in the Finder's event
 * loop (the same vehicle sil3512_disk.c already uses to mount). It re-arms itself until the plant
 * succeeds. NMInstall only ENQUEUES, which is what makes arming it legal from kInitialize.
 * Its own NMRec, never shared with the mount NM or any user-facing alert. */
static NMRec gDceNM;
static short gDceNMArmed = 0;
static int   gDceTries   = 0;

static pascal void SilDceNMResp(NMRecPtr nmReqPtr)
{
    (void)nmReqPtr;
    gDceNMArmed = 0;
    /* We are now post-boot at task level in the Finder's event loop: the File Manager is up, so
     * the fix may report from here on. Everything the silent kInitialize pass did is re-derived
     * (the walk is idempotent), so nothing is lost by having stayed quiet at boot. */
    gDceMayLog = 1;
    { char b[64]; int i = 0; const char *s = "!! DCE post-boot retry fired, attempt ";
      while (s[i] && i < 48) { b[i] = s[i]; i++; }
      b[i++] = (char)('0' + ((gDceTries + 1) % 10)); b[i] = 0; XWrite(b); }
    sil_os_fix_native_dce();
    /* Re-arm while it has not landed, up to a bound. A retry that could loop forever would be a
     * permanent task-level tax on the Finder -- exactly the starvation USB2 spent twenty builds on. */
    if (!gDceDone && ++gDceTries < 8) sil_dce_arm_retry();
    else if (!gDceDone) XWrite("!! DCE fix never landed after 8 post-boot attempts -- entry absent?");
}

void sil_dce_arm_retry(void)
{
    if (gDceDone || gDceNMArmed) return;
    { UInt8 *q = (UInt8 *)&gDceNM; long i; for (i = 0; i < (long)sizeof(gDceNM); i++) q[i] = 0; }
    gDceNM.qType   = nmType;
    gDceNM.nmMark  = 0;
    gDceNM.nmIcon  = NULL;
    gDceNM.nmSound = NULL;
    gDceNM.nmStr   = NULL;                 /* no alert, no sound: a pure task-level trampoline */
    gDceNM.nmResp  = NewNMUPP(SilDceNMResp);
    gDceNM.nmRefCon = 0;
    if (gDceNM.nmResp && NMInstall(&gDceNM) == noErr) gDceNMArmed = 1;
}
#endif /* SIL_HOST_APP */

/* v69: ROM-CLAIM model. When claimed from the ROM parcel, kInitialize runs at EARLY boot, where
 * the full bring-up hangs (v63: Delay()/DMA before the timer + DMA services are up). So the ROM
 * driver splits it: kInitialize only STASHES the DriverInitInfo (node + refNum) and returns noErr
 * (boot-safe -- no hardware, no Delay, no DMA -- this is what let v65 boot to a stable desktop);
 * the real bring-up + AddDrive runs in kOpen (sil_os_open_bringup), which fires POST-boot when an
 * app OpenInstalledDriver's the claimed driver -- a settled, timers-up, DMA-up context. */
static RegEntryID gInitNode;
static int        gInitNodeOK = 0;   /* v73: the stashed node is a real RegistryEntryIDCopy */
static short      gInitRefNum = 0;
static int        gBroughtUp  = 0;
OSStatus sil_os_init_stash(void *initInfo)
{
    DriverInitInfoPtr info = (DriverInitInfoPtr)initInfo;
    if (info == NULL) return paramErr;
    /* ★★★ v73 — THE v72 FAILURE, FIXED. v72 got all the way into our kOpen (first time ever) and
     * returned -2538 = nrInvalidNodeErr from sil_bringup's very first ExpMgrConfigReadWord. Cause:
     * this line used to be `gInitNode = info->deviceEntry;` -- a BITWISE STRUCT COPY of a RegEntryID.
     * A RegEntryID is an opaque handle, not a value: Apple's own OHCI UIM does RegistryEntryIDCopy
     * into its soft state (our M2-GLUE-SPEC RE recorded exactly that and we did not follow it), and a
     * raw copy does not stay valid between kInitialize and a later kOpen.
     * gInitNodeOK gates the stashed copy so kOpen can tell "never stashed" from "stashed and stale". */
    RegistryEntryIDInit(&gInitNode);
    gInitNodeOK = (RegistryEntryIDCopy(&info->deviceEntry, &gInitNode) == noErr);
    gInitRefNum = info->refNum;
    gBroughtUp  = 0;
    /* v71: finish our unit-table entry's dispatch chain so the driver can be OPENED at all
     * (see the long note at sil_os_fix_native_dce). Touches no hardware, no Delay, no DMA, no
     * File Manager -- so it does not violate the v69 boot-safe kInitialize invariant. Called
     * here AND retried from a post-boot NM, because the USL registers the unit entry AFTER
     * kInitialize returns and this early call therefore usually finds nothing (USB2 h87/h88). */
    sil_os_fix_native_dce();
    sil_dce_arm_retry();
    /* v72: publish a marker so "did kInitialize ever run?" is DIRECTLY observable. v71 had to infer
     * it from openCount=0 plus the absence of two log files, which left the answer ambiguous for a
     * whole hardware cycle. Gestalt is memory-only -- no File Manager, no hardware, no Delay -- so it
     * does not breach the boot-safe kInitialize invariant, and a failure here cannot propagate.
     * The VALUE is a running count, so a second load is visible as well as a first. */
    { long v = 0;
      if (Gestalt(kSilInitGestalt, &v) == noErr) (void)ReplaceGestaltValue(kSilInitGestalt, v + 1);
      else                                       (void)NewGestaltValue(kSilInitGestalt, 1); }
    return noErr;
}
/* v73: a memory-only progress beacon for kOpen. v72's bring-up failed at its FIRST call and produced
 * NO log at all (the driver log is opened later, inside sil_disk_scan_and_add), so the only evidence
 * was OpenInstalledDriver's return code. Gestalt costs nothing, needs no File Manager, and survives a
 * failure that writes nothing: value = (step << 16) | (err & 0xFFFF). */
static void sil_open_beacon(long step, OSStatus err)
{
    long v = (step << 16) | ((long)err & 0xFFFFL), cur = 0;
    if (Gestalt(kSilOpenGestalt, &cur) == noErr) (void)ReplaceGestaltValue(kSilOpenGestalt, v);
    else                                         (void)NewGestaltValue(kSilOpenGestalt, v);
}

OSStatus sil_os_open_bringup(void *openPB)
{
    OSStatus err;
    short ref = 0;
    if (gBroughtUp) return noErr;                 /* bring up + AddDrive exactly once */
    sil_open_beacon(1, 0);                        /* kOpen entered */

    err = gInitNodeOK ? sil_bringup(&gInitNode) : nrInvalidNodeErr;
    if (err != noErr) {
        /* ★ v73 FALLBACK. If the stashed node is unusable for ANY reason, re-find the card from
         * scratch. sil_find_node is the most-exercised routine in this project -- the probe app calls
         * it on every single run -- so it is a far safer source of truth than a node handle carried
         * across the gap between kInitialize and a later kOpen. Cheap, and it makes the driver
         * independent of how well the stash survived. */
        RegEntryID fresh;
        sil_open_beacon(2, err);                  /* stashed node rejected; trying a fresh find */
        RegistryEntryIDInit(&fresh);
        if (sil_find_node(&fresh) == noErr) {
            err = sil_bringup(&fresh);
            if (err == noErr) {                   /* keep the good one for later re-asserts */
                RegistryEntryIDInit(&gInitNode);
                gInitNodeOK = (RegistryEntryIDCopy(&fresh, &gInitNode) == noErr);
            }
        }
        if (err != noErr) { sil_open_beacon(3, err); return err; }
    }
    sil_open_beacon(4, 0);                        /* PCI enabled + BAR5 mapped */

    err = sil_hc_init(&gSil);                     /* reset + SATA link-up    */
    if (err != noErr) { sil_open_beacon(5, err); return err; }
    sil_open_beacon(6, 0);                        /* controller up, link established */

    /* ★★★ v74 — THE TRUE refNum. The v73 driver log's one line ended "refNum=0": the USL passes NO
     * refNum in DriverInitInfo at kInitialize (it registers the unit entry only AFTER init returns --
     * USB2 h88), so the stash held 0 and AddDrive bound the drive to refNum 0, invisible to the app's
     * dQRefNum==claimed filter and useless to the File Manager. The authoritative source is the OPEN
     * COMMAND'S OWN PARAM BLOCK: the Device Manager fills ioParam.ioRefNum with the refNum being
     * opened. (Verified against my own OpenInstalledDriver disassembly: the PB sits at r1+0x3C and the
     * refNum is stored at r1+0x54 = PB+0x18 = ioParam.ioRefNum.) Fall back to the node's 'driver-ref'
     * property, then the stash; a driver refNum is ALWAYS negative, so >=0 = implausible. */
    if (openPB) { short pr = ((ParmBlkPtr)openPB)->ioParam.ioRefNum; if (pr < 0) ref = pr; }
    if (ref >= 0 && gInitNodeOK) {
        short drf = 0; RegPropertyValueSize sz = (RegPropertyValueSize)sizeof(short);
        if (RegistryPropertyGet(&gInitNode, "driver-ref", &drf, &sz) == noErr && drf < 0) ref = drf;
    }
    if (ref >= 0 && gInitRefNum < 0) ref = gInitRefNum;
    if (ref >= 0) { sil_open_beacon(8, ref); return paramErr; }   /* no plausible refNum anywhere */

    err = sil_disk_scan_and_add(ref);             /* AddDrive HFS partitions */
    if (err != noErr) { sil_open_beacon(7, err); return err; }
    gBroughtUp = 1;
    sil_open_beacon(9, sil_disk_drive_count());   /* fully up; err field = DRIVES ADDED */
    return noErr;
}

/* ---- M6.2a: boot-time self-install (no app) ---------------------------------------- *
 * The shippable "no app" path. The 68K INIT (resident/esata_init.c) loads our PEF
 * ('PPC ' 128) as a transient fragment and Mixed-Mode-calls InstallMe; InstallMe copies
 * the SAME PEF into the system heap and InstallDriverFromMemory's it, so the driver goes
 * RESIDENT in the Device Manager Unit Table (independent of the dying INIT). The installed
 * driver's DoDriverIO(kInitialize) then brings up the card + AddDrive's the HFS partition;
 * the OS's startup mount pass mounts the volume. Pattern proven by usb2-ehci R2b-3
 * [[reference_os9_init_resident_driver]]. Requires Audio CD Access disabled (ship caveat). */
static short gILog = 0;
static void ILog(const char *s)
{
    /* v71: the INIT-vehicle install narrative -- level 1 and up. It runs at INIT time (before the
     * Finder exists) so it cannot stall a mount, but it is still synchronous File Manager work and
     * has no place in a shipping build. USB2 measured ~520 log lines written before the Finder even
     * appears, which the user experienced as slow extension loading. */
#if SIL_LOG_LEVEL >= 1
    long n = 0, one = 1; char cr = '\r'; FSSpec sp;
    if (!gILog) {
        if (FSMakeFSSpec(0, 0, "\pSiI3512 InstallMe Log", &sp) == noErr) (void)FSpDelete(&sp);
        if (FSpCreate(&sp, 'ttxt', 'TEXT', 0) == noErr) (void)FSpOpenDF(&sp, fsRdWrPerm, &gILog);
    }
    if (gILog) { while (s[n]) n++; (void)FSWrite(gILog, &n, (Ptr)s);
        (void)FSWrite(gILog, &one, (Ptr)&cr); (void)FlushVol(0, 0); }
#else
    (void)s;
#endif
}
static void ILogX(const char *label, long v)
{
    char b[96]; int i = 0, j; static const char hx[] = "0123456789ABCDEF";
    while (label[i] && i < 72) { b[i] = label[i]; i++; }
    b[i++] = ' '; b[i++] = '0'; b[i++] = 'x';
    for (j = 28; j >= 0; j -= 4) b[i++] = hx[((unsigned long)v >> j) & 0xF];
    b[i] = 0; ILog(b);
}

void InstallMe(void)
{
    Handle h; Ptr img; Size sz; RegEntryID node; DriverRefNum ref = 0; OSErr err, ne;
    ILog("=== SiI3512 InstallMe (PPC, at INIT): installing resident driver ===");
    h = Get1Resource('PPC ', 128);
    if (h == NULL) { ILog("  Get1Resource('PPC ',128) == NULL"); return; }
    sz = GetHandleSize(h);
    ILogX("  PEF size", (long)sz);
    img = NewPtrSys(sz);
    if (img == NULL) { ILog("  NewPtrSys FAILED (system heap)"); return; }
    HLock(h); BlockMoveData(*h, img, sz); HUnlock(h);
    ne = (OSErr)sil_find_node(&node);
    ILogX("  sil_find_node err (0=found)", (long)ne);
    if (ne != noErr) { ILog("  SiI3512 node NOT found; abort"); return; }
    err = InstallDriverFromMemory(img, (long)sz, "\pSiI3512disk", &node, 48, 127, &ref);
    ILogX("  InstallDriverFromMemory err (0=ok)", (long)err);
    ILogX("  driver refNum", (long)ref);
    ILog("=== InstallMe done (bring-up + AddDrive: see 'SiI3512 Driver Log') ===");
}

/*
 * Walk the Name Registry for the SiI3512's device node, matching by PCI
 * vendor/device ID (0x1095 / 0x3512) rather than by name — the LaCie card's
 * existing Sunrich FCode names the node "SunrichSATA3512", not "pci1095,3512",
 * so an ID match is the robust way to find it. outNode is a RegEntryIDPtr.
 */
OSStatus sil_find_node(void *outNode)
{
    RegEntryIter cookie;
    RegEntryID entry;
    Boolean done = false, first = true;
    OSStatus err;

    err = RegistryEntryIterateCreate(&cookie);
    if (err != noErr) return err;

    /* First call establishes the descendant walk; kRegIterContinue advances it.
     * (Passing kRegIterDescendants every call only returns the top-level roots.) */
    while (1) {
        UInt32 vid = 0, did = 0;
        RegPropertyValueSize sz;

        err = RegistryEntryIterate(&cookie,
                                   first ? kRegIterDescendants : kRegIterContinue,
                                   &entry, &done);
        first = false;
        if (err != noErr || done) break;

        sz = sizeof(vid);
        if (RegistryPropertyGet(&entry, "vendor-id", &vid, &sz) != noErr) continue;
        if ((vid & 0xFFFF) != 0x1095) continue;
        sz = sizeof(did);
        if (RegistryPropertyGet(&entry, "device-id", &did, &sz) != noErr) continue;
        if ((did & 0xFFFF) != 0x3512) continue;

        *(RegEntryID *)outNode = entry;              /* match */
        RegistryEntryIterateDispose(&cookie);
        return noErr;
    }
    RegistryEntryIterateDispose(&cookie);
    return -1;                                       /* not found */
}

OSStatus sil_os_open(void)
{
    if (!gSil.inited) return paramErr;
    /* register the SCSI Manager 4.3 HBA/SIM so the present ports appear as SCSI
     * targets; IDENTIFY per port happens inside registration. */
    if (!gSil.opened) {
        OSStatus err = sil_scsi_register();
        if (err != noErr) return err;
        gSil.opened = 1;
    }
    return noErr;
}

/* ★★★★★ v108 -- QUIESCE THE CARD AND RELEASE THE LOG FILE. kCloseCommand used to answer plain noErr
 * without calling anything, and kFinalize only cleared a flag, so a shutdown left the controller fully
 * live -- bus mastering enabled in the PCI command register, a PRD pointer still loaded, the engine
 * control registers as last written -- and left our log file OPEN on the boot volume the OS was in the
 * middle of unmounting. A card still able to bus-master across a reset is the landmine this project
 * already knows from the v76 unserviced-interrupt work; an open file on a volume being torn down is its
 * File-Manager equivalent.
 * ⚠ Done at kCLOSE, not only kFinalize: at shutdown the close is very likely the LAST command we ever
 * see, and whether kFinalize arrives at all is not ours to assume. The cost is that a close/reopen cycle
 * loses the log -- a diagnostic loss, never a crash -- and nothing in normal operation closes this
 * driver (unmounting a volume does not). */
static void sil_quiesce(void)
{
    int port;
    if (gSil.bar5 == 0) return;
    for (port = 0; port < SIL3512_N_PORTS; port++) {
        /* stop the bus-master engine on both control registers, then drop the IRQ/ERR latches */
        sil_w8(gSil.bar5, kSilPort[port].bmdma2, 0);
        sil_w8(gSil.bar5, kSilPort[port].bmdma + SIL_BMDMA_CMD, 0);
        sil_w8(gSil.bar5, kSilPort[port].bmdma + SIL_BMDMA_STATUS,
               (UInt8)(SIL_BMDMA_ERR | SIL_BMDMA_IRQ));
        sil_w32(gSil.bar5, kSilPort[port].sien, 0);      /* SATA-side interrupt enables off */
    }
}

OSStatus sil_os_close(void)
{
    gSil.opened = 0;
    sil_quiesce();
    sil_disk_shutdown();          /* close the log BEFORE the boot volume goes away */
    return noErr;
}

OSStatus sil_os_finalize(void)
{
    gSil.inited = 0;              /* every later disk_io returns offLinErr without touching MMIO */
    sil_quiesce();
    sil_disk_shutdown();          /* idempotent */
    return noErr;
}
