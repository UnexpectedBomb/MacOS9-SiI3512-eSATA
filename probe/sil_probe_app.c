/*
 * sil_probe_app.c -- SiI3512 driver-binding DIFF DIAGNOSTIC (v70).
 *
 * The v69 hardware run crashed OPENING the ROM-claimed driver: a PowerPC
 * unmapped-memory exception at PC=R0=0x9141003C, LR in DriverLoaderLib
 * (OpenInstalledDriver). Static RE of the extracted DriverLoaderLib confirmed the
 * open path branches through a cross-TOC glue whose target is a WILD pointer, and
 * that it reads dCtlWindow (DCE+0x1e) = 0xFFFFFFFF along the way. The SAME garbage
 * address hit v64 (expert auto-open, flags 0x07), so the ROM-claimed driver is
 * un-openable by ANY path. 0x9141003C is NOT in our PEF, so the OS never reached
 * our code -- the family-expert claim produced a binding the open dispatch cannot
 * use.
 *
 * v70 does NOT open anything and touches NO MMIO. It DUMPS the claimed driver's
 * binding (GetDriverForDevice / GetDriverInformation / GetDCtlEntry) and then
 * InstallDriverFromMemory's our SAME PEF as a KNOWN-OPENABLE reference (v68 proved
 * that instance's kOpen dispatch works) and dumps ITS binding -- so we can DIFF
 * exactly which field the ROM claim left malformed (connID / fragMain / dCtlDriver
 * / dCtlFlags / dCtlWindow / openCount). Read-only on the claimed driver; safe.
 * Runs on the v65 OR v69 claimed system, NO ROM swap. REBOOT before each run
 * (the reference install is resident; a 2nd run double-installs and crashes).
 */
#include <MacTypes.h>
#include <Quickdraw.h>
#include <Fonts.h>
#include <Windows.h>
#include <Events.h>
#include <TextUtils.h>
#include <Dialogs.h>
#include <TextEdit.h>
#include <Resources.h>
#include <MacMemory.h>
#include <Errors.h>
#include <Gestalt.h>
#include <Files.h>
#include <Disks.h>
#include <Devices.h>
#include <CodeFragments.h>
#include <Folders.h>
#include <NameRegistry.h>
#include "sil3512.h"

/* ★ v100: read-only mirror of the driver's memory I/O ring (sil3512_disk.c: SilCsRec / SilCsLog,
 * magic 'Si3L', address published via NewGestaltValue). The driver keeps these types private, so this
 * is a deliberate duplicate -- ⚠ KEEP THE LAYOUT IN SYNC WITH sil3512_disk.c. The magic word is
 * checked before walking, so a mismatch shows up as a refusal rather than as garbage rows. */
/* ★ v125: is any drive in the queue bound to this refNum? Used to tell "a ROM-claimed driver that has
 * never been opened" (no drives yet -> open it) from "a driver already up and running" (leave it be). */
static int SilAnyDriveFor(short refNum)
{
    QHdrPtr q = GetDrvQHdr();
    DrvQElPtr el = q ? (DrvQElPtr)q->qHead : 0;
    int n = 0;
    while (el && n < 24) {
        if (el->dQRefNum == refNum) return 1;
        n++; el = (DrvQElPtr)el->qLink;
    }
    return 0;
}

typedef struct { short kind, csCode, ioVRefNum, pad; long p0, p1, usec; } SilRingRec;   /* v103: 20 B */
typedef struct { UInt32 magic, count, cap; SilRingRec recs[64]; } SilRing;
#define SIL_RING_MAGIC_EXPECTED 0x5369334dUL   /* 'Si3M' -- v103 layout, with per-op usec */
/* ★ v104: mirror of the driver's health block (sil3512_disk.c: SilHealth, Gestalt 'Si3H').
 * ⚠ KEEP IN SYNC; the magic+ver are checked before anything is printed. */
typedef struct {
    UInt32 magic, ver;
    UInt32 inIo, inIoMax, reentryRefused;
    UInt32 wedgeResets, dmaShorts, pioFallbacks, tfRefused, consecFail;
    UInt32 ioOps, ioBlocks, writeEnabled, usePio, maxSect;
    UInt32 lastLba, lastNblk, lastWasWrite, lastUsec;
    UInt32 subBlockReqs, unalignedReqs;   /* v106 */
    UInt32 csCount;                       /* v109 */
    UInt32 lastCsKind[8];
    UInt32 lastCsP0[8];
    UInt32 execLevel, execLevelMax, nonTaskOps;   /* v113 */
    UInt32 intTooBig;                             /* v114 */
    UInt32 rejReason, rejCount, rejLba, rejNblk, rejWasWrite;   /* v116 */
    UInt32 deferQueued, deferBusyDrops;
} SilHealthMirror;
static const char *sil_rej_name(unsigned long r)
{
    switch (r) {
      case 0:  return "none";
      case 1:  return "NO DRIVE";
      case 2:  return "MEDIA ABSENT (sil_port_ready said no)";
      case 3:  return "RE-ENTRY refused (a request arrived while one was in flight)";
      case 4:  return "TOO BIG for interrupt level";
      case 5:  return "SUB-BLOCK request (< 512 bytes)";
      case 6:  return "WRITE-PROTECTED (a self-test failed, writes disarmed)";
      case 7:  return "UNALIGNED WRITE (refused by design -- needs read-modify-write)";
      case 8:  return "CIRCUIT BREAKER (8 consecutive failures)";
      case 9:  return "LINK DOWN";
      case 10: return "THE TRANSFER ITSELF FAILED";
      default: return "unknown";
    }
}

/* ★ v90: THE VERSION NOW COMES FROM ONE PLACE FOR THE WHOLE PROJECT -- SIL_DRIVER_VER in
 * sil3512.h, which this file already includes. A separate SIL_PROBE_VER drifted THREE TIMES
 * (v72 printed "v71", v86 printed v85 by design, v89 printed "v88" by accident), and a log that
 * misnames its own build violates the "confirm the expected app, or the run is void" rule. There is
 * now exactly one string to bump, shared by the driver banner, the window title, the app banner and
 * the log -- drift is structurally impossible. */
#define SIL_PROBE_VER SIL_DRIVER_VER
/* ★★★ v125b -- A PROBE-ONLY BUILD LETTER, BECAUSE THE DRIVER VERSION IS A COMPATIBILITY CONTRACT AND
 * THIS FIX DOES NOT TOUCH THE DRIVER. The DCE plant below is entirely app-side: the driver PEF in the
 * ROM is byte-for-byte the v125 that just booted. Bumping SIL_DRIVER_VER to 126 would therefore lie
 * twice -- the resident driver would publish 125 while this app carried 126, firing the VERSION
 * MISMATCH warning spuriously (the very false alarm that check exists to prevent), and it would force a
 * ROM rebuild + reinstall to fix a bug that is not in the ROM. Each hardware run costs a reboot, so
 * spending one on a no-op ROM is exactly the waste the hardware-test rules forbid.
 * ⚠ This is NOT the drift the comment above warns about. That drift was a DUPLICATE of the same fact,
 * hand-maintained in two places. This is a DIFFERENT fact -- "which build of the app" as opposed to
 * "which version of the driver" -- and the compatibility check keeps reading SIL_DRIVER_VERNUM, so it
 * stays honest. Reset this to "" the next time SIL_DRIVER_VER moves. */
#define SIL_PROBE_BUILD "b"

static void PCat(Str255 d, const char *s){ short l=d[0]; while(*s&&l<255)d[++l]=(unsigned char)*s++; d[0]=(unsigned char)l; }
static void PCatP(Str255 d, const unsigned char *ps){ short l=d[0],i,n=ps[0]; for(i=1;i<=n&&l<255;i++)d[++l]=ps[i]; d[0]=(unsigned char)l; }
static void PCatDec(Str255 d, long v){ char t[12]; short n=0; unsigned long u; if(v<0){if(d[0]<255)d[++d[0]]='-';u=(unsigned long)(-v);}else u=(unsigned long)v;
  if(!u){PCat(d,"0");return;} while(u){t[n++]=(char)('0'+(u%10));u/=10;} while(n>0&&d[0]<255)d[++d[0]]=t[--n]; }
static void PCatHex(Str255 d, unsigned long v, int digits){ static const char h[]="0123456789ABCDEF"; int i; for(i=digits-1;i>=0;i--) if(d[0]<255) d[++d[0]]=(unsigned char)h[(v>>(i*4))&0xF]; }

/* Mounted-volume queue (VCB @ 0x0356): counting it before and after is how we detect a volume the
 * OS mounted for us, independently of PBMountVol's own result. */
#define kVCBQ ((QHdrPtr)0x0356L)
static int VcbCount(void){ QHdrPtr q=kVCBQ; int n=0; QElemPtr e; if(!q)return 0; for(e=q->qHead;e&&n<200;e=e->qLink)n++; return n; }

static short gLogRef=0,gLogVol=0; static Str255 gLines[80]; static short gN=0;
static void LogOpen(void){ long dirID; FSSpec sp;
  if(FindFolder(kOnSystemDisk,kSystemFolderType,kDontCreateFolder,&gLogVol,&dirID)!=noErr)return;
  if(FSMakeFSSpec(gLogVol,dirID,"\pSiI3512 Probe Log",&sp)==noErr)FSpDelete(&sp);
  if(FSpCreate(&sp,'ttxt','TEXT',smSystemScript)!=noErr)return;
  if(FSpOpenDF(&sp,fsRdWrPerm,&gLogRef)!=noErr)gLogRef=0; }
static void Out(Str255 s){ if(gLogRef){long len=s[0];char cr='\r';FSWrite(gLogRef,&len,&s[1]);len=1;FSWrite(gLogRef,&len,&cr);FlushVol(NULL,gLogVol);}
  if(gN<80){BlockMoveData(s,gLines[gN],(long)s[0]+1);gN++;} }
static void Say(const char *s){ Str255 L; L[0]=0; PCat(L,s); Out(L); }

static void DumpNodeProps(RegEntryID *e)
{
    RegPropertyIter cookie; Boolean done=false; RegPropertyNameBuf nm;
    if (RegistryPropertyIterateCreate(e,&cookie)!=noErr){ Say("  (property iterate create failed)"); return; }
    while (RegistryPropertyIterate(&cookie,nm,&done)==noErr && !done) {
        RegPropertyValueSize sz=0, got; UInt8 v[128]; Str255 L; int i,n;
        RegistryPropertyGetSize(e,nm,&sz);
        got=(RegPropertyValueSize)sizeof(v); if(sz<got) got=sz;
        if(RegistryPropertyGet(e,nm,v,&got)!=noErr) got=0;
        L[0]=0; PCat(L,"  "); PCat(L,nm); PCat(L," ["); PCatDec(L,(long)sz); PCat(L,"]='");
        n=(int)got; if(n>72)n=72;
        for(i=0;i<n;i++){ char c=(char)v[i]; if(L[0]<252) L[++L[0]]=(unsigned char)((c>=32&&c<127)?c:'.'); }
        PCat(L,"'"); Out(L);
        L[0]=0; PCat(L,"      hex:"); n=(int)got; if(n>28)n=28;
        for(i=0;i<n;i++){ PCat(L," "); PCatHex(L,(unsigned long)v[i],2); }
        Out(L);
    }
    RegistryPropertyIterateDispose(&cookie);
}

/* MemTop low-mem global (0x0108) bounds our guarded reads so a garbage pointer
 * (0xFFFFFFFF, 0, unaligned) is never dereferenced into a bus error. */
#define kMemTop (*(volatile unsigned long*)0x0108L)
/* v72: the same narrow RAM-only gate sil_dce_plant uses, for the app's own dumps. */
int sil_dce_ptr_ok_app(unsigned long a){ return a>=0x1000UL && a<0x60000000UL && (a&1)==0; }
static int PlausibleRead(unsigned long p, long n){
  unsigned long top = kMemTop; if(top<0x00100000UL||top>0x80000000UL) top=0x80000000UL;
  if(!p || (p&3)) return 0;
  if(p>=0x00001000UL && (p+(unsigned long)n) <= top) return 1;   /* RAM */
  if(p>=0xFF000000UL) return 1;                                   /* ROM */
  return 0;
}
static void DumpWordsG(const char *tag, unsigned long p, int nwords){
  Str255 L; int i,j;
  if(!PlausibleRead(p,(long)nwords*4)){ L[0]=0; PCat(L,tag); PCat(L," (skip implausible 0x"); PCatHex(L,p,8); PCat(L,")"); Out(L); return; }
  for(i=0;i<nwords;i+=4){ L[0]=0; PCat(L,tag); PCat(L,"+"); PCatDec(L,(long)(i*4)); PCat(L,":");
    for(j=i;j<i+4&&j<nwords;j++){ unsigned long w=((volatile unsigned long*)p)[j]; PCat(L," "); PCatHex(L,w,8); } Out(L); }
}

/* Dump one driver's full binding by refNum: GetDriverInformation (flags/openCount/
 * connID/fragMain/name) + GetDCtlEntry (dCtlDriver/dCtlFlags/dCtlWindow + raw DCE).
 * This is the exact info OpenInstalledDriver consumes internally. */
static void DumpDriverInfo(const char *tag, DriverRefNum rn)
{
  UnitNumber unit=0; DriverFlags fl=0; DriverOpenCount cnt=0;
  static UInt8 locBuf[256]; static UInt8 descBuf[512];
  RegEntryID dev; Str255 nm; CFragConnectionID cid=0; DriverEntryPointPtr fmain=0;
  Str255 L; OSErr e;
  nm[0]=0;
  L[0]=0; PCat(L,"  == "); PCat(L,tag); PCat(L,"  refNum="); PCatDec(L,(long)rn); PCat(L," =="); Out(L);
  e = GetDriverInformation(rn,&unit,&fl,&cnt,nm,&dev,(CFragSystem7Locator*)locBuf,&cid,&fmain,(DriverDescription*)descBuf);
  L[0]=0; PCat(L,"    GetDriverInformation err="); PCatDec(L,(long)e); Out(L);
  if(e==noErr){
    L[0]=0; PCat(L,"    unit="); PCatDec(L,(long)unit);
    PCat(L," flags=0x"); PCatHex(L,(unsigned long)(unsigned short)fl,4);
    PCat(L," openCount="); PCatDec(L,(long)cnt);
    PCat(L," name='"); PCatP(L,nm); PCat(L,"'"); Out(L);
    L[0]=0; PCat(L,"    connID=0x"); PCatHex(L,(unsigned long)cid,8);
    PCat(L,"  fragMain=0x"); PCatHex(L,(unsigned long)fmain,8); Out(L);
    DumpWordsG("    fragMain",(unsigned long)fmain,4);
  }
  { DCtlHandle h=GetDCtlEntry(rn); DCtlPtr dce=(h? *h : 0);
    L[0]=0; PCat(L,"    dctlHandle=0x"); PCatHex(L,(unsigned long)h,8);
    PCat(L," dce=0x"); PCatHex(L,(unsigned long)dce,8); Out(L);
    if(dce && PlausibleRead((unsigned long)dce,0x38)){
      L[0]=0; PCat(L,"    dCtlDriver=0x"); PCatHex(L,(unsigned long)dce->dCtlDriver,8);
      PCat(L," dCtlFlags=0x"); PCatHex(L,(unsigned long)(unsigned short)dce->dCtlFlags,4);
      PCat(L," dCtlWindow(0x1e)=0x"); PCatHex(L,(unsigned long)dce->dCtlWindow,8); Out(L);
      DumpWordsG("    DCE",(unsigned long)dce,14);
      DumpWordsG("    dCtlDriver",(unsigned long)dce->dCtlDriver,8);
    }
  }
}

int main(void)
{
    WindowPtr win; Rect bounds; EventRecord evt; short i,y;
    RegEntryID card; OSErr err;
    DriverRefNum claimedRef=0, instRef=0;
    long gestVal=0;                     /* v100: reused by the second-launch ring dumper */
    Handle pefH; long pefLen;
    short mine[8]; int nmine=0; int vcbBase=0, vcbNow=0;
    DriverEntryPointPtr goodMain=0;

    InitGraf(&qd.thePort); InitFonts(); InitWindows(); InitMenus();
    TEInit(); InitDialogs(NULL); InitCursor();
    LogOpen();

    bounds.left=12; bounds.top=40; bounds.right=12+620; bounds.bottom=40+460;
    win=NewWindow(NULL,&bounds,"\pSiI3512 " SIL_PROBE_VER SIL_PROBE_BUILD " - ROM-claimed OR app-installed; plants the DCE vector",true,documentProc,(WindowPtr)-1L,false,0);
    if(win){ SetPort((GrafPtr)win); TextFont(kFontIDMonaco); TextSize(9);
      MoveTo(8,20); DrawString("\pSiI3512 v71: the driver plants its own DoDriverIO UPP at DCE+0x1E, so the claimed driver becomes OPENABLE.");
      MoveTo(8,36); DrawString("\pStep 2 shows whether the fix landed; step 3 is the OPEN that crashed at v69 (PC=0x9141003C).");
      MoveTo(8,52); DrawString("\pRequires the MASS-STORAGE ROM. Reboot before EACH run (the driver is resident and brings up once)."); }

    Say("=== SiI3512 " SIL_PROBE_VER SIL_PROBE_BUILD " : ROM-claimed driver -> PLANT DCE -> OPEN -> mount ===");
    Say("    (falls back to installing the embedded PEF itself when no ROM claim is present)");
    Say("  Works BOTH ways: with a ROM that carries the eSATA parcel (plant + open the claimed");
    Say("  driver) and with one that does not (install the embedded PEF, which binds healthily).");
    Say("  v125b: the ROM path is PROVEN -- claimed driver planted, opened, mounted 'eSATA'.");
    Say("");

    /* ★★★★★ v116 -- THE HEALTH DUMP RUNS FIRST, BEFORE ANYTHING THAT CAN CRASH.
     * The v113 second launch crashed before printing anything, taking the diagnostic down with the
     * subsystem it was meant to diagnose -- most likely v107's re-mount pass calling PBMountVol after a
     * failed copy had left dirty cached blocks. That is backwards: the health block is memory-only and
     * costs one Gestalt read, so it must be emitted before the Name Registry walk, before
     * GetDriverForDevice, before any File Manager call. On a first launch after a reboot the selector
     * simply does not exist yet and this is silent.
     * ⇒ RULE, learned the hard way this session: THE INSTRUMENT MUST NOT DEPEND ON THE SUBSYSTEM UNDER
     * TEST. Everything the ring and the health block record is deliberately reachable with nothing but
     * a Gestalt read, so MacsBug can get at it when the rest of the machine is gone. */
    { long hAddr0 = 0;
      if (Gestalt('Si3H', &hAddr0) == noErr && hAddr0 != 0) {
          const SilHealthMirror *H0 = (const SilHealthMirror *)hAddr0;
          if (H0->magic == 0x53693348UL) {
              Str255 L; Say("[0] RESIDENT DRIVER HEALTH (dumped first, before anything can crash):");
              L[0]=0; PCat(L,"    driver v"); PCatDec(L,(long)H0->ver);
              PCat(L,"  ops="); PCatDec(L,(long)H0->ioOps);
              PCat(L,"  blocks-ok="); PCatDec(L,(long)H0->ioBlocks);
              PCat(L,"  execLevelMax="); PCatDec(L,(long)H0->execLevelMax);
              PCat(L,"  nonTaskOps="); PCatDec(L,(long)H0->nonTaskOps); Out(L);
              /* ★★★★★ v120 -- SHOUT IF THE RESIDENT DRIVER IS NOT THE ONE THIS APP CARRIES.
               * The v96 stale-instance guard refuses to install over a resident driver, which is right
               * (two bus masters on one controller hung v95) -- but it means launching a NEW build
               * without rebooting SILENTLY TESTS THE OLD DRIVER. That just cost a full round: the app
               * banner said v119, the resident driver was v118, "SECOND LAUNCH DETECTED" fired, v119's
               * code never ran, and the same rejection was reported as though the fix had failed.
               * A guard that quietly substitutes a different binary than the one you launched is a trap.
               * Now it says so, in the first thing printed. */
              if (H0->ver != (UInt32)SIL_DRIVER_VERNUM) {
                  Str255 M;
                  Say("");
                  Say("    *** VERSION MISMATCH -- YOU ARE NOT TESTING THIS BUILD ***");
                  M[0]=0; PCat(M,"    the RESIDENT driver is v"); PCatDec(M,(long)H0->ver);
                  PCat(M," but this app carries v"); PCatDec(M,(long)SIL_DRIVER_VERNUM);
                  PCat(M,"."); Out(M);
                  Say("    This app will NOT install over a resident instance, so everything below");
                  Say("    describes the OLD driver. REBOOT, then run this app ONCE.");
                  Say("");
              }
              if (H0->ver >= 116) {
                  L[0]=0; PCat(L,"    *** LAST REJECTION: "); PCat(L,sil_rej_name(H0->rejReason));
                  Out(L);
                  L[0]=0; PCat(L,"        code="); PCatDec(L,(long)H0->rejReason);
                  PCat(L,"  refusals="); PCatDec(L,(long)H0->rejCount);
                  PCat(L,"  lba="); PCatDec(L,(long)H0->rejLba);
                  PCat(L," nblk="); PCatDec(L,(long)H0->rejNblk);
                  PCat(L,"  "); PCat(L, H0->rejWasWrite ? "WRITE" : "read"); Out(L);
                  L[0]=0; PCat(L,"    deferred: queued="); PCatDec(L,(long)H0->deferQueued);
                  PCat(L," busy-drops="); PCatDec(L,(long)H0->deferBusyDrops);
                  PCat(L,"  intTooBig="); PCatDec(L,(long)H0->intTooBig);
                  PCat(L,"  consecFail="); PCatDec(L,(long)H0->consecFail); Out(L);
              }
              Say("");
          }
      } }

    if (sil_find_node(&card)!=noErr){ Say("card NOT FOUND"); goto finish; }
    Say("[*] card node properties (driver-ref / driver-ptr lock the claim):");
    DumpNodeProps(&card);
    Say("");

    /* [1] the node's bound driver. ★ v72: this is not just a dump any more -- the v71 run proved
     * THIS fragMain is the HEALTHY one (its TVector's code word lies inside our loaded PEF), while
     * the unit-table entry's is garbage. So this is the REPAIR TARGET we hand to sil_dce_plant. */
    Say("[1] GetDriverForDevice(node) -- the HEALTHY binding; its fragMain is the repair target:");
    { CFragConnectionID cid=0; DriverDescriptionPtr dsc=0;
      OSErr e = GetDriverForDevice(&card,&cid,&goodMain,&dsc);
      Str255 L; L[0]=0; PCat(L,"    err="); PCatDec(L,(long)e);
      PCat(L,"  connID=0x"); PCatHex(L,(unsigned long)cid,8);
      PCat(L,"  fragMain=0x"); PCatHex(L,(unsigned long)goodMain,8);
      PCat(L,"  desc=0x"); PCatHex(L,(unsigned long)dsc,8); Out(L);
      DumpWordsG("    fragMain",(unsigned long)goodMain,4);
      Say("    (word 0 = code, word 1 = TOC. v71: code 0x001246DC lay inside our PEF at 0x00124660,");
      Say("     while the UNIT-TABLE fragMain's code word was 0x00000080 -- the v71 crash PC.)");
      if (e != noErr) goodMain = 0; }
    Say("");

    /* [1b] did the driver's own code EVER run? v71 could only infer this from openCount and two
     * missing log files. The driver now publishes 'Si3I' from kInitialize -- memory only, no File
     * Manager -- so its ABSENCE is direct proof that nothing was ever dispatched to us. */
    Say("[1b] Gestalt('Si3I') -- has the driver's kInitialize EVER run?");
    { long v=0; Str255 L; L[0]=0;
      if (Gestalt(kSilInitGestalt,&v)==noErr) { PCat(L,"    YES -- kInitialize ran, count="); PCatDec(L,v); }
      else PCat(L,"    NO -- 'Si3I' absent: NOTHING has ever been dispatched to our driver "
                   "(the broken unit-entry fragMain, exactly as v71 concluded)");
      Out(L); }
    Say("");

    /* [2] CLAIMED driver-ref -> full binding dump (read-only) */
    Say("[2] CLAIMED driver (node 'driver-ref'):");
    { RegPropertyValueSize sz=(RegPropertyValueSize)sizeof(short); short drf=0;
      if (RegistryPropertyGet(&card,"driver-ref",&drf,&sz)==noErr && drf!=0){
        claimedRef=(DriverRefNum)drf;
        DumpDriverInfo("CLAIMED", claimedRef);
      } else Say("    NO driver-ref -- is the v65/v69 ROM installed + card claimed?"); }
    { RegPropertyValueSize sz=(RegPropertyValueSize)sizeof(long); long dp=0;
      if (RegistryPropertyGet(&card,"driver-ptr",&dp,&sz)==noErr){
        Str255 L; L[0]=0; PCat(L,"    node 'driver-ptr'=0x"); PCatHex(L,(unsigned long)dp,8); Out(L);
        DumpWordsG("    driver-ptr",(unsigned long)dp,8); } }
    Say("");

    /* ⚠ v71 DELIBERATELY DOES NOT InstallDriverFromMemory A SECOND INSTANCE. v70 did that to get a
     * known-openable binding to diff against, but v68 proved the two-driver harness STRUCTURALLY routes
     * the mount through the WRONG driver (AddDrive tags the drive with the probe instance's refNum), so
     * every result it produced was about an UNCLAIMED driver. The whole point now is the CLAIMED one. */
    (void)pefH; (void)pefLen; (void)instRef;

    vcbBase = VcbCount();

    /* ★★★★ v86 -- THE VEHICLE PIVOT. Install our OWN driver instance instead of using a ROM-claimed
     * one. Rationale (all from our own hardware data): (a) v51 crashed at the IDENTICAL bar5+0x87 via
     * disk_io->disk_rw->wait_not_busy while running an InstallDriverFromMemory instance -- so the gate
     * is VEHICLE-INDEPENDENT and the ROM claim never fixed it; (b) an InstallDriverFromMemory instance
     * gets a HEALTHY binding for free (v72 used exactly that as the known-good reference), so the
     * entire DCE-plant subsystem is unnecessary here; (c) iteration cost drops from a ROM install to a
     * file copy. The Mac-ROM parcel tooling stays committed and one command away -- this is a deferral
     * of the delivery choice, not a deletion. Boot-from-card was never gated on the Mac ROM: it needs
     * FCode in the CARD's flash, which this pivot does not touch.
     * ★★★★★ v125b -- THE DEFERRAL IS OVER AND THE ROM PATH IS THE SHIPPING PATH. Read (a) above with
     * care, because it is the one claim here that did not survive: the bar5+0x87 gate was never about
     * the vehicle at all. It was the aperture dying at mount time, and CLAIMING the device is what keeps
     * the taskfile alive -- so a ROM-claimed driver mounts where v51's installed instance could not.
     * (b) remains true and is exactly why [2d] plants the DCE from GetDriverForDevice's fragMain: the
     * ROM claim's own unit-table binding is malformed (fragMain pointed at raw instructions, not a
     * transition vector), which is what crashed v125 at PC 0x00000008. (c) also remains true, which is
     * why this app still installs its own instance when it finds no claim -- that path is for fast
     * iteration on the driver, while the ROM claim is for shipping. Keep BOTH. */
    /* ★★★★★ v96 -- REFUSE TO RUN WITH A STALE INSTANCE RESIDENT. This is what hung v95, and it was a
     * test-procedure fault, not a driver fault. The v95 log convicts it three ways: the node carried a
     * 'driver-ref' of 0xFFB8 (-72), Gestalt('Si3I') said kInitialize had ALREADY run before this run's
     * own install, and the drive queue ended up with BOTH drive#9/refNum-72 (v94's instance, still
     * resident because the v94 probe was never quit and the machine never rebooted) AND drive#10/
     * refNum-74 (ours) pointing at the SAME physical disk. Two drivers then bus-mastered one SiI3512,
     * each with its own staging buffer and PRD table, each COMRESETing the port and reprogramming the
     * FIFO and latency timer under the other -- and [5] went on to PBMountVol the STALE instance's
     * drive, whose PIO path still had the v94 byte-swap. An indefinite hang is the mildest thing that
     * could have happened. The app's own banner has warned "one instance only" since v86; now it is
     * ENFORCED instead of merely advised. Fail fast and say exactly what to do. */
    /* ★★★★★ v100 -- ON A SECOND LAUNCH, BE THE RING DUMPER INSTEAD OF REFUSING.
     * v99 mounted, opened and browsed the volume cleanly, then every real file copy failed with a disk
     * error -- and there was no way to see why, because File-Manager-path ops cannot be logged to a
     * file (DWriteRaw bails on gLogQuiet, and the gate is deliberate: a log write at mount time
     * re-enters the File Manager). The driver's memory ring holds those ops and keeps recording long
     * after this app has quit, but nothing could ever READ it.
     * So the second launch does exactly that: detect the resident instance, install NOTHING, and dump
     * the ring. Same binary, no new target, and the "refuse and do nothing" dead end becomes the
     * instrument this project has needed for ten builds.
     * PROCEDURE: reboot -> run once (mounts) -> copy files until something fails -> run AGAIN. */
    /* ★★★★★ v125 -- A ROM-CLAIMED DRIVER IS NOT A SECOND INSTANCE; IT IS THE FIRST ONE, WAITING TO BE
     * OPENED. The combined USB2+eSATA ROM puts our driver in the ROM as a parcel, so at boot the USL
     * loads it and calls kInitialize -- which publishes 'Si3I' and sets the node's driver-ref. Both of
     * those are exactly what this guard treats as "someone already installed a driver, do not install a
     * second", and it would be right about the INSTALL and wrong about everything after: kInitialize is
     * a boot-safe STASH since v69, so the card is not brought up and no drive is AddDrive'd until
     * kOPEN. Refusing here would leave a ROM-claimed driver permanently unopened and report an empty
     * drive queue as if the ROM had failed.
     * ⇒ So: if a ROM claim exists and NO drive of ours is in the queue yet, skip the install and go
     * straight to the OPEN. That is the original v65-v86 ROM-claim path this app was built for, and it
     * is what makes the ROM half of the app-less vehicle testable before the extension exists.
     * The genuine two-instance hazard is unchanged -- we still never INSTALL over a resident driver. */
    if (claimedRef != 0 && !SilAnyDriveFor(claimedRef)) {
        Say("*** ROM-CLAIMED DRIVER FOUND, NOT YET OPENED -- skipping install, going to kOpen ***");
        Say("    (the ROM's kInitialize is a boot-safe stash; bring-up + AddDrive happen at kOpen)");
        goto do_open;
    }
    if (claimedRef != 0 || Gestalt(kSilInitGestalt, &gestVal) == noErr) {
        long ringAddr = 0;
        Say("*** SECOND LAUNCH DETECTED -- a driver instance is already resident. ***");
        Say("    Installing a second one would put two bus masters on one controller (that hung v95),");
        Say("    so nothing will be installed. Dumping the driver's I/O ring instead.");
        Say("");
        /* ★★★★★ v104: THE HEALTH BLOCK FIRST -- it is small, and it carries the counters the ring
         * cannot. gInIoMax is the one that matters most: this driver is NOT re-entrant, and a value
         * above 1 means two File-Manager requests were in flight at once on one taskfile. It has been
         * recorded since v85 and never once read out, because reading it needed a MacsBug session. */
        { long hAddr = 0;
          if (Gestalt('Si3H', &hAddr) == noErr && hAddr != 0) {
            const SilHealthMirror *H = (const SilHealthMirror *)hAddr;
            if (H->magic != 0x53693348UL) Say("    'Si3H' magic mismatch -- skipping health block.");
            else { Str255 L;
              /* ★ v110: print the build that produced this block. A dump that cannot identify its own
               * layout is unreadable the moment the struct grows -- exactly what happened to the v109
               * csCode tail. */
              { Str255 V; V[0]=0; PCat(V,"    -- DRIVER HEALTH (block from driver v");
                PCatDec(V,(long)H->ver); PCat(V,") --"); Out(V); }
              if (H->ver < 110) Say("    ⚠ pre-v110 driver: the csCode tail below may not exist.");
              L[0]=0; PCat(L,"    re-entrancy: inIo="); PCatDec(L,(long)H->inIo);
              PCat(L,"  MAX="); PCatDec(L,(long)H->inIoMax);
              PCat(L,"  refused="); PCatDec(L,(long)H->reentryRefused);
              PCat(L, H->inIoMax > 1 ? "   *** CONCURRENT FM REQUESTS HAPPENED ***"
                                     : "   (1 = never re-entered, concurrency exonerated)"); Out(L);
              L[0]=0; PCat(L,"    errors: wedgeResets="); PCatDec(L,(long)H->wedgeResets);
              PCat(L," dmaShorts="); PCatDec(L,(long)H->dmaShorts);
              PCat(L," pioFallbacks="); PCatDec(L,(long)H->pioFallbacks);
              PCat(L," tfRefused="); PCatDec(L,(long)H->tfRefused);
              PCat(L," consecFail="); PCatDec(L,(long)H->consecFail); Out(L);
              L[0]=0; PCat(L,"    totals: ops="); PCatDec(L,(long)H->ioOps);
              PCat(L," blocks-ok="); PCatDec(L,(long)H->ioBlocks);
              PCat(L,"  writes="); PCat(L, H->writeEnabled ? "ON" : "OFF");
              PCat(L,"  path="); PCat(L, H->usePio ? "PIO" : "DMA");
              PCat(L,"  cap="); PCatDec(L,(long)H->maxSect); Out(L);
              /* ★ v106: the discriminator for the Disk First Aid crash. If either of these is NONZERO,
               * something really was issuing sub-block or unaligned requests -- which this driver used
               * to answer with "success, zero bytes" or with data from the wrong offset. */
              /* ★★★ v113: THE grey-screen discriminator. Anything but 0 means the OS delivered a
               * request below task level, where this driver's 600 ms poll stops the machine. */
              if (H->ver >= 113) {
                  L[0]=0; PCat(L,"    execution level: now="); PCatDec(L,(long)H->execLevel);
                  PCat(L,"  MAX="); PCatDec(L,(long)H->execLevelMax);
                  PCat(L,"  refused-below-task="); PCatDec(L,(long)H->nonTaskOps);
                  PCat(L, (H->execLevelMax != 0)
                          ? "   *** RAN BELOW TASK LEVEL (6 = hardware interrupt) ***"
                          : "   (0 = always task level)"); Out(L);
                  if (H->ver >= 114) {
                      L[0]=0; PCat(L,"      served with the 10 ms budget; too-large refused=");
                      PCatDec(L,(long)H->intTooBig); Out(L); }
              }
              L[0]=0; PCat(L,"    partial requests: sub-block="); PCatDec(L,(long)H->subBlockReqs);
              PCat(L,"  unaligned="); PCatDec(L,(long)H->unalignedReqs);
              PCat(L, (H->subBlockReqs || H->unalignedReqs)
                      ? "   *** SOMETHING ASKS FOR PARTIAL BLOCKS -- this was the silent-garbage path ***"
                      : "   (0/0 = nothing ever asked; that defect was never reached)"); Out(L);
              /* ★★★★★ v116: WHICH GUARD SAID NO. Nine paths in disk_io return an error and "a disk
               * error occurred" tells them apart from none of them. This line is the answer. */
              if (H->ver >= 116) {
                  L[0]=0; PCat(L,"    *** LAST REJECTION: "); PCat(L,sil_rej_name(H->rejReason));
                  Out(L);
                  L[0]=0; PCat(L,"        code="); PCatDec(L,(long)H->rejReason);
                  PCat(L,"  total refusals="); PCatDec(L,(long)H->rejCount);
                  PCat(L,"  at lba="); PCatDec(L,(long)H->rejLba);
                  PCat(L," nblk="); PCatDec(L,(long)H->rejNblk);
                  PCat(L,"  "); PCat(L, H->rejWasWrite ? "WRITE" : "read"); Out(L);
                  L[0]=0; PCat(L,"    deferred task: queued="); PCatDec(L,(long)H->deferQueued);
                  PCat(L,"  slot-busy drops="); PCatDec(L,(long)H->deferBusyDrops); Out(L);
              }
              L[0]=0; PCat(L,"    last op: lba="); PCatDec(L,(long)H->lastLba);
              PCat(L," nblk="); PCatDec(L,(long)H->lastNblk);
              PCat(L,"  "); PCat(L, H->lastWasWrite ? "WRITE" : "read");
              PCat(L,"  usec="); PCatDec(L,(long)H->lastUsec); Out(L);
              /* ★ v109: the last 8 Status/Control calls, newest last. Disk First Aid crashes while
               * ENUMERATING drives at launch, so whatever csCode sits at the end of this list is what
               * we answered immediately before it died -- and our Control says noErr to everything. */
              { unsigned long k, n = H->csCount, first = (n > 8UL) ? (n - 8UL) : 0;
                Str255 M;
                M[0]=0; PCat(M,"    last Status/Control calls (total ");
                PCatDec(M,(long)n); PCat(M,"), oldest first:"); Out(M);
                for (k = first; k < n; k++) {
                    unsigned long idx = k & 7UL;
                    unsigned long kc = H->lastCsKind[idx];
                    M[0]=0; PCat(M,"      ");
                    PCat(M, ((kc >> 16) == 1UL) ? "Status " : "Control");
                    PCat(M,"  csCode="); PCatDec(M,(long)(kc & 0xFFFFUL));
                    PCat(M,"   csParam[0..1]=0x"); PCatHex(M,H->lastCsP0[idx],8); Out(M);
                }
                if (n == 0) Say("      (none)"); }
              Say(""); }
          } else Say("    Gestalt('Si3H') absent (driver older than v104).");
        }
        if (Gestalt('Si3L', &ringAddr) != noErr || ringAddr == 0) {
            Say("    Gestalt('Si3L') absent -- no ring to read. REBOOT and run once to start fresh.");
            goto finish;
        }
        { const SilRing *R = (const SilRing *)ringAddr;
          unsigned long n, first, i; Str255 L;
          L[0]=0; PCat(L,"    ring at 0x"); PCatHex(L,(unsigned long)ringAddr,8);
          PCat(L,"  magic=0x"); PCatHex(L,R->magic,8);
          PCat(L,"  total ops="); PCatDec(L,(long)R->count);
          PCat(L,"  cap="); PCatDec(L,(long)R->cap); Out(L);
          if (R->magic != SIL_RING_MAGIC_EXPECTED) {
              Say("    magic does not match this build's ring layout -- refusing to walk it.");
              Say("    (a mismatched dumper misreads every row; v100's did exactly that)");
              goto finish; }
          n = R->count; first = (n > R->cap) ? (n - R->cap) : 0;
          /* ⚠ v101: THE RING HAS TWO WRITERS AND THEY MUST BE TOLD APART. iolog() records File-Manager
           * I/O with csCode = 700 + gIoStage; cslog() records Status/Control calls with the REAL
           * csCode (small numbers). v100's dumper printed every record as an I/O op, so Status rows
           * showed up as "stage -657, lba 1718383987, nblk 18944" -- 700-43 and 0x66726565 = 'free',
           * i.e. a Status call's csParam read as a block address. Fifty rows of pure noise in the one
           * report that was supposed to end the guessing. Split them by csCode. */
          Say("    -- File Manager I/O (csCode 700..709) --");
          Say("    idx  stage  lba          nblk  ret  dir    wide   usec    KB/s");
          { unsigned long rdBlk=0, rdUs=0, wrBlk=0, wrUs=0;
          for (i = first; i < n; i++) {
            const SilRingRec *r = &R->recs[i % R->cap];
            unsigned long det = (unsigned long)r->p1, us = (unsigned long)r->usec;
            unsigned long nb = det & 0xFFFFUL;
            long ret;
            if (r->csCode < 700 || r->csCode > 709) continue;
            ret = (long)((det >> 16) & 3UL);
            L[0]=0; PCat(L,"    "); PCatDec(L,(long)i);
            PCat(L,"    "); PCatDec(L,(long)(r->csCode - 700));   /* gIoStage: 9 = completed OK */
            PCat(L,"     "); PCatDec(L,(long)r->p0);
            PCat(L,"   "); PCatDec(L,(long)nb);
            PCat(L,"    "); PCatDec(L, ret == 3 ? -1 : ret);      /* 3 packs a -1 = link-down */
            PCat(L,"   "); PCat(L, (det & (1UL<<25)) ? "WRITE" : "read ");
            PCat(L,"  "); PCat(L, (det & (1UL<<24)) ? "WIDE" : "-");
            PCat(L,"   "); PCatDec(L,(long)us);
            if (us) { PCat(L,"   "); PCatDec(L,(long)((nb * 512UL * 1000UL) / us)); }
            Out(L);
            if (ret == 1 && us) {
                if (det & (1UL<<25)) { wrBlk += nb; wrUs += us; }
                else                 { rdBlk += nb; rdUs += us; }
            }
          }
          /* ★ v103: the aggregate is the number that matters for the speed work -- per-op figures are
           * noisy, and this driver has never once MEASURED its own throughput. */
          Say("");
          if (rdUs) { L[0]=0; PCat(L,"    READS : "); PCatDec(L,(long)rdBlk);
                      PCat(L," blocks in "); PCatDec(L,(long)(rdUs/1000UL));
                      PCat(L," ms = "); PCatDec(L,(long)((rdBlk*512UL*1000UL)/rdUs));
                      PCat(L," KB/s"); Out(L); }
          if (wrUs) { L[0]=0; PCat(L,"    WRITES: "); PCatDec(L,(long)wrBlk);
                      PCat(L," blocks in "); PCatDec(L,(long)(wrUs/1000UL));
                      PCat(L," ms = "); PCatDec(L,(long)((wrBlk*512UL*1000UL)/wrUs));
                      PCat(L," KB/s"); Out(L); }
          }
          Say("    -- Status / Control calls --");
          for (i = first; i < n; i++) {
            const SilRingRec *r = &R->recs[i % R->cap];
            if (r->csCode >= 700 && r->csCode <= 709) continue;
            L[0]=0; PCat(L,"    "); PCatDec(L,(long)i);
            PCat(L, (r->kind == 1) ? "  Status  cs=" : "  Control cs=");
            PCatDec(L,(long)r->csCode);
            PCat(L,"  p0=0x"); PCatHex(L,(unsigned long)r->p0,8);
            PCat(L,"  p1=0x"); PCatHex(L,(unsigned long)r->p1,8); Out(L);
          }
          Say("");
          Say("    stage 9 = disk_rw completed; 1/2/3/4 = where it stopped (see gIoStage).");
          Say("    ret 1 = ok, 0 = transfer failed, -1 = link reported down.");
          Say("    ⚠ NOTE: an offLinErr rejected at disk_io's entry leaves NO row here at all.");
        }

        /* ★★★★★ v107 -- RE-MOUNT ON SECOND LAUNCH. Putting the volume away used to be a DEAD END: the
         * drive-queue entry survives an unmount (the disk is still there, only the volume is gone), but
         * nothing ever called PBMountVol again, so the only way back was a reboot. That made the one
         * test that matters most awkward to run -- a CLEAN UNMOUNT flushes the File Manager's cache and
         * clears the volume's dirty bit, so verifying AFTER it tests what actually reached the platter
         * rather than what is still in RAM. It also makes mount/unmount CYCLING testable, which is a
         * hardening item in its own right.
         * PBMountVol on a still-mounted volume just answers volOnLinErr, so this is safe to run every
         * time: it mounts what is unmounted and reports what was already up. */
        /* ★★★★★ v122 -- RE-SCAN FIRST, THEN RE-MOUNT. The port scan lives in kOpen, and this app will not
         * install over a resident driver, so moving the drive between ports used to need a reboot -- the
         * reason port 1 looked unsupported. This Control makes the driver re-establish both links, walk
         * the Apple Partition Map again, and REBIND the existing drive-queue entry to wherever the disk
         * now is. It refuses (controlErr) while a registered drive still has a live link, which is the
         * ordinary "nothing moved" case, and the re-mount pass below then does its usual job. */
        { CntrlParam cp; UInt8 *cpp = (UInt8 *)&cp; long j; Str255 L; OSErr re;
          for (j = 0; j < (long)sizeof(cp); j++) cpp[j] = 0;
          cp.ioCRefNum = claimedRef;
          cp.csCode    = kSilRescanControl;
          Say("");
          Say("    -- PORT RE-SCAN (move the drive between ports without rebooting) --");
          re = PBControlSync((ParmBlkPtr)&cp);
          L[0]=0; PCat(L,"    rescan result="); PCatDec(L,(long)re);
          if (re == controlErr)
              PCat(L,"  (a drive is still connected -- nothing to re-scan)");
          else {
              PCat(L,"  partitions found="); PCatDec(L,(long)cp.csParam[0]);
              PCat(L,"  rebound="); PCatDec(L,(long)cp.csParam[1]);
              PCat(L,"  port0="); PCatDec(L,(long)cp.csParam[2]);
              PCat(L," port1="); PCatDec(L,(long)cp.csParam[3]);
          }
          Out(L);
          if (re != controlErr) {
              /* ★ v123: name the step each port reached, so a failure is diagnosed in one run. */
              int p;
              for (p = 0; p < 2; p++) {
                  static const char *nm[7] = {
                      "no link (nothing attached)",
                      "link up, but the device would NOT answer IDENTIFY",
                      "IDENTIFY ok, but block 0 would NOT read",
                      "block 0 read, but no 'ER' driver descriptor",
                      "no readable 'PM' partition map at block 1",
                      "partition map walked, but NO Apple_HFS entry",
                      "Apple_HFS partition FOUND" };
                  unsigned long s = (unsigned long)cp.csParam[4 + p];
                  Str255 M; M[0]=0;
                  PCat(M,"      port "); PCatDec(M,(long)p); PCat(M,": ");
                  PCat(M, nm[s > 6 ? 0 : s]); Out(M);
              }
          }
          if (re == noErr) Say("    *** REBOUND -- the drive-queue entry now points at the port it is on ***");
          else if (re != controlErr) Say("    no Apple_HFS partition found on either port");
        }
        { QHdrPtr q = GetDrvQHdr(); DrvQElPtr el = q ? (DrvQElPtr)q->qHead : 0;
          int found = 0, total = 0;
          Say("");
          Say("    -- RE-MOUNT PASS (Put Away then run this again; no reboot needed) --");
          while (el && total < 24) {
            if (el->dQRefNum == claimedRef) {
                ParamBlockRec pb; UInt8 *p = (UInt8 *)&pb; long j; Str255 vn, L;
                for (j = 0; j < (long)sizeof(pb); j++) p[j] = 0;
                pb.volumeParam.ioVRefNum = el->dQDrive;
                err = PBMountVol((ParmBlkPtr)&pb);
                found++;
                L[0]=0; PCat(L,"    drive#="); PCatDec(L,(long)el->dQDrive);
                PCat(L,"  PBMountVol="); PCatDec(L,(long)err);
                if (err == volOnLinErr) PCat(L,"  (already mounted -- nothing to do)");
                else if (err == noErr)  PCat(L,"  *** RE-MOUNTED ***");
                else                    PCat(L,"  *** FAILED ***");
                Out(L);
                if (err == noErr) {
                    ParamBlockRec vp; UInt8 *q2 = (UInt8 *)&vp;
                    for (j = 0; j < (long)sizeof(vp); j++) q2[j] = 0;
                    vn[0]=0; vp.volumeParam.ioNamePtr = vn;
                    vp.volumeParam.ioVRefNum = el->dQDrive; vp.volumeParam.ioVolIndex = 0;
                    if (PBGetVInfo(&vp,false) == noErr) {
                        L[0]=0; PCat(L,"      >>> '"); PCatP(L,vn);
                        PCat(L,"' is back on the desktop -- Verify it now <<<"); Out(L); }
                }
            }
            total++; el = (DrvQElPtr)el->qLink;
          }
          if (!found) Say("    no drive-queue entry for our refNum -- reboot and run once to start over.");
        }
        goto finish;
    }

    Say("[2c] InstallDriverFromMemory(our embedded PEF) -- the app IS the vehicle now ...");
    pefH = GetResource('sPEF',128);
    if(!pefH){ Say("    embedded 'sPEF' 128 NOT FOUND -- cannot install"); goto finish; }
    HLock(pefH); pefLen = GetHandleSize(pefH);
    { Str255 L; L[0]=0; PCat(L,"    PEF len="); PCatDec(L,pefLen); Out(L); }
    /* ★★★★★ v117 -- INSTALL FROM THE SYSTEM HEAP, NOT FROM THE APP'S RESOURCE HANDLE.
     * The user noticed that a Restart crashes when the probe is STILL RUNNING but not when they quit it
     * first, and that observation lands on something this project has already written down. From
     * reference_os9_preload_defeats_setzone (CD Audio Redirector, 2026-08-05):
     *   "an app installed a driver patch pointing at code inside that resource ... and CRASHED AS SOON
     *    AS IT QUIT -- the app heap was torn down while the patched dCtlDriver still pointed into it, so
     *    the next Control call jumped into freed memory. The crash looked like it was in the patch
     *    handler; it was actually in WHERE THE HANDLER LIVED."
     * We were handing InstallDriverFromMemory `*pefH` -- a pointer straight into this application's
     * resource memory. Whether the Code Fragment Manager copies that or references it in place is not
     * something to leave to chance for a driver that must outlive the app: the driver stays resident
     * after we quit, keeps a mounted volume, and is dispatched by the File Manager for the rest of the
     * session. Its code has no business living in a heap that is about to be torn down.
     * So copy it into the SYSTEM heap first and install THAT. The block is deliberately never freed --
     * the driver owns it for the life of the boot. The address is printed so it can be verified as low
     * (system heap) rather than up in the application zone. */
    { Ptr sysPef = NewPtrSys(pefLen);
      Str255 L;
      if (sysPef == NULL) { Say("    NewPtrSys FAILED -- refusing to install from the app heap"); goto finish; }
      BlockMoveData(*pefH, sysPef, pefLen);
      HUnlock(pefH);
      L[0]=0; PCat(L,"    PEF copied to SYSTEM heap at 0x"); PCatHex(L,(unsigned long)sysPef,8);
      PCat(L," (was app-heap 0x"); PCatHex(L,(unsigned long)*pefH,8);
      PCat(L,") -- the driver no longer depends on this app's memory"); Out(L);
      /* ★★★★★ v118 -- AND MAKE THE SYSTEM ZONE CURRENT, because copying the PEF was necessary and NOT
       * SUFFICIENT. v117 crashed with a signature unlike every crash before it, and the signature IS the
       * diagnosis:
       *     CurApName Finder | Int 0 (TASK level, not 7) | SR + D0-D7/A0-A7 => a 68K crash, not PowerPC
       *     "Unimplemented Instruction at 5F2A71B0",  disassembling as  DC.W $FFFF / DC.W $FFFF
       * and the v117 probe log had just printed "PEF copied to SYSTEM heap at 0x01CF2710 (was app-heap
       * 0x5F2ADEE0)". The faulting PC, 0x5F2A71B0, is IN THE APP'S HEAP -- and the app had quit. DC.W
       * $FFFF is what freed-and-reused memory disassembles to, and the 68K emulator was executing it.
       * ⇒ InstallDriverFromMemory and OpenInstalledDriver ALLOCATE -- the CFM connection, the Mixed Mode
       * RoutineDescriptor glue the 68K side jumps through, the DCE dispatch vector -- and they allocate
       * in WHATEVER ZONE IS CURRENT. Called from an application, that is the application heap. So the
       * driver's own dispatch trampoline was living in memory freed the moment we quit, and the next
       * File Manager call jumped into it.
       * ⇒ THIS ALSO EXPLAINS THE WHOLE FOLDER-COPY SAGA, which no fix since v111 touched: after the app
       * quits, the freed heap usually still holds the old bytes, so things work -- until something
       * ALLOCATES over it. A folder copy is many files and much more allocation than one large file,
       * which is exactly why 521 MB single-file copies always worked and folder copies never did. It
       * also explains why v115 and v115-nodevt failed identically, why the self-tests always pass (they
       * run while the app is alive), and why the failure mode wandered between grey screens and MacsBug
       * depending on what garbage got executed.
       * ⇒ sil_dce_plant has done exactly this since v72 (SetZone(SystemZone()) around
       * NewRoutineDescriptor). The install path never did. */
      { THz oldZone = GetZone();
        SetZone(SystemZone());
        err = InstallDriverFromMemory(sysPef, pefLen, "\pSiI3512SATA", &card, 48, 127, &instRef);
        SetZone(oldZone); } }
    { Str255 L; L[0]=0; PCat(L,"    InstallDriverFromMemory err="); PCatDec(L,(long)err);
      PCat(L,"  refNum="); PCatDec(L,(long)instRef); Out(L); }
    if (err != noErr || instRef == 0) { Say("    install FAILED -- stopping"); goto finish; }
    claimedRef = instRef;              /* everything downstream uses OUR refNum */
    DumpDriverInfo("APP-INSTALLED", claimedRef);
    Say("");

    /* ★★★ [2c] v72 THE REPAIR, DONE FROM HERE. The driver cannot repair itself: the Device Manager
     * dispatches every command through the very fragMain that is broken, so its kInitialize is never
     * delivered and its copy of this code never executes (v71 proved exactly that). The app's code
     * DOES run -- so we walk the unit table, find our entry by the 'SiI3512SATA' name at
     * dCtlDriver+0x12, and point dCtlWindow at a RoutineDescriptor wrapping the HEALTHY fragMain
     * from [1]. The RD is allocated in the SYSTEM zone: this app quits, the driver does not. */
/* v86: the DCE plant is NOT needed for an app-installed driver -- InstallDriverFromMemory
     * produces a well-formed dispatch chain (v72 proved it by using this very instance as the
     * known-good reference against the broken parcel-claimed one). Code retained in the driver for
     * the day the ROM parcel returns. */

    /* [3] THE MOMENT OF TRUTH. v64 (expert auto-open) and v69 (this call) both died here, in the OS's
     * own open dispatch, branching through the unfinished DCE chain. If the driver's DCE fix landed,
     * dCtlWindow above now holds OUR DoDriverIO UPP and this returns instead of crashing -- and the
     * claimed driver's kOpen then does the bring-up + AddDrive. */
do_open:
    /* ★★★★★ v126 -- PLANT THE DCE DISPATCH VECTOR BEFORE OPENING A ROM-CLAIMED DRIVER, AND REFUSE TO
     * OPEN IF WE CANNOT. The first ROM run crashed with "PowerPC illegal instruction at 00000008" the
     * moment the probe was launched -- a jump through an UNFILLED function pointer, which is the v64/v69
     * crash exactly: DriverLoaderLib stashes the DoDriverIO UPP in the DCE's dCtlWindow (+0x1E), the
     * USL's ROM-load path NEVER FILLS IT, and OpenInstalledDriver dispatches straight through it.
     * v71 found this, v72 fixed it by having the HOST APP plant a RoutineDescriptor built from the
     * healthy fragMain that GetDriverForDevice returns -- and then v86 pivoted to the app-installed
     * vehicle, where InstallDriverFromMemory supplies a healthy binding for free, so the plant was
     * dropped from this app as unnecessary. Coming back to the ROM path made it necessary again, and my
     * v125 `goto do_open` jumped over exactly the code that would have done it. My regression.
     * ⚠ THE REFUSAL MATTERS AS MUCH AS THE PLANT. Opening through an unfilled vector is a GUARANTEED
     * MacsBug, so if there is nothing to plant we say so and quit. A log line instead of a crash.
     * (The driver ALSO tries to repair its own entry -- kInitialize calls sil_os_fix_native_dce and
     * arms a post-boot retry, the USB2 h87/h88 technique -- but this run produced no eSATA log at all,
     * which suggests that retry never fired. Planting from here is the belt to that braces, and the
     * before/after values below say which one actually did the work.) */
    if (claimedRef != 0) {
        sil_dce_result res;
        res.found = 0; res.planted = 0; res.dce = 0; res.before = 0; res.after = 0;
        Say("[2d] ROM-claimed: plant the DCE dispatch vector (+0x1E) before opening ...");
        if (goodMain == 0) {
            Say("    *** GetDriverForDevice gave NO fragMain, so there is nothing to plant. ***");
            Say("    *** REFUSING TO OPEN -- dispatching through the USL's unfilled +0x1E slot is");
            Say("        the 'illegal instruction at 00000008' crash. Quitting instead. ***");
            goto finish;
        }
        (void)sil_dce_plant((void *)goodMain, &res);
        { Str255 L; L[0]=0;
          PCat(L,"    entries found="); PCatDec(L,(long)res.found);
          PCat(L,"  planted="); PCatDec(L,(long)res.planted);
          PCat(L,"  DCE=0x"); PCatHex(L,res.dce,8); Out(L);
          L[0]=0; PCat(L,"    dCtlWindow BEFORE=0x"); PCatHex(L,res.before,8);
          PCat(L,"   AFTER=0x"); PCatHex(L,res.after,8);
          PCat(L, res.before == 0 || res.before < 0x1000UL
                  ? "   <-- BEFORE was null/tiny: this was the crash" : ""); Out(L); }
        if (res.planted == 0) {
            Say("    *** NOTHING PLANTED -- either no unit-table entry carries our driver name yet,");
            Say("        or the descriptor could not be built. REFUSING TO OPEN. ***");
            goto finish;
        }
    }
    Say("[3] OpenInstalledDriver(CLAIMED) -- the call that crashed at v64 and v69 ...");
    /* ★ v118: the OPEN allocates too -- kOpen runs our bring-up, which allocates the PRD pool and the
     * 64 KB DMA staging buffer, and the Device Manager may build dispatch glue here as well. All of it
     * must land in the SYSTEM heap, not in this application's, for exactly the reason above. */
    { OSErr oe; THz oldZone = GetZone();
      SetZone(SystemZone());
      oe = OpenInstalledDriver(claimedRef, fsRdWrPerm);
      SetZone(oldZone);
      Str255 L; L[0]=0; PCat(L,"    OpenInstalledDriver result="); PCatDec(L,(long)oe); Out(L);
      if (oe == noErr) Say("    >>> THE CLAIMED DRIVER OPENED <<<");
      else             Say("    open returned an error (no crash) -- the beacon below says where");
      /* ★ v73: the kOpen progress beacon. v72's bring-up died at its FIRST call and wrote no log at
       * all (the driver log only opens later, inside sil_disk_scan_and_add), so the return code was
       * the only evidence. This is memory-only and survives that. */
      { long g=0; Str255 L; L[0]=0;
        if (Gestalt(kSilOpenGestalt,&g)==noErr) {
          long step=(g>>16)&0xFFFF, e=(short)(g&0xFFFF);
          PCat(L,"    kOpen beacon: step="); PCatDec(L,step);
          PCat(L," err="); PCatDec(L,e); PCat(L,"  = ");
          switch(step){
            case 1: PCat(L,"entered kOpen, died before the first checkpoint"); break;
            case 2: PCat(L,"stashed node REJECTED -- fell back to a fresh sil_find_node"); break;
            case 3: PCat(L,"bring-up FAILED even with a freshly found node"); break;
            case 4: PCat(L,"PCI enabled + BAR5 mapped OK"); break;
            case 5: PCat(L,"sil_hc_init FAILED (reset / SATA link-up)"); break;
            case 6: PCat(L,"controller up + link established"); break;
            case 7: PCat(L,"APM scan / AddDrive FAILED"); break;
            case 9: PCat(L,"FULLY BROUGHT UP + AddDrive'd"); break;
            default: PCat(L,"(unknown step)"); break; }
          Out(L);
        } else Say("    kOpen beacon ABSENT -- kOpen never ran at all"); }
      if (oe != noErr) { Say("    stopping here; see the beacon + 'SiI3512 Driver Log' if it exists"); goto finish; } }
    Say("");

    /* [4] the claimed driver's kOpen should have brought the card up and AddDrive'd its partitions. */
    Say("[4] the ENTIRE drive queue (v73's filter hid a refNum-0 entry from us) ...");
    { QHdrPtr q = GetDrvQHdr(); DrvQElPtr el = q ? (DrvQElPtr)q->qHead : 0; int zeroRef = 0, total = 0;
      while (el && total < 24) {
        UInt32 sz = ((UInt32)el->dQDrvSz2<<16)|el->dQDrvSz;
        Str255 L; L[0]=0; PCat(L,"    drive#="); PCatDec(L,(long)el->dQDrive);
        PCat(L," dQRefNum="); PCatDec(L,(long)el->dQRefNum);
        PCat(L," size(blks)="); PCatDec(L,(long)sz);
        if (el->dQRefNum == claimedRef) { PCat(L,"  <-- OURS"); if (nmine<8) mine[nmine++]=el->dQDrive; }
        else if (el->dQRefNum == 0)     { PCat(L,"  <-- refNum 0!"); zeroRef++; }
        Out(L); total++;
        el = (DrvQElPtr)el->qLink;
      }
      if (nmine==0 && zeroRef>0)
        Say("    DIAGNOSIS: drive(s) exist bound to refNum 0 -- the kOpen refNum fix did not take");
    }
    if (nmine==0) { Say("    none of OUR drives in the queue -- see the beacon + Driver Log"); goto finish; }
    Say("");

    /* [5] the read that has never once succeeded through the CLAIMED driver: the File-Manager mount.
     * THIS is the aperture-at-mount question that has been open since v66 -- does routing the mount
     * through the claimed driver keep the taskfile aperture (bar5+0x87) alive? */
    Say("[5] PBMountVol each -> OS 9's built-in HFS mounter (the aperture-at-mount test) ...");
    for (i=0;i<nmine;i++) {
        ParamBlockRec pb; UInt8 *p=(UInt8*)&pb; long j; Str255 vn;
        for(j=0;j<(long)sizeof(pb);j++)p[j]=0;
        pb.volumeParam.ioVRefNum = mine[i];
        err = PBMountVol((ParmBlkPtr)&pb);
        { Str255 L; L[0]=0; PCat(L,"    drive#="); PCatDec(L,(long)mine[i]);
          PCat(L," PBMountVol result="); PCatDec(L,(long)err); Out(L); }
        if (err==noErr || err==volOnLinErr) {
            ParamBlockRec vp; UInt8 *q2=(UInt8*)&vp; for(j=0;j<(long)sizeof(vp);j++)q2[j]=0;
            vn[0]=0; vp.volumeParam.ioNamePtr=vn; vp.volumeParam.ioVRefNum=mine[i]; vp.volumeParam.ioVolIndex=0;
            if (PBGetVInfo(&vp,false)==noErr){ Str255 L; L[0]=0; PCat(L,"      >>> MOUNTED: '"); PCatP(L,vn); PCat(L,"' <<<"); Out(L); }
            else Say("      mounted (volume name read failed)");
        }
    }

    Say("[6] letting the mount settle (~8s), watching the volume queue ...");
    { long dl=TickCount()+8*60; while(TickCount()<dl) (void)WaitNextEvent(0,&evt,3,NULL); }
    vcbNow = VcbCount();
    { Str255 L; L[0]=0; PCat(L,"    VCB volumes: "); PCatDec(L,(long)vcbBase); PCat(L," -> "); PCatDec(L,(long)vcbNow); Out(L); }
    if (vcbNow > vcbBase) Say(">>> A NEW VOLUME MOUNTED -- CHECK THE DESKTOP = GOAL 2 <<<");
    else                  Say("    no new volume in the VCB queue (see PBMountVol result above)");

finish:
    Say("");
    Say("--- send 'SiI3512 Probe Log' + 'SiI3512 Driver Log' ---");
    if (gLogRef) FSClose(gLogRef);
    /* draw the accumulated log into the status window; wait for a click/key to quit
     * (the reference driver persists after quit; reboot to remove). */
    if(win){ SetPort((GrafPtr)win); TextFont(kFontIDMonaco); TextSize(9);
      EraseRect(&win->portRect);
      y=12; for(i=0;i<gN&&y<456;i++){MoveTo(8,y);DrawString(gLines[i]);y+=12;}
      /* ★★★ v117 -- QUIT AUTOMATICALLY. This used to linger for TWO MINUTES waiting for a click, which
       * is why the probe was so often still running at Restart -- and the user's own observation is that
       * a Restart with the probe open crashes while a Restart after quitting it does not. The app has no
       * reason to stay: the driver is resident and independent of it (see the system-heap copy above),
       * the volume is mounted, and everything on screen is already in the log FILE. Ten seconds is
       * enough to glance at the result, and any click or key quits immediately.
       * ⚠ Nothing operational needs this app after the mount. It IS still needed for DIAGNOSTICS -- a
       * fresh launch dumps the health block and ring as step [0] and re-mounts an unmounted volume --
       * but that is a deliberate second launch, not a reason to idle. */
      MoveTo(8, y+14); DrawString("\p-- quitting automatically in 10 s (click or press a key to quit now) --");
      { long dl=TickCount()+10*60; while(TickCount()<dl)
          if(WaitNextEvent(mDownMask|keyDownMask,&evt,6,NULL)&&(evt.what==mouseDown||evt.what==keyDown))break; }
      DisposeWindow(win); }
    return 0;
}
