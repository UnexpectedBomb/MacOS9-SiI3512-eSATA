/*
 * sil_init.c -- the 68K INIT half of the app-less eSATA activator extension.
 *
 * Ported from usb2-ehci/resident/ehci_initdrv.c, which is the shipped, proven shape. Loads the PPC
 * activator fragment ('PPC ' 128), finds its InstallMe entry, and calls it SYNCHRONOUSLY via Mixed
 * Mode. InstallMe (PPC) then does the InstallDriverFromMemory that makes the activator resident in
 * the Device Manager's unit table -- DriverLoaderLib is PPC-only, so a 68K INIT cannot call it
 * directly, which is the whole reason for the PPC helper.
 *
 * ⚠ MUST use NewRoutineDescriptorTrap, NOT NewRoutineDescriptor. For classic 68K the plain call is a
 * no-op passthrough macro that returns theProc unchanged, so the "descriptor" would be InstallMe's
 * PPC TVector and JSR-ing it would execute PPC data as 68K -- an illegal instruction, and a confirmed
 * boot crash in the sister project (r2b1). The Trap version issues _MixedModeDispatch to allocate a
 * real descriptor. See [[reference_os9_init_resident_driver]].
 *
 * ⚠ CloseConnection HERE IS CORRECT, and this is worth stating because the opposite was once true.
 * Under the superseded r2b2R model the INIT held its CFM connection open forever, and closing it was
 * the bug. Under this model the loader copy is deliberately TRANSIENT: the resident copy is created
 * by InstallDriverFromMemory and owned by the Device Manager, so nothing post-boot points into this
 * connection and dropping it is right. Holding it is what produced USB2's boot-window crash family.
 *
 * Defensive throughout: every failure path just falls through and returns cleanly so the boot
 * proceeds. If this ever hangs a boot, the user recovers by holding Shift at startup (extensions off)
 * and removing the extension.
 */
#include <OSUtils.h>
#include <MacMemory.h>
#include <Resources.h>
#include <Gestalt.h>
#include <CodeFragments.h>
#include <MixedMode.h>
#include <Files.h>
#include "Retro68Runtime.h"

enum { uppInstallMeProcInfo = kCStackBased };   /* void InstallMe(void) */

static short gLog = 0;
static void L(const char *s)
{
    long n = 0, z = 1;
    if (!gLog) {
        FSSpec sp;
        (void)FSMakeFSSpec(0, 0, "\pSiI3512 INIT Log", &sp);
        (void)FSpDelete(&sp);
        if (FSpCreate(&sp, 'ttxt', 'TEXT', 0) == noErr) (void)FSpOpenDF(&sp, fsRdWrPerm, &gLog);
    }
    if (gLog) {
        while (s[n]) n++;
        (void)FSWrite(gLog, &n, (Ptr)s);
        (void)FSWrite(gLog, &z, (Ptr)"\r");
        (void)FlushVol(0, 0);
    }
}
static void Lx(const char *label, unsigned long v)
{
    char b[96]; int i = 0, j; static const char hx[] = "0123456789abcdef";
    while (label[i] && i < 72) { b[i] = label[i]; i++; }
    b[i++] = ' '; b[i++] = '0'; b[i++] = 'x';
    for (j = 28; j >= 0; j -= 4) b[i++] = hx[(v >> j) & 0xF];
    b[i] = 0; L(b);
}

void _start(void)
{
    long cfmAttr = 0;
    Handle h = NULL;
    CFragConnectionID connID = (CFragConnectionID)0;
    Ptr mainAddr; Str255 errName;
    Ptr symAddr; CFragSymbolClass symClass;
    UniversalProcPtr upp;
    OSErr err;
    Boolean haveConn = false;

    RETRO68_RELOCATE();
    Retro68CallConstructors();

    L("=== SiI3512 activator: 68K INIT _start ran ===");

    /* Gate on CFM: calling the CFM glue on a machine without it crashes with an illegal A-trap. */
    if (Gestalt(gestaltCFMAttr, &cfmAttr) != noErr) { L("Gestalt(CFM) FAILED"); goto done; }
    if (!(cfmAttr & (1L << gestaltCFMPresent)))      { L("CFM NOT present"); goto done; }

    h = Get1Resource('PPC ', 128);
    if (h == NULL) { L("Get1Resource('PPC ',128) == NULL"); goto done; }
    HLock(h);

    /* Transient load, purely to call InstallMe. The RESIDENT copy is created inside InstallMe by
     * InstallDriverFromMemory and owned by the Device Manager, so this connection is disposable. */
    err = GetMemFragment(*h, GetHandleSize(h), "\pSiI3512ActivateLoader", kPrivateCFragCopy,
                         &connID, &mainAddr, errName);
    Lx("GetMemFragment err (0=ok)", (unsigned long)(long)err);
    if (err != noErr) goto done;
    haveConn = true;

    err = FindSymbol(connID, "\pInstallMe", &symAddr, &symClass);
    Lx("FindSymbol(InstallMe) err (0=ok)", (unsigned long)(long)err);
    if (err != noErr) goto done;

    upp = NewRoutineDescriptorTrap((ProcPtr)symAddr, uppInstallMeProcInfo, kPowerPCISA);
    Lx("InstallMe descriptor (must differ from symAddr)", (unsigned long)upp);
    if (upp == NULL) goto done;

    L(">>> calling InstallMe (gates on the ROM claim, then installs the resident activator) <<<");
    (*(void (*)(void))upp)();
    L("<<< InstallMe returned -- boot continues; see 'SiI3512 Activate Log' >>>");
    DisposeRoutineDescriptorTrap(upp);

done:
    if (haveConn) (void)CloseConnection(&connID);   /* transient loader connection -- see header */
    if (h) HUnlock(h);
    Retro68FreeGlobals();
}
