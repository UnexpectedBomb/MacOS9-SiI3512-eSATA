/*
 * sil_startup_app.c — faceless Startup-Items auto-mount app for the SiI3512 driver.
 *
 * GOAL-2 SHIPPING VEHICLE (2026-07-09). The boot-INIT vehicle (m62a/b/c) FAILED:
 * installing the driver from an INIT and mounting from a Notification-Manager task
 * crashes, because the card's PCI decode is knocked out during the early desktop-load
 * window (config stays pristine — D0, decode enabled, BAR correct — yet MMIO
 * bus-errors; findings=0; see the eSATA project memory / m62c). The v56 PROBE runs the
 * IDENTICAL install + bring-up + mount and SUCCEEDS — because it runs LATER (system
 * settled) from a real application PROCESS (not nested in the Finder's SystemTask).
 *
 * This app IS that probe, automated + faceless. Dropped in the System Folder's
 * "Startup Items", it auto-runs at login, WAITS a few seconds for the OS to finish its
 * PCI/power/ATA startup pass, then:
 *   [1] InstallDriverFromMemory (embedded 'sPEF' 128) -> the driver's kInitialize
 *       brings up the card, scans the Apple Partition Map, and AddDrive's each
 *       Apple_HFS partition (see sil3512_disk.c; driver self-mount NM is compiled OUT),
 *   [2] finds our drive(s) in the drive queue,
 *   [3] PBMountVol's each -> OS 9's built-in HFS mounter -> volume on the desktop.
 * No window, no user interaction. The resident driver + mounted volume persist; the
 * app then idles (kept alive as a real process; faceless via SIZE onlyBackground).
 *
 * Requires Audio CD Access removed/disabled (ship caveat). Reboot removes the driver.
 */
#include <MacTypes.h>
#include <Quickdraw.h>
#include <Fonts.h>
#include <Windows.h>
#include <Events.h>
#include <TextUtils.h>
#include <Dialogs.h>
#include <Resources.h>
#include <Errors.h>
#include <Gestalt.h>
#include <Files.h>
#include <Disks.h>
#include <Devices.h>
#include <MacMemory.h>   /* v125: NewPtrSys / GetZone / SetZone / SystemZone / BlockMoveData */
#include <Folders.h>
#include <NameRegistry.h>
#include "sil3512.h"

/* Seconds to let the system settle after launch before touching the card. The early
 * desktop-load window disrupts the card's PCI decode (m62c); the probe works only
 * because it runs later. Tunable — bump if the first mount read still bus-errors. */
#define kSettleSeconds  20
/* ★ v126: extra seconds granted to the USB2 activator after it publishes Gestalt('Eusb'), so its
 * controller bring-up and volume mount are finished before we start ours. Only spent when USB2 is
 * actually present. See the interlock note in the settle block. */
#define kUsb2GraceSeconds 10

static void PCat(Str255 d, const char *s){ short l=d[0]; while(*s&&l<255)d[++l]=(unsigned char)*s++; d[0]=(unsigned char)l; }
static void PCatP(Str255 d, const unsigned char *ps){ short l=d[0],i,n=ps[0]; for(i=1;i<=n&&l<255;i++)d[++l]=ps[i]; d[0]=(unsigned char)l; }
static void PCatDec(Str255 d, long v){ char t[12]; short n=0; unsigned long u; if(v<0){if(d[0]<255)d[++d[0]]='-';u=(unsigned long)(-v);}else u=(unsigned long)v;
  if(!u){PCat(d,"0");return;} while(u){t[n++]=(char)('0'+(u%10));u/=10;} while(n>0&&d[0]<255)d[++d[0]]=t[--n]; }

/* Flushed log ("SiI3512 Startup Log") — no window on a faceless app, so this file is
 * the only status output. Flushed after every line so a crash leaves a breadcrumb. */
static short gLogRef=0,gLogVol=0;
static void LogOpen(void){ long dirID; FSSpec sp;
  if(FindFolder(kOnSystemDisk,kSystemFolderType,kDontCreateFolder,&gLogVol,&dirID)!=noErr)return;
  if(FSMakeFSSpec(gLogVol,dirID,"\pSiI3512 Startup Log",&sp)==noErr)FSpDelete(&sp);
  if(FSpCreate(&sp,'ttxt','TEXT',smSystemScript)!=noErr)return;
  if(FSpOpenDF(&sp,fsRdWrPerm,&gLogRef)!=noErr)gLogRef=0; }
static void Out(Str255 s){ if(gLogRef){long len=s[0];char cr='\r';FSWrite(gLogRef,&len,&s[1]);len=1;FSWrite(gLogRef,&len,&cr);FlushVol(NULL,gLogVol);} }
static void Say(const char *s){ Str255 L; L[0]=0; PCat(L,s); Out(L); }

/* Mounted-volume queue (VCB @ 0x0356): confirm a new volume appeared. */
#define kVCBQ ((QHdrPtr)0x0356L)
static int VcbCount(void){ QHdrPtr q=kVCBQ; int n=0; QElemPtr e; if(!q)return 0; for(e=q->qHead;e&&n<200;e=e->qLink)n++; return n; }

int main(void)
{
    EventRecord evt;
    RegEntryID card; Handle pefH; DriverRefNum refNum=0; OSErr err;
    short mine[8]; int nmine=0; int vcbBase=0, vcbNow=0; short i; long dl;
    Ptr sysPef = NULL;      /* v125: the driver's PEF, copied into the SYSTEM heap and never freed */

    InitGraf(&qd.thePort); InitFonts(); InitWindows(); InitMenus();
    TEInit(); InitDialogs(NULL);
    LogOpen();

    /* ★ v125: name the embedded driver build in the banner. A log that cannot identify which binary
     * produced it cost this project a full round at v119, where the app said one version and the
     * resident driver was another. */
    Say("=== SiI3512 faceless Startup-Items auto-mount (driver " SIL_DRIVER_VER ") ===");
    { Str255 L; L[0]=0; PCat(L,"settle "); PCatDec(L,(long)kSettleSeconds);
      PCat(L,"s, then install driver + PBMountVol (app owns the mount; driver NM off)"); Out(L); }

    /* [0] SETTLE: yield to the system (WaitNextEvent schedules other processes, unlike a
     * spin) so it finishes its PCI/power/ATA startup pass before we touch the card.
     *
     * ★★★★★ v126 -- AND YIELD TO THE USB2 ACTIVATOR IF IT IS THERE. This was missed entirely on the
     * first pass and it matters, because the sibling project ships its vehicle into the SAME FOLDER:
     * usb2-ehci's README says "a small faceless activator in Startup Items is still required", and
     * Startup Items launch in alphabetical order -- EHCIAutoload before SiI3512Startup. So without this,
     * our settle window runs CONCURRENTLY with the USB2 activator doing LoadUIMForEntry, its controller
     * bring-up, and a volume mount: two PCI drivers doing first-touch bring-up in overlapping windows,
     * which nothing has ever tested. And this card is specifically documented as having its PCI decode
     * disturbed during the early desktop-load window (m62c), so overlapping with more PCI activity is
     * the last thing we want.
     * The interlock uses the sibling's OWN published handshake: EHCIAutoload publishes Gestalt('Eusb')
     * when its block-read service is up. Wait for that, then give it a grace period to finish mounting.
     * If USB2 is not installed the selector never appears and we simply fall through on the ordinary
     * settle -- so this costs nothing on a machine without it. */
    { long gv = 0; int sawUsb2 = 0;
      dl = TickCount() + (long)kSettleSeconds*60;
      while (TickCount() < dl) {
          (void)WaitNextEvent(everyEvent, &evt, 6, NULL);
          if (Gestalt('Eusb', &gv) == noErr && gv != 0) { sawUsb2 = 1; break; }
      }
      if (sawUsb2) {
          Say("[0] USB2 activator detected (Gestalt 'Eusb' published) -- letting it finish first");
          dl = TickCount() + (long)kUsb2GraceSeconds*60;
          while (TickCount() < dl) (void)WaitNextEvent(everyEvent, &evt, 6, NULL);
      } else {
          Say("[0] no USB2 activator seen; finishing the ordinary settle");
          dl = TickCount() + (long)kSettleSeconds*60;   /* the full settle, uninterrupted */
          while (TickCount() < dl) (void)WaitNextEvent(everyEvent, &evt, 6, NULL);
      } }
    Say("[0] settle done");

    if (sil_find_node(&card)!=noErr){ Say("card NOT FOUND - quitting"); goto done; }

    /* ★★★★★ v125 -- ONE INSTANCE ONLY. Two drivers bus-mastering one SiI3512 hung v95. If a driver is
     * already resident (the probe was run, or this app somehow launched twice) do NOT install a second. */
    { long v=0;
      if (Gestalt(kSilInitGestalt,&v)==noErr) {
          Say("a SiI3512 driver is ALREADY RESIDENT ('Si3I' present) -- not installing a second one.");
          Say("Nothing to do; quitting. Reboot if you want this app to own the driver.");
          goto done; } }

    pefH = GetResource('sPEF',128);
    if(!pefH||!*pefH){ Say("PEF resource MISSING - quitting"); goto done; }
    HLock(pefH);

    vcbBase = VcbCount();

    /* ★★★★★ v125 -- INSTALL FROM THE SYSTEM HEAP, IN THE SYSTEM ZONE. This app is from 2026-07-09 and
     * predates the whole v117/v118 finding, which is the difference between a driver that outlives its
     * loader and one that dies with it:
     *   - The PEF must live in the SYSTEM heap, not in this app's resource memory.
     *   - InstallDriverFromMemory and OpenInstalledDriver ALLOCATE -- the CFM connection, the Mixed Mode
     *     trampoline the 68K side jumps through, the DCE dispatch vector, and at open our PRD pool and
     *     64 KB staging buffer -- in WHATEVER ZONE IS CURRENT. From an application that is the
     *     application heap, so the driver's own dispatch glue would die when this app quits. The v117
     *     crash PC (0x5F2A71B0) was provably inside a freed app heap.
     * ⇒ That is also why this app used to IDLE FOREVER ("stay resident so the mounted volume persists").
     * That belief was a symptom of the bug, not a requirement: with the copy and the zone both correct,
     * the driver is genuinely independent and this app can QUIT -- which is what we want, because a
     * lingering process was itself correlated with crashes at Restart. */
    Say("[1] copy the driver PEF into the SYSTEM heap ...");
    { long pefLen = GetHandleSize(pefH);
      sysPef = NewPtrSys(pefLen);
      if (sysPef == NULL) { Say("  NewPtrSys FAILED -- refusing to install from the app heap"); goto done; }
      BlockMoveData(*pefH, sysPef, pefLen);
      HUnlock(pefH);
      { Str255 L; L[0]=0; PCat(L,"  PEF len="); PCatDec(L,pefLen);
        PCat(L,"  system-heap copy ok"); Out(L); }

      Say("[2] InstallDriverFromMemory (kInitialize: boot-safe stash only) ...");
      { THz oldZone = GetZone();
        SetZone(SystemZone());
        err = InstallDriverFromMemory(sysPef, pefLen, "\pSiI3512disk", &card, 48, 127, &refNum);
        SetZone(oldZone); } }
    { Str255 L; L[0]=0; PCat(L,"  result="); PCatDec(L,(long)err); PCat(L,"  refNum="); PCatDec(L,(long)refNum); Out(L); }
    if (!(err==noErr && refNum!=0)) { Say("  install failed - quitting"); goto done; }

    /* ★★★★★ v125 -- AND OPEN IT. This is the step the July 9 app never had, and without it nothing
     * happens at all on the current driver. Back then kInitialize did the bring-up and the AddDrive; the
     * v69 redesign made kInitialize a boot-safe STASH and moved the real work -- PCI enable, BAR5 map,
     * SATA link-up, IDENTIFY, Apple Partition Map scan, AddDrive -- into kOPEN, because doing it at
     * early-boot kInitialize time is what made the m62a/b/c INIT vehicle fail. So an install without an
     * open leaves the card untouched and the drive queue empty. */
    Say("[3] OpenInstalledDriver -> kOpen: bring-up + APM scan + AddDrive ...");
    { OSErr oe; THz oldZone = GetZone();
      SetZone(SystemZone());
      oe = OpenInstalledDriver(refNum, fsRdWrPerm);
      SetZone(oldZone);
      { Str255 L; L[0]=0; PCat(L,"  OpenInstalledDriver="); PCatDec(L,(long)oe); Out(L); }
      if (oe != noErr) { Say("  open failed - quitting (see 'SiI3512 Driver Log')"); goto done; } }
    Say("  brought up. (APM scan / AddDrive: see 'SiI3512 Driver Log')");

    Say("[2] find our drive(s) in the drive queue ...");
    { QHdrPtr q = GetDrvQHdr(); DrvQElPtr el = q ? (DrvQElPtr)q->qHead : 0;
      while (el) {
        if (el->dQRefNum == refNum) {
          UInt32 sz = ((UInt32)el->dQDrvSz2<<16)|el->dQDrvSz;
          Str255 L; L[0]=0; PCat(L,"  our drive#="); PCatDec(L,(long)el->dQDrive);
          PCat(L," size(blks)="); PCatDec(L,(long)sz); Out(L);
          if (nmine<8) mine[nmine++]=el->dQDrive;
        }
        el = (DrvQElPtr)el->qLink;
      }
    }
    if (nmine==0) { Say("  no drives added (see Driver Log) - quitting"); goto done; }

    Say("[3] PBMountVol each -> OS 9 built-in HFS mounter ...");
    for (i=0;i<nmine;i++) {
        ParamBlockRec pb; UInt8 *p=(UInt8*)&pb; long j; Str255 vn;
        for(j=0;j<(long)sizeof(pb);j++)p[j]=0;
        pb.volumeParam.ioVRefNum = mine[i];
        err = PBMountVol((ParmBlkPtr)&pb);
        { Str255 L; L[0]=0; PCat(L,"  drive#="); PCatDec(L,(long)mine[i]);
          PCat(L," PBMountVol result="); PCatDec(L,(long)err); Out(L); }
        if (err==noErr || err==volOnLinErr) {
            ParamBlockRec vp; UInt8 *q2=(UInt8*)&vp; for(j=0;j<(long)sizeof(vp);j++)q2[j]=0;
            vn[0]=0; vp.volumeParam.ioNamePtr=vn; vp.volumeParam.ioVRefNum=mine[i]; vp.volumeParam.ioVolIndex=0;
            if (PBGetVInfo(&vp,false)==noErr){ Str255 L; L[0]=0; PCat(L,"    >>> MOUNTED: '"); PCatP(L,vn); PCat(L,"' <<<"); Out(L); }
            else Say("    mounted (volume name read failed)");
        }
    }

    Say("[4] settling (~8s), watching the volume queue ...");
    dl=TickCount()+8*60; while(TickCount()<dl) (void)WaitNextEvent(everyEvent,&evt,6,NULL);
    vcbNow = VcbCount();
    { Str255 L; L[0]=0; PCat(L,"  VCB volumes: "); PCatDec(L,(long)vcbBase); PCat(L," -> "); PCatDec(L,(long)vcbNow); Out(L); }
    if (vcbNow > vcbBase) Say(">>> A NEW VOLUME MOUNTED at boot = GOAL 2 <<<");
    else                  Say("  no new volume in the VCB queue (see PBMountVol result above)");

done:
    /* ★★★ v125 -- QUIT, DO NOT IDLE. The July 9 version yielded forever, on the belief that staying
     * resident was what kept the mounted volume alive. It was not: the volume persisted because the
     * DRIVER persisted, and the driver only needed this app because its code and dispatch glue were
     * living in this app's heap (v117/v118). With the PEF copied to the system heap and both
     * install and open performed in the system zone, the driver is genuinely independent -- so the right
     * thing is to get out of the way. A lingering process was itself correlated with crashes at Restart,
     * and holding a process slot forever for no reason is not something to ship. */
    Say("--- done; the driver and the mounted volume persist without this app. Quitting. ---");
    if (gLogRef) { FSClose(gLogRef); gLogRef=0; }
    return 0;
}
