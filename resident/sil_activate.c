/*
 * sil_activate.c -- THE APP-LESS eSATA ACTIVATOR (system extension payload).
 *
 * Ported from usb2-ehci/resident/bootmain.c's v9-dm vehicle, which is the shipped, hardware-proven
 * app-less residency model for this family of drivers. Read that file before changing this one.
 *
 * ════════ WHAT THIS REPLACES ════════
 * Nothing about the eSATA driver needs an application; it needed a KICK. The ROM parcel makes OS 9
 * load and prepare the driver at boot (kInitialize, a boot-safe stash), but bring-up + AddDrive live
 * in kOpen, and nothing in the system ever opens a claimed block driver on its own. v125b proved the
 * whole chain by hand from the probe app. This extension is that probe's [1] -> [2d] -> [3] -> [5],
 * with the window and the operator removed.
 *
 * ════════ WHY A DEVICE-MANAGER VEHICLE AND NOT A HELD CFM CONNECTION ════════
 * The obvious shape -- 68K INIT does GetMemFragment(kPrivateCFragCopy) and simply never closes the
 * connection -- is WRONG, and USB2 paid three boots to learn it (bootmain.c's v9-dm block). An INIT's
 * context does not survive boot: the fragment copy sits in an evaporating arena, and the Notification
 * Manager later calls into recycled memory. USB2 watched its NM descriptor come back as Helvetica
 * font bytes, then, with the descriptor forced into SysZone, watched the same arena eat the fragment
 * itself. ⚠ THIS INVALIDATES docs/APPLESS-INIT.md's "residency is just never close it" -- that
 * document describes the SUPERSEDED r2b2R model. The proven pattern is InstallDriverFromMemory: the
 * Device Manager owns the resident copy, independent of the dying INIT.
 *
 * Flow, mirroring v9-dm exactly:
 *   68K INIT (sil_init.c) loads a TRANSIENT copy of this PEF -- allowed to die -- and Mixed-Mode
 *   calls InstallMe once. InstallMe gates on the ROM claim, then NewPtrSys-copies this same PEF and
 *   InstallDriverFromMemory's it. The DM initializes the INSTALLED copy: DoDriverIO(kInitialize)
 *   below, running in DM-owned memory, arms an NM whose SysZone response descriptor points at the
 *   INSTALLED instance's ResidentNMResponse. Everything the NM will ever call outlives boot.
 *
 * ════════ HOW THIS IS SAFER THAN THE USB2 EXTENSION ════════
 * USB2 must claim ports at INIT time, because Apple's 1.1 companion would otherwise enumerate a
 * boot-connected drive first and the later bring-up would yank it. That claim does MMIO at boot,
 * which is what froze a B&W when the ROM parcel was missing (bootmain.c's v10 gate).
 * ⇒ WE TOUCH NO HARDWARE AT INIT TIME AT ALL. Nothing in Mac OS 9 competes for a SiI3512, so there is
 * nothing to claim early: every register access happens later, inside the driver's own kOpen, at task
 * level, past the desktop. The gate below is therefore about correctness rather than survival -- but
 * it is still a hard gate, because "the community WILL install the extension without the ROM".
 *
 * ════════ COEXISTENCE WITH THE USB2 EHCI EXTENSION ════════
 * Both may be installed, and on the combined ROM both SHOULD be. They share no state:
 *   - different Name Registry nodes (SiI3512 PCI node vs the EHCI controller)
 *   - different driver names, so the DCE walk in sil3512_dce.c cannot match USB2's units
 *     ('SiI3512SATA' vs 'EHCIUIM'), and 'SiI3512Activate' vs 'EHCIActivate' as installed units
 *   - separate NM requests; the Notification Manager queues any number
 *   - separate log files
 * Runtime coexistence of the two DRIVERS is already hardware-proven (v120/v121: USB and eSATA volumes
 * mounted together, files copied between them, USB rude-removal left eSATA untouched).
 * ⚠ ORDER IS NOT ASSUMED. We never wait for USB2 and USB2 never waits for us; if the NM delivers our
 * response first, nothing about our sequence reads or writes anything USB2 owns.
 */
#include <MacTypes.h>
#include <MacMemory.h>
#include <Resources.h>
#include <Files.h>
#include <Devices.h>          /* InstallDriverFromMemory, OpenInstalledDriver (DriverLoaderLib)   */
#include <DriverServices.h>   /* IOCommandIsComplete (DriverServicesLib)                          */
#include <NameRegistry.h>
#include <Notification.h>
#include <Gestalt.h>
#include <Disks.h>
#include "sil3512.h"          /* sil_dce_plant + sil_dce_result -- the ONE shared implementation   */

/* ---------------------------------------------------------------------------------------------
 * Logging. Task level only (an INIT and an NM response both run at task level), so the File
 * Manager is legal here -- see [[reference_os9_no_filemgr_at_interrupt]] for why that qualifier
 * matters in this project. Deliberately terse: USB2's release notes record that a chatty
 * synchronous boot log was itself the cause of the 30-second boot stalls users reported.
 * --------------------------------------------------------------------------------------------- */
/* ★★★★★ RUN 1 (2026-08-18) -- TWO COPIES MEAN TWO LOG FILES, AND THE FIRST VERSION OF THIS FUNCTION
 * WAS BLIND IN THE COPY THAT MATTERS. The v1 extension logged InstallMe perfectly and then went
 * silent, and it looked exactly like "the Device Manager never called kInitialize". It had: run 1's
 * InstallDriverFromMemory returned 0, and that call invokes kInitialize SYNCHRONOUSLY and propagates
 * its result -- the sister project proved that when a block driver's kInitialize returned ioErr and
 * InstallDriverFromMemory came back -36 (PROJECT-HISTORY r23). So kInitialize ran and succeeded.
 *
 * What it could not do was WRITE. InstallMe runs in the TRANSIENT copy and holds the log file open;
 * kInitialize runs in the INSTALLED copy, whose own `gLog` static is 0, so it re-opened from scratch:
 * FSpDelete failed fBsyErr (the file is open in the other copy), FSpCreate then failed dupFNErr, and
 * the open sat INSIDE that failed if -- so gLog stayed 0 and every line vanished. Two independent
 * globals, one file, and the failure was completely silent.
 *
 * ⇒ Each copy now gets its OWN file, chosen by a static that only InstallMe overrides. And the open
 * no longer trusts delete or create: it creates unconditionally, ignores dupFNErr, opens, and seeks to
 * EOF so a surviving file is appended to rather than lost. gLog == -1 latches a hard failure so we do
 * not retry the File Manager on every line. See [[reference_os9_driver_log_two_channels]] -- same
 * disease as that one (a log that cannot report its own failure), different mechanism. */
static short gLog = 0;
static short gDriverRef = 0;   /* the DRIVER's refNum, captured before our install clobbers driver-ref */
static const unsigned char *gLogName = (const unsigned char *)"\pSiI3512 Resident Log";

static void alog(const char *s)
{
    long n = 0, z = 1;
    FSSpec sp;
    if (gLog == -1) return;                       /* already failed once; stop trying */
    if (!gLog) {
        /* FSMakeFSSpec returns fnfErr for a file that does not exist yet, and STILL fills sp --
         * which is the normal path here, so its result must not gate anything. */
        (void)FSMakeFSSpec(0, 0, gLogName, &sp);
        (void)FSpCreate(&sp, 'ttxt', 'TEXT', 0);  /* dupFNErr is expected and fine */
        if (FSpOpenDF(&sp, fsRdWrPerm, &gLog) != noErr) { gLog = -1; return; }
        (void)SetFPos(gLog, fsFromLEOF, 0);       /* append, never truncate someone else's evidence */
    }
    while (s[n]) n++;
    (void)FSWrite(gLog, &n, (Ptr)s);
    (void)FSWrite(gLog, &z, (Ptr)"\r");
    (void)FlushVol(0, 0);
}

/* ★★★ AND A CHANNEL THAT CANNOT GO SILENT. Pure memory, no File Manager, readable from MacsBug or by
 * the probe -- the same idiom as the driver's 'Si3I'/'Si3O' beacons, which exist because a driver that
 * dies before it opens its log leaves no other trace. (step << 16) | err. Steps below. */
#define kSilActGestalt   'Si3N'
enum {
    kActInitEntered = 1,   /* DoDriverIO kInitialize ran in the installed copy */
    kActNmArmed     = 2,   /* NMInstall returned                              */
    kActNmFired     = 3,   /* the NM response actually ran post-boot           */
    kActNodeFound   = 4,
    kActHaveMain    = 5,   /* GetDriverForDevice gave a healthy fragMain        */
    kActPlanted     = 6,   /* the DCE vector was repaired                       */
    kActOpened      = 7,   /* OpenInstalledDriver returned noErr                */
    kActDrives      = 8,   /* our drive-queue entries were found                */
    kActMounted     = 9    /* PBMountVol succeeded                              */
};
static void beacon(long step, long err)
{
    long v = (step << 16) | (err & 0xFFFF);
    if (NewGestaltValue(kSilActGestalt, v) != noErr) (void)SetGestaltValue(kSilActGestalt, v);
}

static void alogx(const char *label, unsigned long v)
{
    char b[128]; int i = 0, j; static const char hx[] = "0123456789abcdef";
    while (label[i] && i < 100) { b[i] = label[i]; i++; }
    b[i++] = ' '; b[i++] = '0'; b[i++] = 'x';
    for (j = 28; j >= 0; j -= 4) b[i++] = hx[(v >> j) & 0xF];
    b[i] = 0; alog(b);
}

static void alogd(const char *label, long v)
{
    char b[128]; int i = 0, k, neg = 0; char d[12]; int nd = 0;
    while (label[i] && i < 100) { b[i] = label[i]; i++; }
    b[i++] = ' ';
    if (v < 0) { neg = 1; v = -v; }
    if (v == 0) d[nd++] = '0';
    while (v > 0) { d[nd++] = (char)('0' + (v % 10)); v /= 10; }
    if (neg) b[i++] = '-';
    for (k = nd - 1; k >= 0; k--) b[i++] = d[k];
    b[i] = 0; alog(b);
}

/* ---------------------------------------------------------------------------------------------
 * Find OUR card. Searching by device-id is specific enough to avoid a generic class-code match on
 * somebody else's mass-storage card, and we verify vendor-id before believing it.
 * ⚠ NOT RegistryEntryIterate: that call needs kRegIterContinue or it returns ZERO nodes and reads
 * exactly like absent hardware -- see [[reference_os9_nameregistry_iterate]]. RegistryEntrySearch
 * does the descent for us and cannot fall into that trap.
 * --------------------------------------------------------------------------------------------- */
static OSErr find_sil_node(RegEntryID *node)
{
    RegEntryIter it; Boolean done = false; OSStatus e;
    UInt32 wantDev = 0x00003512UL;                  /* device-id, as the node publishes it */
    e = RegistryEntryIterateCreate(&it);
    if (e != noErr) return (OSErr)e;
    e = RegistryEntrySearch(&it, kRegIterDescendants, node, &done,
                            "device-id", &wantDev, sizeof(wantDev));
    RegistryEntryIterateDispose(&it);
    if (e != noErr) return (OSErr)e;
    {   UInt32 ven = 0; RegPropertyValueSize sz = (RegPropertyValueSize)sizeof(ven);
        if (RegistryPropertyGet(node, "vendor-id", &ven, &sz) != noErr) return (OSErr)nrNotFoundErr;
        if (ven != 0x00001095UL) return (OSErr)nrNotFoundErr;   /* Silicon Image */
    }
    return noErr;
}

/* ---------------------------------------------------------------------------------------------
 * THE GATE. Mirrors bootmain.c's v10 gate, and for the same reason: the extension will be installed
 * on machines without the matching ROM (wrong model, missed step, plain curiosity), and it must make
 * those boots completely normal. We require BOTH halves of the claim:
 *   driver,AAPL,MacOS,PowerPC -- the parcel's PEF is attached to this node
 *   driver-ref                -- the USL actually bound it and gave it a unit
 * Absent either => one log line and do NOTHING: no install, no NM, no kInitialize, nothing armed.
 * Fail-open for boot, fail-closed for hardware.
 * --------------------------------------------------------------------------------------------- */
static int rom_driver_bound(RegEntryID *node)
{
    RegPropertyValueSize sz = 0;
    OSErr e = RegistryPropertyGetSize(node, "driver,AAPL,MacOS,PowerPC", &sz);
    alogd("  gate: driver,AAPL,MacOS,PowerPC err (0 = parcel attached)", (long)e);
    if (e != noErr || sz == 0) return 0;
    {   short drf = 0; RegPropertyValueSize s2 = (RegPropertyValueSize)sizeof(drf);
        if (RegistryPropertyGet(node, "driver-ref", &drf, &s2) != noErr || drf == 0) {
            alog("  gate: parcel present but NO driver-ref -- the USL did not bind it");
            return 0;
        }
        alogd("  gate: driver-ref (the claimed unit)", (long)drf);
    }
    return 1;
}

/* ---------------------------------------------------------------------------------------------
 * THE ACTUAL WORK, at task level, post-boot. This is the probe's proven sequence with the operator
 * removed. Every step that could crash is gated, and the one step that WILL crash if skipped -- the
 * DCE plant -- refuses to let us continue when it fails.
 * --------------------------------------------------------------------------------------------- */
static void activate_esata(void)
{
    RegEntryID node;
    DriverRefNum claimedRef = 0;
    DriverEntryPointPtr goodMain = 0;
    sil_dce_result res;
    short mine[8]; int nmine = 0;
    OSErr err;

    beacon(kActNmFired, 0);
    alog("=== SiI3512 activator: NM response, task level, post-boot ===");

    if (find_sil_node(&node) != noErr) {
        alog("no SiI3512 in the Name Registry -- nothing to do");
        return;
    }
    /* ★★★★★ RUN 2 (2026-08-18) -- DO NOT TRUST THE NODE'S 'driver-ref' HERE. IT IS OURS, NOT THE
     * DRIVER'S. InstallMe installs this activator onto the SAME Name Registry node as the eSATA
     * driver, and InstallDriverFromMemory OVERWRITES that node's driver-ref with the newly installed
     * unit's refNum. Run 2's logs caught it exactly: InstallMe read driver-ref = -52 (the driver) and
     * was handed activator refNum = -74; the NM response then read driver-ref back as -74 and
     * OpenInstalledDriver(-74) opened THE ACTIVATOR ITSELF -- which returns noErr for kOpen, so it
     * looked like a clean success while the eSATA driver was never opened at all. Hence
     * "no drives added": no kOpen, no bring-up, no AddDrive.
     * ⇒ The refNum now comes from the DCE the PLANT matched, keyed on the driver NAME, which cannot be
     * confused this way. We read driver-ref only to REPORT it, never to act on it.
     * (USB2 never hit this because it activates via LoadUIMForEntry and never consults driver-ref.) */
    {   short drf = 0; RegPropertyValueSize sz = (RegPropertyValueSize)sizeof(drf);
        if (RegistryPropertyGet(&node, "driver-ref", &drf, &sz) == noErr)
            alogd("node 'driver-ref' says (INFORMATIONAL ONLY -- may be the activator)", (long)drf);
    }
    beacon(kActNodeFound, 0);

    /* [1] The HEALTHY binding. ⚠ This -- not the unit table's -- is the plant target. v125b dumped
     * both: this one is a real transition vector {code, TOC}; the unit entry's fragMain held raw
     * PowerPC instructions, and dispatching through it is the PC=0x00000008 crash. */
    {   CFragConnectionID cid = 0; DriverDescriptionPtr dsc = 0;
        err = GetDriverForDevice(&node, &cid, &goodMain, &dsc);
        alogd("GetDriverForDevice err (0=ok)", (long)err);
        alogx("  healthy fragMain (the plant target)", (unsigned long)goodMain);
        if (err != noErr || goodMain == 0) {
            alog("no healthy fragMain -- REFUSING to open (that jump is the 00000008 crash)");
            beacon(kActHaveMain, (long)err);
            return;
        }
    }

    /* [2d] Plant the DCE dispatch vector. The driver cannot do this for itself: every command
     * reaches it through the very vector that is broken, and the post-boot NM its kInitialize tries
     * to arm cannot install that early in boot. That is precisely why this extension exists. */
    beacon(kActHaveMain, 0);
    res.found = 0; res.planted = 0; res.dce = 0; res.before = 0; res.after = 0;
    (void)sil_dce_plant((void *)goodMain, &res);
    alogd("DCE plant: entries found", res.found);
    alogd("DCE plant: entries planted", res.planted);
    alogx("  dCtlWindow before", res.before);
    alogx("  dCtlWindow after ", res.after);
    alogd("  the driver's OWN refNum, from the matched DCE (+0x18)", (long)res.refNum);
    if (res.planted == 0) {
        alog("NOTHING PLANTED -- REFUSING to open. A log line beats a MacsBug.");
        beacon(kActPlanted, -1);
        return;
    }
    if (res.refNum == 0) {
        alog("planted, but the DCE carried no refNum -- REFUSING to open (nothing safe to open)");
        beacon(kActPlanted, -2);
        return;
    }
    claimedRef = (DriverRefNum)res.refNum;      /* the ONLY value we act on */

    /* [3] Open. SetZone(SystemZone()) for the same reason the probe does it: anything the open
     * allocates must outlive whatever process happens to be hosting SystemTask right now. */
    beacon(kActPlanted, res.planted);
    {   THz oldZone = GetZone();
        SetZone(SystemZone());
        err = OpenInstalledDriver(claimedRef, fsRdWrPerm);
        SetZone(oldZone);
        beacon(kActOpened, (long)err);
        alogd("OpenInstalledDriver result (0=ok)", (long)err);
        if (err != noErr) {
            alog("open failed -- see 'SiI3512 Driver Log'; nothing further attempted");
            return;
        }
    }

    /* [4] Which drive-queue entries are ours? kOpen's AddDrive has run by now. */
    {   QHdrPtr q = GetDrvQHdr();
        DrvQElPtr el = q ? (DrvQElPtr)q->qHead : 0;
        int total = 0;
        while (el && nmine < 8 && total < 24) {
            if (el->dQRefNum == claimedRef) {
                mine[nmine++] = el->dQDrive;
                alogd("  our drive number", (long)el->dQDrive);
            }
            el = (DrvQElPtr)el->qLink;
            total++;
        }
    }
    beacon(kActDrives, (long)nmine);
    if (nmine == 0) { alog("no drives added -- see 'SiI3512 Driver Log'"); return; }

    /* [5] Mount. OS 9's own HFS mounter -- the aperture-at-mount path that claiming keeps alive. */
    {   int i; long j;
        for (i = 0; i < nmine; i++) {
            ParamBlockRec pb; UInt8 *p = (UInt8 *)&pb;
            for (j = 0; j < (long)sizeof(pb); j++) p[j] = 0;
            pb.volumeParam.ioVRefNum = mine[i];
            err = PBMountVol((ParmBlkPtr)&pb);
            beacon(kActMounted, (long)err);
            alogd("PBMountVol result (0=ok, -55=already mounted)", (long)err);
            if (err == noErr || err == volOnLinErr) {
                ParamBlockRec vp; UInt8 *q2 = (UInt8 *)&vp; Str255 vn;
                for (j = 0; j < (long)sizeof(vp); j++) q2[j] = 0;
                vn[0] = 0;
                vp.volumeParam.ioNamePtr = vn;
                vp.volumeParam.ioVRefNum = mine[i];
                vp.volumeParam.ioVolIndex = 0;
                if (PBGetVInfo(&vp, false) == noErr) {
                    char nb[64]; int k;
                    for (k = 0; k < vn[0] && k < 62; k++) nb[k] = (char)vn[k + 1];
                    nb[k] = 0;
                    alog("  >>> MOUNTED <<<");
                    alog(nb);
                }
            }
        }
    }
    alog("=== activation complete ===");
}

/* The NM response itself. Resolves through the INSTALLED instance's TOC, which the Device Manager
 * keeps for the life of the boot. */
pascal void ResidentNMResponse(NMRecPtr nmReqPtr)
{
    if (nmReqPtr) (void)NMRemove(nmReqPtr);
    activate_esata();
}

/* ---------------------------------------------------------------------------------------------
 * Driver description. 'mtej' as every native driver we ship. driverRuntime 0x00000003 =
 * kDriverIsLoadedUponDiscovery | kDriverIsOpenedUponLoad, matching USB2's activator: this fragment
 * is a vehicle, not a device driver, so the DM should bring it straight up and call kInitialize.
 * (The eSATA DRIVER itself uses 0x05 -- expert control, no auto-open -- which is exactly why it
 * needs this extension to open it.)
 * --------------------------------------------------------------------------------------------- */
typedef struct { UInt8 len; char s[31]; } DStr31;
typedef struct { UInt8 a, b, c, d; } DNumVer;
typedef struct { OSType category, type; DNumVer version; } DServiceInfo;
typedef struct {
    OSType sig; UInt32 descVersion; DStr31 nameInfoStr; DNumVer typeVersion;
    UInt32 driverRuntime; DStr31 driverName; UInt32 reserved[8];
    UInt32 nServices; DServiceInfo service0;
} ResidentDriverDesc;

ResidentDriverDesc TheDriverDescription = {
    0x6d74656aUL /* 'mtej' */, 0,
    { 12, "sil3512,actv" }, { 1, 0, 0x80, 0 },
    0x00000003UL,
    { 15, "SiI3512Activate" }, { 0,0,0,0,0,0,0,0 }, 1,
    { 0x6e647276UL /*'ndrv'*/, 0x6d697363UL /*'misc'*/, { 1, 0, 0x80, 0 } }
};

/* kInitialize runs in the INSTALLED (DM-owned) copy, so ResidentNMResponse below resolves through
 * memory that survives boot. Descriptor and NMRec are forced into the system zone. */
static void arm_activation_nm(void)
{
    NMRecPtr nm; NMUPP upp;
    THz oldZone = GetZone();
    SetZone(SystemZone());
    upp = NewNMUPP((NMProcPtr)ResidentNMResponse);
    SetZone(oldZone);
    alogx("  NM response descriptor (SysZone; into the DM-owned copy)", (unsigned long)upp);
    if (upp == NULL) { alog("  NewNMUPP FAILED -- no activation this boot"); return; }
    nm = (NMRecPtr)NewPtrSysClear((Size)sizeof(NMRec));
    alogx("  NMRec (system heap)", (unsigned long)nm);
    if (nm == NULL) return;
    nm->qType    = nmType;
    nm->nmResp   = upp;
    nm->nmRefCon = 0x53693341UL;   /* 'Si3A' -- ours, distinct from USB2's 'Ersb' */
    {   OSErr ne = NMInstall(nm);
        beacon(kActNmArmed, (long)ne);
        alogd("  NMInstall err (0=ok; fires post-boot at task level)", (long)ne); }
}

/* Resident driver entry (main == DoDriverIO via patch-pef-main.py in the PEF rule). */
OSErr DoDriverIO(AddressSpaceID spaceID, IOCommandID cmdID,
                 IOCommandContents contents, IOCommandCode code, IOCommandKind kind)
{
    OSErr err = noErr;
    (void)spaceID; (void)contents;
    switch (code) {
        case kInitializeCommand:
            beacon(kActInitEntered, 0);
            alog("=== activator DoDriverIO kInitialize: DM-resident, arming the NM ===");
            arm_activation_nm();
            err = noErr; break;
        case kOpenCommand: case kCloseCommand:
        case kFinalizeCommand: case kSupersededCommand:
        case kReplaceCommand: case kKillIOCommand:  err = noErr; break;
        case kReadCommand: case kWriteCommand:      err = ioErr; break;
        case kControlCommand: err = noErr; break;
        case kStatusCommand:  err = statusErr; break;
        default:              err = paramErr; break;
    }
    if (kind & kImmediateIOCommandKind) return err;      /* the h91 native completion contract */
    return (OSErr)IOCommandIsComplete(cmdID, (short)err);
}

/* Synchronous, called ONCE by the 68K INIT via Mixed Mode from the TRANSIENT copy. After this
 * returns, that copy and its whole zone may die -- nothing post-boot points into them. */
void InstallMe(void)
{
    Handle h; Ptr img; Size sz; RegEntryID node; DriverRefNum ref = 0; OSErr err;

    /* This is the TRANSIENT copy -- the only code path that ever runs here. Point its log somewhere
     * else so it cannot collide with the resident copy's file (run 1's silent-blindness bug). */
    gLogName = (const unsigned char *)"\pSiI3512 Activate Log";
    alog("=== SiI3512 activator InstallMe (from the 68K INIT, via Mixed Mode) ===");

    if (find_sil_node(&node) != noErr) {
        alog("=== gate: no SiI3512 card in this machine -- extension doing nothing ===");
        return;
    }
    if (!rom_driver_bound(&node)) {
        alog("=== gate: the SiI3512 node carries no bound ROM driver, so the eSATA Mac OS ROM is");
        alog("=== not installed. This extension pairs with that ROM; doing nothing. Boot continues. ===");
        return;
    }

    h = Get1Resource('PPC ', 128);
    if (h == NULL) { alog("  Get1Resource('PPC ',128)==NULL -- cannot install"); return; }
    sz = GetHandleSize(h);
    alogx("  PEF size", (unsigned long)sz);
    HLock(h);
    img = NewPtrSys(sz);
    if (img == NULL) { alog("  NewPtrSys FAILED -- cannot install"); HUnlock(h); return; }
    BlockMoveData(*h, img, sz);
    HUnlock(h);

    /* Capture the driver's claim BEFORE we install, because installing destroys it (see below). */
    {   short drf = 0; RegPropertyValueSize psz = (RegPropertyValueSize)sizeof(drf);
        if (RegistryPropertyGet(&node, "driver-ref", &drf, &psz) == noErr) gDriverRef = drf;
    }

    err = (OSErr)InstallDriverFromMemory(img, (long)sz, "\pSiI3512Activate", &node, 48, 127, &ref);
    alogd("  InstallDriverFromMemory err (0 = resident; kInitialize has armed the NM)", (long)err);
    alogd("  activator refNum", (long)ref);

    /* ★★★★★ RUN 2 -- PUT THE NODE'S 'driver-ref' BACK. Installing onto this node overwrote it with OUR
     * refNum, which is how run 2 came to open the activator instead of the driver. The NM response no
     * longer trusts this property, so this restore is not what makes activation work -- it is here
     * because we corrupted shared state that OTHER things read: the probe app locates the claimed
     * driver through driver-ref (its [2] block and its whole ROM-claimed path), and a stale -74 there
     * would send the next diagnostic run chasing the wrong unit. Leave the Registry as we found it.
     * Best-effort: if the property is not writable, say so and carry on -- activation is unaffected. */
    if (err == noErr && gDriverRef != 0 && ref != 0 && gDriverRef != ref) {
        OSErr re = RegistryPropertySet(&node, "driver-ref", &gDriverRef, sizeof(gDriverRef));
        alogd("  restored the node's driver-ref to the DRIVER's unit; set err (0=ok)", (long)re);
        alogd("    value restored", (long)gDriverRef);
    }
}
