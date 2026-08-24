/* sil_census_app.c -- READ THE LIVE I/O CENSUS OUT OF A RUNNING SiI3512 DRIVER.
 *
 * ★★★★★ WHY THIS EXISTS. The entire speed investigation has been blind in the one place that
 * matters: what the FINDER actually asks the driver for. Every number we have was produced by a
 * measurement block inside kOpen, which chooses its own request sizes -- so "22 MB/s" described a
 * regime the Finder may never enter. The production counters existed, but the only two ways to read
 * them both cost a reboot:
 *   - the driver log, gated by gLogQuiet (a SAFETY gate: disk_io is reachable from the deferred path,
 *     so logging there is a File Manager call inside a File Manager call chain), and
 *   - sil_disk_shutdown's census, which needs kClose -- and sil3512_os.c says in as many words that
 *     "nothing in normal operation closes this driver (unmounting a volume does not)". Ejecting the
 *     disk could never have produced it; only a clean Shut Down / Restart reaches kClose, and by then
 *     you have to reboot again to read the file.
 * The driver ALREADY publishes both counter blocks as Gestalt selectors, refreshed on every single
 * op as pure memory stores:
 *     'Si3H' -> &gHealth      (SilHealth: ioOps, ioBlocks, lastNblk, pioFallbacks, levels, ...)
 *     'Si3W' -> &gCensusBlk[] (dmaRd, pioRd, dmaWr, pioWr, wedgeResets, dmaShorts, pioByLevel)
 * So the answer has been sitting in RAM the whole time. This app reads it. No reboot, no ROM.
 *
 * ⚠ THIS APP IS DELIBERATELY INERT. It links NO driver sources, touches NO MMIO, installs nothing,
 * opens no driver and mounts no volume -- two Gestalt reads and a pointer dereference behind a
 * plausibility gate. It cannot perturb the very traffic it is measuring, and it cannot break a
 * working mount. Running it is free; run it as often as you like.
 *
 * ⚠ THE COUNTERS ARE CUMULATIVE SINCE BOOT AND THERE IS NO RESET. The boot-time scan contributes a
 * handful of ops (v153b: dmaRd=6), which is noise against any real copy. To read a specific copy,
 * note the numbers before and subtract.
 *
 * HOW TO USE IT: copy a large file OFF the eSATA disk, then run this. The verdict block at the end
 * names which of the three candidate bottlenecks is actually firing.
 */
#include <Gestalt.h>
#include <Quickdraw.h>
#include <Fonts.h>
#include <Windows.h>
#include <Menus.h>
#include <TextEdit.h>
#include <Dialogs.h>
#include <Events.h>
#include <Files.h>
#include <Folders.h>
#include <Script.h>
#include <Resources.h>
#include <Devices.h>

#define kFontIDMonaco 4
#define SIL_CENSUS_VER "c14"

/* ★ MIRROR OF THE DRIVER'S HEALTH BLOCK -- sil3512_disk.c, the SilHealth typedef.
 * ⚠ KEEP IN SYNC, FIELD FOR FIELD. This is a raw cast over driver memory: one inserted field and
 * every value after it is silently wrong, which is worse than not reading it at all. Verified
 * field-for-field against sil3512_disk.c:433-466 at v153. The magic is checked before anything is
 * printed, and `ver` is PRINTED rather than gated on -- a version check that refuses a good read
 * costs the run for nothing, while a printed version lets the reader spot drift. */
#define SIL_HEALTH_MAGIC 0x53693348UL    /* 'Si3H' */
typedef struct {
    UInt32 magic, ver;
    UInt32 inIo, inIoMax, reentryRefused;
    UInt32 wedgeResets, dmaShorts, pioFallbacks, tfRefused, consecFail;
    UInt32 ioOps, ioBlocks, writeEnabled, usePio, maxSect;
    UInt32 lastLba, lastNblk, lastWasWrite, lastUsec;
    UInt32 subBlockReqs, unalignedReqs;
    UInt32 csCount;
    UInt32 lastCsKind[8];
    UInt32 lastCsP0[8];
    UInt32 execLevel, execLevelMax, nonTaskOps;
    UInt32 intTooBig;
    UInt32 rejReason, rejCount, rejLba, rejNblk, rejWasWrite;
    UInt32 deferQueued, deferBusyDrops;
} SilHealthMirror;

/* the gate the driver itself uses, and the chunk cap -- printed so the verdict can be read against
 * the build that produced it rather than against whatever the source says today */
/* c3 = the v160 shipping config: gate retired (65535), chunk = one staging buffer. */
#define kGateAsBuilt   65535UL
#define kChunkAsBuilt  24UL   /* v161 */
/* ★ c9 -- THE HIGHEST DRIVER THIS APP KNOWS HOW TO READ IN FULL. A v174 run was analysed from a
 * census produced by c6, which reads only 11 of the 19 published counters -- so the chunk-size table
 * the whole build existed to collect was silently absent, the data died with the reboot, and the run
 * was wasted. An old reader against a new driver must SAY it is under-reporting, not omit quietly. */
#define kCensusKnowsDriver 183UL

/* ★★★★★★★ c12 -- MIRROR OF THE v180 FAILURE BLOCK ('Si3F'). THE POINT OF THIS WHOLE BUILD.
 * For ~85 builds every run ended with one user-visible disk error and the sum total of our knowledge
 * about it was "rejCount=1 rejReason=10". The driver's only narrative channel on that path is
 * DWriteRaw, which gLogQuiet correctly suppresses (disk_io is reachable from the deferred path, so a
 * File Manager call there is a File Manager call inside a File Manager call). So the failure was never
 * hard to find -- it was structurally UNOBSERVED. v180 snapshots it in pure memory instead.
 * ⚠ Unlike SilHealthMirror below, this block is SELF-DESCRIBING: it carries its own magic AND its own
 * slot count, so this reader validates both before trusting a single field. That is deliberate --
 * the health mirror's "keep in sync field for field" hazard is exactly what a new block should avoid. */
#define SIL_FAILSNAP_MAGIC 0x53693346UL   /* 'Si3F' */
typedef struct {
    UInt32 seq, lba, nblk, isWrite, ok;
    UInt32 stage, execLevel, pioThisReq, opChunks, consecFail, shortsRun;
    UInt32 shortsTotal, wedgesTotal, pioFallbacksTotal;
    UInt32 hwValid, sstatus, serror, scontrol, bmStatus, bmdma2, fifoCfg;
    UInt32 failWhere, failStatus;   /* v181: WHICH wait refused, and the ATA status byte */
} SilFailSnapMirror;
typedef struct {
    UInt32 magic, count, nslots;
    SilFailSnapMirror snap[4];
} SilFailBlockMirror;

static void PCat(Str255 d, const char *s){ short l=d[0]; while(*s&&l<255)d[++l]=(unsigned char)*s++; d[0]=(unsigned char)l; }
static void PCatDec(Str255 d, long v){ char t[12]; short n=0; unsigned long u;
  if(v<0){ if(d[0]<255) d[++d[0]]='-'; u=(unsigned long)(-v); } else u=(unsigned long)v;
  if(!u){ PCat(d,"0"); return; } while(u){ t[n++]=(char)('0'+(u%10)); u/=10; }
  while(n>0&&d[0]<255) d[++d[0]]=t[--n]; }
static void PCatHex(Str255 d, unsigned long v, int digits){ static const char h[]="0123456789ABCDEF";
  int i; for(i=digits-1;i>=0;i--) if(d[0]<255) d[++d[0]]=(unsigned char)h[(v>>(i*4))&0xF]; }

static short gLogRef=0, gLogVol=0;
/* c12: raised from 120. The failure section adds up to ~12 lines per snapshot on top of the ~65 this
 * app already emitted, and Out() SILENTLY DROPS anything past the cap -- a truncated diagnostic that
 * looks complete is worse than one that admits it. */
static Str255 gLines[220]; static short gN=0;

static void LogOpen(void){ long dirID; FSSpec sp;
  if(FindFolder(kOnSystemDisk,kSystemFolderType,kDontCreateFolder,&gLogVol,&dirID)!=noErr) return;
  if(FSMakeFSSpec(gLogVol,dirID,"\pSiI3512 Census Log",&sp)==noErr) FSpDelete(&sp);
  if(FSpCreate(&sp,'ttxt','TEXT',smSystemScript)!=noErr) return;
  if(FSpOpenDF(&sp,fsRdWrPerm,&gLogRef)!=noErr) gLogRef=0; }
static void Out(Str255 s){
  if(gLogRef){ long len=s[0]; char cr='\r'; FSWrite(gLogRef,&len,&s[1]); len=1; FSWrite(gLogRef,&len,&cr); FlushVol(NULL,gLogVol); }
  if(gN<220){ BlockMoveData(s,gLines[gN],(long)s[0]+1); gN++; } }
static void Say(const char *s){ Str255 L; L[0]=0; PCat(L,s); Out(L); }
/* label + one unsigned decimal */
static void Say1(const char *s, unsigned long v){ Str255 L; L[0]=0; PCat(L,s); PCatDec(L,(long)v); Out(L); }

/* MemTop (0x0108) bounds the read so a stale or garbage Gestalt pointer can never bus-error. Same
 * gate the probe uses. A Gestalt value is just a long the driver wrote; if the driver is gone the
 * selector can survive with a dangling pointer, so this is not paranoia. */
#define kMemTop (*(volatile unsigned long*)0x0108L)
static int PlausibleRead(unsigned long p, long n){
  unsigned long top = kMemTop; if(top<0x00100000UL||top>0x80000000UL) top=0x80000000UL;
  if(!p || (p&3)) return 0;
  if(p>=0x00001000UL && (p+(unsigned long)n) <= top) return 1;
  return 0; }

int main(void)
{
    WindowPtr win; Rect bounds; EventRecord evt; short i,y;
    long hAddr=0, wAddr=0;
    SilHealthMirror *H = 0;
    volatile UInt32 *W = 0;
    UInt32 dmaRd=0,pioRd=0,dmaWr=0,pioWr=0,wedges=0,shorts=0,byLevel=0,latches=0;
    UInt32 remZero=0,remNonZero=0,remSum=0;
    UInt32 csChunks[4]={0,0,0,0}, csShorts[4]={0,0,0,0};
    UInt32 b2Ag=0,b2We=0,b2Ref=0,b2Nei=0,b2Act=0,b2Err=0,b2Sat=0,b2Bog=0;
    UInt32 dWait=0,dRes=0,dGave=0,dResSum=0,dResMax=0,dGaveSum=0;
    static const unsigned long kCSizes[4] = { 8, 12, 16, 24 };   /* v175: none above shipping */
    int haveH=0, haveW=0;

    InitGraf(&qd.thePort); InitFonts(); InitWindows(); InitMenus();
    TEInit(); InitDialogs(NULL); InitCursor();
    LogOpen();

    /* tall enough that the VERDICT is on screen without scrolling -- this app emits ~65 lines and a
     * verdict you have to open a log file to read is a verdict that gets skipped */
    bounds.left=8; bounds.top=40; bounds.right=8+660; bounds.bottom=40+700;
    win=NewWindow(NULL,&bounds,"\pSiI3512 I/O Census " SIL_CENSUS_VER " - live production counters, read-only",
                  true,documentProc,(WindowPtr)-1L,false,0);
    if(win){ SetPort((GrafPtr)win); TextFont(kFontIDMonaco); TextSize(9); }

    Say("=== SiI3512 LIVE I/O CENSUS " SIL_CENSUS_VER " (read-only; no MMIO, no install, no mount) ===");
    Say("  Counters are CUMULATIVE SINCE BOOT. Boot scan contributes ~6 reads; a real copy dwarfs it.");
    Say("");

    /* ---- 'Si3H': the health block, refreshed on EVERY op ---- */
    if (Gestalt('Si3H', &hAddr) != noErr || hAddr == 0) {
        Say("!! Gestalt('Si3H') ABSENT.");
        Say("   Either the driver never brought up this boot, or it predates v104.");
        Say("   Check 'SiI3512 Driver Log' in the System Folder for a bring-up banner.");
    } else if (!PlausibleRead((unsigned long)hAddr, (long)sizeof(SilHealthMirror))) {
        Say("!! Gestalt('Si3H') points somewhere implausible -- refusing to dereference.");
    } else {
        H = (SilHealthMirror *)hAddr;
        if (H->magic != SIL_HEALTH_MAGIC) {
            Say("!! 'Si3H' magic mismatch -- layout is not the one this app mirrors. Not printing.");
            H = 0;
        } else haveH = 1;
    }

    /* ---- 'Si3W': the transport split ---- */
    if (Gestalt('Si3W', &wAddr) == noErr && wAddr != 0
        && PlausibleRead((unsigned long)wAddr, 33*4)) {
        W = (volatile UInt32 *)wAddr;
        dmaRd=W[0]; pioRd=W[1]; dmaWr=W[2]; pioWr=W[3]; wedges=W[4]; shorts=W[5]; byLevel=W[6];
        latches=W[7];   /* c5: v162+ publishes the blackout count here; 0 on older drivers */
        remZero=W[8]; remNonZero=W[9]; remSum=W[10];   /* c6: v167+ phantom-vs-real short split */
        { int cs; for (cs=0; cs<4; cs++) { csChunks[cs]=W[11+cs]; csShorts[cs]=W[15+cs]; } }
        b2Ag=W[19]; b2We=W[20]; b2Ref=W[21]; b2Nei=W[22];
        b2Act=W[23]; b2Err=W[24]; b2Sat=W[25]; b2Bog=W[26];   /* c10: v177+ bmdma2 agreement */
        dWait=W[27]; dRes=W[28]; dGave=W[29];
        dResSum=W[30]; dResMax=W[31]; dGaveSum=W[32];         /* c11: v178+ drain patience */
        haveW = 1;
    } else {
        Say("!! Gestalt('Si3W') absent or implausible -- no transport split available.");
    }

    if (haveH) {
        Str255 L;
        Say("--- driver identity ---");
        Say1("  driver version (SIL_DRIVER_VERNUM) = ", H->ver);
        /* ★ c8: a v174 run was analysed from a census file left over from the v173 boot -- the
         * numbers were byte-identical and only this version line gave it away. Say it loudly. */
        if (H->ver > kCensusKnowsDriver) {
            Say("!! THIS CENSUS APP IS OLDER THAN THE DRIVER. It can only read the counters it knows");
            Say("   about, so any newer measurement block is PUBLISHING DATA THIS LOG DOES NOT SHOW.");
            Say("   Use the census app staged alongside the ROM you booted, or the run is wasted.");
        }
        Say("  ^^ CHECK THIS AGAINST THE ROM YOU JUST BOOTED. If it does not match, this log is");
        Say("     STALE -- the app was not run this boot and every number below belongs to an");
        Say("     earlier one. Run the census AFTER the copy, on the SAME boot.");
        L[0]=0; PCat(L,"  health block @ 0x"); PCatHex(L,(unsigned long)hAddr,8); Out(L);
        Say("");
        Say("--- THE HEADLINE: WHAT SIZE DOES THE FILE MANAGER ACTUALLY ASK FOR? ---");
        Say1("  ioOps    (successful requests) = ", H->ioOps);
        Say1("  ioBlocks (512-byte blocks moved, successful ops only) = ", H->ioBlocks);
        if (H->ioOps > 0) {
            UInt32 avg = H->ioBlocks / H->ioOps;
            L[0]=0; PCat(L,"  ==> AVERAGE REQUEST = "); PCatDec(L,(long)avg);
            PCat(L," blocks ("); PCatDec(L,(long)(avg/2)); PCat(L," KB)"); Out(L);
            L[0]=0; PCat(L,"      the DMA request gate in this build admits <= ");
            PCatDec(L,(long)kGateAsBuilt); PCat(L," blocks"); Out(L);
            if (avg > kGateAsBuilt)
                Say("      *** THE AVERAGE REQUEST EXCEEDS THE GATE -- bulk I/O is PRIMARY PIO ***");
            else
                Say("      (average is inside the gate, so the gate alone does not explain slow bulk I/O)");
        } else Say("  (no successful ops recorded -- nothing has read this volume yet)");
        Say("");
        Say("--- the LAST request, in full ---");
        Say1("  lastNblk (blocks) = ", H->lastNblk);
        Say1("  lastLba           = ", H->lastLba);
        Say1("  lastWasWrite      = ", H->lastWasWrite);
        Say1("  lastUsec          = ", H->lastUsec);
        if (H->lastUsec > 0 && H->lastNblk > 0) {
            /* KB/s from blocks and microseconds. The obvious fold, blocks*500000/usec, overflows
             * UInt32 at ~8590 blocks (4 MB) -- and we do not yet know how big the Finder's requests
             * are, which is the entire point of this app, so the arithmetic must not assume they are
             * small. Divide FIRST: KB = blocks/2, ms = usec/1000, KB/s = KB*1000/ms. That overflows
             * only past 4 GB in one request. Sub-millisecond ops fall back to reporting usec alone
             * rather than dividing by a zeroed ms. */
            UInt32 kb = H->lastNblk / 2UL;
            if (H->lastUsec >= 1000UL) {
                L[0]=0; PCat(L,"  ==> that request ran at ");
                PCatDec(L,(long)((kb * 1000UL) / (H->lastUsec / 1000UL)));
                PCat(L," KB/s"); Out(L);
            } else {
                L[0]=0; PCat(L,"  ==> "); PCatDec(L,(long)kb);
                PCat(L," KB in under 1 ms (too short to rate meaningfully)"); Out(L);
            }
        }
        Say("");
        Say("--- is DMA being ATTEMPTED and FAILING? ---");
        Say1("  pioFallbacks (a DMA chunk gave up and PIO served it) = ", H->pioFallbacks);
        Say1("  dmaShorts    (the engine delivered fewer bytes than the PRD) = ", H->dmaShorts);
        Say1("  wedgeResets  = ", H->wedgeResets);
        Say1("  tfRefused    = ", H->tfRefused);
        Say1("  consecFail   = ", H->consecFail);
        Say("");
        Say("--- live configuration (what the driver is ACTUALLY set to right now) ---");
        Say1("  usePio (1 = master PIO override on) = ", H->usePio);
        Say1("  maxSect (the DMA CHUNK cap, in sectors) = ", H->maxSect);
        Say1("  writeEnabled = ", H->writeEnabled);
        Say("");
        Say("--- execution level (does the Finder's async I/O arrive below task level?) ---");
        Say1("  execLevel (last) = ", H->execLevel);
        Say1("  execLevelMax     = ", H->execLevelMax);
        Say1("  nonTaskOps       = ", H->nonTaskOps);
        Say1("  intTooBig (refused: too big for hw-interrupt level) = ", H->intTooBig);
        Say1("  deferQueued      = ", H->deferQueued);
        Say1("  deferBusyDrops   = ", H->deferBusyDrops);
        Say("");
        Say("--- shape of the traffic / anything refused ---");
        Say1("  subBlockReqs  = ", H->subBlockReqs);
        Say1("  unalignedReqs = ", H->unalignedReqs);
        Say1("  inIoMax (>1 proves concurrent entry) = ", H->inIoMax);
        Say1("  reentryRefused = ", H->reentryRefused);
        Say1("  rejCount  = ", H->rejCount);
        Say1("  rejReason = ", H->rejReason);
        Say("    (1 no-drive 2 media-absent 3 re-entry 4 int-too-big 5 sub-block 6 wr-prot");
        Say("     7 unaligned-wr 8 breaker 9 link-down 10 the transfer itself failed)");
        Say("");
    }

    if (haveW) {
        Str255 L;
        Say("--- TRANSPORT SPLIT ('Si3W') -- which path served each request ---");
        Say1("  reads  via DMA = ", dmaRd);
        Say1("  reads  via PIO = ", pioRd);
        Say1("  writes via DMA = ", dmaWr);
        Say1("  writes via PIO = ", pioWr);
        /* ⚠ c2: this counter is `gPioThisReq && gSilIntLevel != 0` in the driver -- PIO chosen BELOW
         * TASK LEVEL for ANY reason, the size gate included. It is NOT "forced purely by the level
         * rule"; the first census run mislabeled it that way and verdict (C) overstated the level rule
         * on a copy whose bulk requests were gate-blocked anyway. */
        Say1("  pioBelowTask (PIO chosen below task level, ANY reason incl. the size gate) = ", byLevel);
        Say1("  wedgeResets = ", wedges);
        Say1("  dmaShorts   = ", shorts);
        if (dmaRd + pioRd > 0) {
            L[0]=0; PCat(L,"  ==> "); PCatDec(L,(long)((dmaRd * 100UL) / (dmaRd + pioRd)));
            PCat(L,"% of READ requests took DMA"); Out(L);
        }
        /* ★ c5 -- THE GUARD'S COST, DIVIDED BY THE FAULT IT GUARDS. v161 read 99% DMA and still
         * ran at 8.4 MB/s because the short-latch blackout served 13,408 chunks by PIO for 44 real
         * shorts -- a 305x amplification that took hand arithmetic to see. Compute it here so the
         * next over-penalty is visible in the log itself. */
        Say1("  latch blackouts entered (v162+) = ", latches);
        /* ★ c6 -- THE QUESTION 30 BUILDS NEVER ASKED: were the shorts even REAL? bar5+0x24 is
         * (EOT<<31 | bytes-remaining). A short with byte-count ZERO means the PRD was EXHAUSTED --
         * every byte arrived and only the ACTIVE bit was stuck -- so the transfer was COMPLETE and we
         * discarded it. The PIO fallback then re-read identical bytes, which is why every oracle
         * reported mismatch=0 and nobody could tell the difference. */
        /* ★ c7 -- THE CHUNK-SIZE CURVE, MEASURED IN PRODUCTION (v174+). Every earlier size sweep ran
         * at kOpen on an IDLE bus and was void; this one rotates the command size per real Finder
         * request and attributes each short to the size that was live. Zeros on older drivers. */
        { int cs; unsigned long tot = 0;
          for (cs = 0; cs < 4; cs++) tot += csChunks[cs];
          if (tot > 0) {
            Say("--- CHUNK SIZE vs SHORT RATE, MEASURED UNDER REAL CONTENTION (v174+) ---");
            for (cs = 0; cs < 4; cs++) {
              L[0]=0; PCat(L,"  size="); PCatDec(L,(long)kCSizes[cs]); PCat(L," sect (");
              PCatDec(L,(long)(kCSizes[cs]/2)); PCat(L," KB)  chunks="); PCatDec(L,(long)csChunks[cs]);
              PCat(L,"  shorts="); PCatDec(L,(long)csShorts[cs]);
              if (csChunks[cs]) { PCat(L,"  rate="); PCatDec(L,(long)((csShorts[cs]*100UL)/csChunks[cs]));
                                  PCat(L,"%"); }
              Out(L);
            }
            Say("      LOWEST rate wins, but smaller sizes cost more commands per request --");
            Say("      pick the size whose rate x (exposure + per-command cost) is least.");
          } }
        /* ★ c10 -- THE PREREQUISITE FOR INTERRUPT-DRIVEN COMPLETION (v177+). sata_sil.c's ISR decides
         * a command is done from BMDMA2's COMPLETE bit; our polled path has always used the 8-bit SFF
         * status (IRQ set + ACTIVE clear). Before rebuilding the data path around an interrupt derived
         * from that bit, prove the two signals agree on real traffic. */
        if (b2Ag + b2We + b2Ref + b2Nei + b2Bog > 0) {
            Say("--- BMDMA2 vs OUR 8-BIT COMPLETION TEST (v177+, the interrupt prerequisite) ---");
            Say1("  BOTH say done (agree)                  = ", b2Ag);
            Say1("  only WE say done (ref bit absent)      = ", b2We);
            Say1("  only the REFERENCE says done           = ", b2Ref);
            Say1("  neither says done (a real short)       = ", b2Nei);
            Say1("  BMDMA2 ACTIVE still set at decision    = ", b2Act);
            Say1("  BMDMA2 PCI-bus ERROR seen              = ", b2Err);
            Say1("  BMDMA2 SATA_IRQ seen                   = ", b2Sat);
            Say1("  BMDMA2 read as 0xFFFFFFFF (card gone)  = ", b2Bog);
            if (b2Ref > 0) {
                Say("  ==> !! THE REFERENCE CALLS TRANSFERS DONE THAT WE CALL SHORT. Our 8-bit test has");
                Say("      been the weaker signal, and some 'truncation' may be detection error.");
            } else if (b2Ag > 0 && b2We == 0) {
                Say("  ==> the two signals AGREE on every completion: BMDMA2.COMPLETE is a sound basis");
                Say("      for interrupt-driven completion. Safe to proceed to installing the ISR.");
            } else if (b2We > 0) {
                Say("  ==> we call transfers done that the reference does not -- investigate BEFORE");
                Say("      trusting an interrupt derived from COMPLETE.");
            }
        }
        /* ★ c11 -- WAS PATIENCE CHEAPER THAN ABORTING? (v178+). v177 proved 99.7% of our "shorts"
         * had BMDMA2.COMPLETE set: the device was done and only our host engine was still draining.
         * v178 waits for those instead of aborting. Today an abort costs ~46 ms (30 detect + ~10
         * COMRESET + ~6 PIO) and yields 12 KB. Waiting is cheaper only if the drain finishes fast. */
        if (dWait > 0) {
            Say("--- STARVED-DRAIN PATIENCE (v178+): was waiting cheaper than aborting? ---");
            Say1("  transfers that entered the patience path = ", dWait);
            Say1("  ...and RESUMED (the engine finished)     = ", dRes);
            Say1("  ...and gave up after the full patience   = ", dGave);
            if (dRes) {
                Say1("  mean extra wait to resume (ms)           = ", dResSum / dRes);
                Say1("  worst extra wait to resume (ms)          = ", dResMax);
            }
            if (dGave) Say1("  mean wasted wait when it never resumed  = ", dGaveSum / dGave);
            if (dRes > dGave && dRes && (dResSum / dRes) < 40UL) {
                Say("  ==> PATIENCE WINS. Most starved drains finish, and in less than the ~46 ms an");
                Say("      abort costs. This is the fix: stop aborting nearly-finished transfers.");
            } else if (dGave >= dRes) {
                Say("  ==> PATIENCE LOSES. They mostly never resume, so aborting was right and the");
                Say("      truncation is real after all. Set gSilDrainPatienceUs back to 0.");
            } else {
                Say("  ==> MIXED: they resume but slowly. Compare the mean against ~46 ms and pick.");
            }
        }
        Say("--- WERE THE SHORTS REAL? (v167+) ---");
        Say1("  PHANTOM (byte-count was 0, data had all arrived) = ", remZero);
        Say1("  REAL    (bytes genuinely outstanding)            = ", remNonZero);
        if (remNonZero) Say1("    mean outstanding bytes on a REAL one = ", remSum / remNonZero);
        if (remZero + remNonZero > 0) {
            L[0]=0; PCat(L,"  ==> "); PCatDec(L,(long)((remZero * 100UL) / (remZero + remNonZero)));
            PCat(L,"% of shorts were PHANTOM"); Out(L);
            if (remZero > remNonZero) {
                Say("      A MAJORITY PHANTOM means the COMPLETION TEST is wrong, not the transfer:");
                Say("      complete on IRQ + bytes-left==0 regardless of ACTIVE, and the short tax goes.");
            } else if (remNonZero > 0) {
                Say("      Mostly REAL truncation -- the FIFO genuinely loses bytes; the fallback earns");
                Say("      its keep and the ceiling is a bus-bandwidth property, not a detection bug.");
            }
        }
        if (H && H->pioFallbacks > pioWr + shorts) {
            UInt32 latched = H->pioFallbacks - pioWr - shorts;
            L[0]=0; PCat(L,"  PIO chunks attributable to the BLACKOUT = "); PCatDec(L,(long)latched);
            PCat(L,"  (~"); PCatDec(L,(long)(latched * 12UL / 1024UL)); PCat(L," MB at PIO speed)"); Out(L);
            if (shorts) {
                L[0]=0; PCat(L,"  ==> GUARD AMPLIFICATION: "); PCatDec(L,(long)(latched / shorts));
                PCat(L,"x  (PIO chunks per real short -- large means the guard costs more"); Out(L);
                Say("      than the fault; see feedback_guards_must_not_latch)");
            }
        }
        Say("");
    }

    /* ★★★★★★★ c14 -- FIFO OCCUPANCY AT THE MOMENT OF A SHORT (v183+). THE MEASUREMENT THAT DECIDES
     * WHERE THE MISSING BYTES GO. Read this BEFORE the failure section on any run with shorts.
     * Context that makes the numbers mean something: the datasheet says register 0x40 bits[24:16] is a
     * live FIFO byte count where 0x100 = a FULL FIFO at 256 BYTES. Two hundred fifty-six. We push
     * 12,288-byte chunks through it, which is ~1.7 us of bus-grant tolerance at SATA-150. */
    if (haveW) {
        UInt32 fS=W[33], fSum=W[34], fMax=W[35], fMin=W[36], fFull=W[37], fEmpty=W[38];
        Say("");
        Say("=== FIFO OCCUPANCY AT THE SHORT (v183+; FIFO IS 256 BYTES TOTAL) ===");
        if (fS == 0) {
            Say("  no samples -- either no shorts occurred, or the driver predates v183.");
        } else {
            Say1("  shorts sampled              = ", fS);
            Say1("  mean FIFO bytes at short    = ", fSum / fS);
            Say1("  max                         = ", fMax);
            Say1("  min                         = ", fMin);
            Say1("  at/near FULL (>=224 bytes)  = ", fFull);
            Say1("  EMPTY (0 bytes)             = ", fEmpty);
            { Str255 L2; L2[0]=0; PCat(L2,"  ==> "); PCatDec(L2,(long)((fFull * 100UL) / fS));
              PCat(L2,"% at/near full, "); PCatDec(L2,(long)((fEmpty * 100UL) / fS));
              PCat(L2,"% empty"); Out(L2); }
            if (fFull * 2UL > fS) {
                Say("  ==> MOSTLY FULL. The card was HOLDING data it could not drain to memory: this is");
                Say("      PCI-side starvation and the 256-byte FIFO is the ceiling. The fix direction is");
                Say("      winning the bus sooner/more often (Wr Req Ctrl, arbitration), NOT the SATA side.");
            } else if (fEmpty * 2UL > fS) {
                Say("  ==> MOSTLY EMPTY. The card had nothing left to give, so the bytes never arrived from");
                Say("      the DRIVE. That is a SATA-side fault and every PCI-side knob we have tuned for");
                Say("      90 builds is aimed at the wrong half of the problem.");
            } else {
                Say("  ==> MIXED. Neither pure starvation nor pure SATA loss; compare the mean against 256");
                Say("      and treat the two populations separately before tuning anything.");
            }
            Say("  (Either way: 256 bytes of buffer for a 12,288-byte chunk is the standing constraint.)");
        }
        Say("");
    }

    /* ★★★★★★★ c12 -- THE FAILURE SNAPSHOTS. Read this section FIRST on any run that produced a disk
     * error; everything above is aggregate and this is the individual event. */
    {
        long fAddr = 0;
        Say("");
        Say("=== THE HARD FAILURES ('Si3F', v180+) -- WHY THE DISK ERROR HAPPENED ===");
        if (Gestalt('Si3F', &fAddr) != noErr || fAddr == 0) {
            Say("  'Si3F' ABSENT -- driver predates v180, or it never brought up this boot.");
        } else if (!PlausibleRead((unsigned long)fAddr, (long)sizeof(SilFailBlockMirror))) {
            Say("  'Si3F' present but the pointer is not plausible -- refusing to dereference.");
        } else {
            SilFailBlockMirror *F = (SilFailBlockMirror *)fAddr;
            if (F->magic != SIL_FAILSNAP_MAGIC) {
                Say("  !! MAGIC MISMATCH -- not the failure block. Refusing to decode.");
            } else if (F->count == 0) {
                Say("  ZERO HARD FAILURES THIS BOOT. If the copy also completed without a disk-error");
                Say("  alert, that is the result we have been chasing -- record the workload exactly.");
            } else {
                UInt32 k, shown = (F->count < F->nslots) ? F->count : F->nslots;
                Say1("  total hard failures this boot = ", F->count);
                if (F->count > F->nslots)
                    Say1("  ...only the FIRST this many were captured = ", F->nslots);
                for (k = 0; k < shown; k++) {
                    SilFailSnapMirror *s = &F->snap[k];
                    Str255 L;
                    Say("");
                    Say1("  --- failure #", s->seq);
                    L[0]=0; PCat(L,"    lba="); PCatDec(L,(long)s->lba);
                    PCat(L,"  nblk="); PCatDec(L,(long)s->nblk);
                    PCat(L,"  "); PCat(L, s->isWrite ? "WRITE" : "read");
                    PCat(L,"  disk_rw returned "); PCatDec(L,(long)(SInt32)s->ok); Out(L);
                    /* THE FIRST THING TO READ: which stage died. */
                    Say1("    STAGE AT FAILURE = ", s->stage);
                    if      (s->stage == 1) Say("      (1) entered disk_rw and died BEFORE the MMIO health check");
                    else if (s->stage == 2) Say("      (2) passed the MMIO health check, died before DMA prepare");
                    else if (s->stage == 3) Say("      (3) died inside/at sil_dma_prepare -- PRD build");
                    else if (s->stage == 4) Say("      (4) died inside sil_ata_rw_dma -- THE TRANSFER ITSELF");
                    else if (s->stage == 9) Say("      (9) marked complete yet reported failure -- CONTRADICTION, read carefully");
                    else                    Say("      (unexpected stage -- compare against sil3512_disk.c gIoStage)");
                    L[0]=0; PCat(L,"    execLevel="); PCatDec(L,(long)s->execLevel);
                    PCat(L, (s->execLevel == 0) ? " (task)" : (s->execLevel == 1) ? " (HW INTERRUPT)" : " (deferred task)");
                    PCat(L,"  onPio="); PCatDec(L,(long)s->pioThisReq);
                    PCat(L,"  opChunks="); PCatDec(L,(long)s->opChunks); Out(L);
                    L[0]=0; PCat(L,"    consecFail="); PCatDec(L,(long)s->consecFail);
                    PCat(L,"  shortsRun="); PCatDec(L,(long)s->shortsRun);
                    PCat(L,"   (run of shorts unbroken by a clean chunk)"); Out(L);
                    L[0]=0; PCat(L,"    at this moment: shorts="); PCatDec(L,(long)s->shortsTotal);
                    PCat(L," wedges="); PCatDec(L,(long)s->wedgesTotal);
                    PCat(L," pioFallbacks="); PCatDec(L,(long)s->pioFallbacksTotal); Out(L);
                    /* ★★★ v181/c13 -- THE DISCRIMINATOR. Printed OUTSIDE the hwValid gate because these
                     * two are plain memory, not MMIO, so they survive even a dead PCI decode. */
                    { Str255 L2; L2[0]=0; PCat(L2,"    FAIL SITE = "); PCatDec(L2,(long)s->failWhere);
                      PCat(L2,"   ATA status = 0x"); PCatHex(L2,s->failStatus,2); Out(L2); }
                    if      (s->failWhere == 1) {
                        Say("      (1) AN ENTRY POLL REFUSED IT -- no command was ever issued.");
                        Say("      ⚠⚠ IF THIS APPEARS ON A v181+ BUILD THE FIX DID NOT TAKE. v181's whole");
                        Say("      premise is that entry polls must tolerate a stale ERR; seeing 1 here");
                        Say("      REFUTES this build. Check that both PIO entry polls use");
                        Say("      wait_entry_ready and not wait_not_busy.");
                    }
                    else if (s->failWhere == 2) Say("      (2) the DRQ wait timed out -- command issued, data phase never opened");
                    else if (s->failWhere == 3) Say("      (3) the completion wait after the data phase");
                    else if (s->failWhere == 4) Say("      (4) an explicit ERR/DF from the device -- a REAL device error, correctly caught");
                    else                        Say("      (0/unset -- the failure did not come from an instrumented PIO exit)");
                    if (s->failStatus == 0x51UL) {
                        Say("      ATA 0x51 = BSY clear, DRDY set, ERR set: the canonical 'LAST COMMAND");
                        Say("      ABORTED'. The drive was READY to accept a new command -- issuing one");
                        Say("      is what clears ERR. This is the v137/v181 signature exactly.");
                    }
                    if (!s->hwValid) {
                        Say("    HARDWARE STATE NOT CAPTURED -- bar5 unmapped or the op never passed the");
                        Say("    MMIO health check. That is itself a finding: a dead PCI decode is the");
                        Say("    prime suspect, and it is why the snapshot refuses to read registers.");
                    } else {
                        L[0]=0; PCat(L,"    SStatus=0x"); PCatHex(L,s->sstatus,8);
                        PCat(L,"  DET="); PCatDec(L,(long)(s->sstatus & 0xF));
                        PCat(L, ((s->sstatus & 0xF) == 3) ? " (present+ready: THE LINK WAS FINE)"
                                                          : " (NOT ready -- the link dropped)"); Out(L);
                        L[0]=0; PCat(L,"    SError =0x"); PCatHex(L,s->serror,8); Out(L);
                        if (s->serror == 0) {
                            Say("      SError CLEAR -- the SATA layer reported no error at all. Then the");
                            Say("      fault is host-side (FIFO/PCI/engine), not the link or the drive.");
                        } else {
                            Say("      SError NONZERO -- the SATA layer DID report a fault. Decode the bits");
                            Say("      against the datasheet; bit 16 = PHYRDY changed (link glitch).");
                            if (s->serror & (1UL << 16))
                                Say("      ⚠ bit 16 SET: PHYRDY CHANGED -- the link bounced under load.");
                        }
                        L[0]=0; PCat(L,"    BMDMA2 =0x"); PCatHex(L,s->bmdma2,8);
                        if (s->bmdma2 & (1UL << 18)) PCat(L,"  COMPLETE");
                        if (s->bmdma2 & (1UL << 16)) PCat(L,"  ACTIVE");
                        if (s->bmdma2 & (1UL << 17)) PCat(L,"  PCI-ERROR");
                        if (s->bmdma2 & (1UL <<  4)) PCat(L,"  SATA_IRQ");
                        Out(L);      /* deliberately UNguarded -- the line always prints */
                        if (s->bmdma2 & (1UL << 17)) {
                            Say("      ⚠⚠ PCI BUS ERROR BIT SET. That is a bus-level fault, not a truncation,");
                            Say("      and it would be the first hard evidence of one in this project.");
                        }
                        L[0]=0; PCat(L,"    BMDMA st=0x"); PCatHex(L,s->bmStatus,8);
                        PCat(L,"   FIFO cfg=0x"); PCatHex(L,s->fifoCfg,8);
                        PCat(L, ((( s->fifoCfg >> 8) & 7UL) == 2UL) ? " (WrReqCtrl=2, shipping)"
                                                                    : " ⚠ WrReqCtrl NOT 2"); Out(L);
                        /* c14: bits[24:16] of that SAME dword are the live FIFO byte count --
                         * already captured since v180, never decoded until now. */
                        { Str255 L3; L3[0]=0; PCat(L3,"    FIFO bytes held at failure = ");
                          PCatDec(L3,(long)((s->fifoCfg >> 16) & 0x1FFUL));
                          PCat(L3," of 256"); Out(L3); }
                    }
                }
                Say("");
                Say("  ==> HOW TO READ THIS: stage 4 + SError clear + DET==3 means the link and the drive");
                Say("      were healthy and our own engine/FIFO lost the transfer -- the same mechanism as");
                Say("      an ordinary short, but one the retry could not rescue. Any other combination");
                Say("      points somewhere we have never looked, which is the outcome worth having.");
            }
        }
        Say("");
    }

    /* ---- THE VERDICT. Stated as a decision procedure so the run cannot come back ambiguous. ---- */
    Say("=== VERDICT ===");
    if (!haveH && !haveW) {
        Say("  NO DATA. The driver is not publishing its counters -- see the 'Si3H' note above.");
    } else if (haveH && H->ioOps == 0) {
        Say("  NO PRODUCTION I/O YET. Copy a large file OFF the eSATA disk, then run this again.");
    } else {
        UInt32 avg = (haveH && H->ioOps) ? (H->ioBlocks / H->ioOps) : 0;
        int gateBound   = (avg > kGateAsBuilt);
        int truncating  = (haveH && H->dmaShorts > 3);
        int levelBound  = (haveW && byLevel > 8);
        int mostlyPio   = (haveW && (dmaRd + pioRd) > 32 && pioRd > dmaRd);

        if (gateBound) {
            Say("  (A) THE REQUEST-SIZE GATE IS THE BOTTLENECK.");
            Say("      The File Manager asks for more blocks per request than the gate admits, so bulk");
            Say("      reads never even attempt DMA -- they take PIO as the PRIMARY path. The chunk loop");
            Say("      in disk_rw already splits any request into cap-sized ATA commands, so the gate is");
            Say("      not protecting anything the loop does not already handle.");
            Say("      NEXT: raise kSilDmaMaxReq well above the observed average request size.");
        }
        if (truncating) {
            Say("  (B) DMA IS BEING ATTEMPTED AND TRUNCATING.");
            Say("      dmaShorts is climbing, so the engine is short-transferring on real traffic and");
            Say("      the PIO fallback is absorbing it -- correct, but at PIO speed. This is a TUNING");
            Say("      problem (chunk cap / PCI latency / FIFO threshold), not a gate problem.");
            Say("      NEXT: the unmapped-read regime differs from the mapped one v149 measured.");
        }
        if (levelBound) {
            Say("  (C) MANY REQUESTS GO PIO BELOW TASK LEVEL.");
            Say("      This counter includes gate-blocked bulk requests that happen to arrive async, so");
            Say("      on its own it does NOT isolate the level rule. It isolates the level rule only");
            Say("      when the average request FITS the gate and this still climbs.");
        }
        if (mostlyPio && !gateBound && !truncating && !levelBound) {
            Say("  (D) MOSTLY PIO, BUT NOT FOR ANY OF THE THREE KNOWN REASONS.");
            Say("      pioRd exceeds dmaRd while the average request fits the gate, dmaShorts is quiet");
            Say("      and the level rule is not firing. Something else in the gate is selecting PIO --");
            Say("      read gPioThisReq's terms against these numbers one at a time.");
        }
        if (!gateBound && !truncating && !levelBound && !mostlyPio) {
            Say("  (E) DMA IS WINNING THE REQUESTS AND NOT FAILING.");
            Say("      Most reads took DMA, nothing truncated, the level rule is quiet. If throughput is");
            Say("      still poor then the cost is PER-COMMAND overhead, not transport selection:");
            Say("      at a 24-sector chunk a large request is many back-to-back ATA commands, and the");
            Say("      fix is a bigger chunk (PRD permitting) or fewer round trips -- not the gate.");
        }
    }
    Say("");
    Say("Log written to 'SiI3512 Census Log' in the System Folder.");
    Say("=== end ===");

    /* paint, then wait for a click or key */
    if(win){ y=14; for(i=0;i<gN;i++){ MoveTo(6,y); DrawString(gLines[i]); y+=10; if(y>690) break; } }
    for(;;){ if(WaitNextEvent(everyEvent,&evt,10,NULL)){
        if(evt.what==mouseDown||evt.what==keyDown) break;
        if(evt.what==updateEvt&&win){ BeginUpdate(win); y=14;
            for(i=0;i<gN;i++){ MoveTo(6,y); DrawString(gLines[i]); y+=10; if(y>690) break; }
            EndUpdate(win); } } }
    if(gLogRef){ FSClose(gLogRef); FlushVol(NULL,gLogVol); }
    return 0;
}
