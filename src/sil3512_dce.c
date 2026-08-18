/*
 * sil3512_dce.c -- THE UNIT-TABLE DCE REPAIR, IN ONE PLACE.
 *
 * Extracted from sil3512_os.c at v126 so that all THREE consumers compile the same bytes: the
 * driver, the probe app, and the app-less activator extension. Before the extraction the walk lived
 * inside sil3512_os.c, which the activator cannot link without dragging in the entire PCI/DMA/disk
 * engine; the alternative -- a second copy in the extension -- is exactly the drift this project
 * keeps paying for (SIL_PROBE_VER drifted three times, gHealth.ver was stuck at 104 for six builds).
 * One implementation, three builds, no copies.
 *
 * WHY THIS EXISTS AT ALL. DriverLoaderLib dispatches a native driver's open through the DoDriverIO
 * UPP stashed in its DCE's dCtlWindow (+0x1E), and the USL's ROM-load path never fills it. v71
 * diagnosed it, v72 fixed it, and v125b proved it on hardware from a ROM-claimed driver:
 *     found=1 planted=1  BEFORE=0x0021D3D0  AFTER=0x003F92E0  -> OpenInstalledDriver=0 -> 'eSATA'
 * The reason the repair MUST come from outside the driver is in sil3512.h: every command reaches the
 * driver through the very vector that is broken, so the driver cannot heal itself. kInitialize is the
 * one exception (the USL calls it directly), but the post-boot NM it arms cannot install that early
 * in boot, before the Notification Manager exists -- the plain-ROM boot wrote no log at all.
 *
 * ⚠ THE TARGET MATTERS AS MUCH AS THE WALK. Pass the fragMain from GetDriverForDevice, NOT the one in
 * the unit-table entry. v125b dumped both: GetDriverForDevice gave 0x01C37660 = {code 0x0013028C,
 * TOC 0x01C376A8}, a proper transition vector, while the unit entry's fragMain (0x0021E610) held raw
 * PowerPC instructions (3B820374 7FC3F378 389C000A). The malformed one is what crashed v125 at
 * PC 0x00000008 -- the v71 disease with a new value (v71 saw 0x00000080 and crashed at PC 0x80).
 */
#include <MacTypes.h>
#include <MacMemory.h>
#include <MixedMode.h>
#include "sil3512.h"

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
    short  firstRef = 0;

    if (out) { out->found = 0; out->planted = 0; out->dce = 0; out->before = 0; out->after = 0;
               out->refNum = 0; }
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
        if (!firstDce) {
            unsigned char *rp = (unsigned char *)dce + 0x18;   /* dCtlRefNum */
            firstDce = (UInt32)dce; before = v;
            /* Byte math, not a struct load: Toolbox structures are mac68k-aligned. */
            firstRef = (short)(((unsigned short)rp[0] << 8) | (unsigned short)rp[1]);
        }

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
               out->dce = firstDce; out->before = before; out->after = after;
               out->refNum = firstRef; }
    return planted;
}
