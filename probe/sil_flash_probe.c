/* sil_flash_probe.c -- READ THE SiI3512's BOOT FLASH FROM OS 9, THROUGH THE CONTROLLER.
 *
 * ★★★★★ WHY THIS EXISTS. The LaCie card carries a SOLDERED 29LV040A (4 Mbit = 512 KB) and we have
 * ZERO copies of it. That is the only asset in this project that cannot be rebuilt from source, and
 * every goal-3 (boot-from-card) path begins by writing that part. The documented way to read it is
 * flashrom's `satasii` programmer on a PC with a legacy PCI slot booted to FreeDOS. This app does the
 * same job from OS 9, because the SiI3512 exposes the flash through two BAR5 registers we already map.
 *
 * PROTOCOL -- from the datasheet, not inferred (SiI-DS-0102-D, "Flash Memory Address - Command +
 * Status" p.64 and "Flash and EEPROM Programming Sequences" p.126), cross-checked against flashrom's
 * satasii.c which agrees field for field:
 *
 *   BAR5 + 0x50  Flash Memory Address - Command + Status   R/W   reset 0x0800_0000
 *     bit [27]     Memory Init Done  (RO) -- the power-on init sequence has completed
 *     bit [26]     Mem Init          (RO) -- a CORRECT DATA SEQUENCE WAS READ FROM THE FLASH
 *     bit [25]     Mem Access Start  (RW) -- set to start an access; the CHIP clears it when done
 *     bit [24]     Mem Access Type   (RW) -- 1 = READ, 0 = WRITE
 *     bit [18:00]  Memory Address    (RW) -- 19 bits = 512 KB, exactly our part
 *   BAR5 + 0x54  Flash Memory Data                        R/W   reset 0x0000_FFFF
 *     bit [07:00]  Memory Data
 *
 * ⚠ WHY 0x50/0x54 ARE SAFE TO TOUCH. They are not in our register map (ours runs SYSCFG 0x48, then
 * nothing until the taskfile at 0x80) and the datasheet gives them no second function -- no DMA, no
 * arbitration, no FIFO. Writing the command register cannot perturb the data path.
 *
 * ⚠⚠ THIS BINARY CONTAINS NO FLASH-WRITE CODE PATH. Not a disabled one, not a gated one -- there is
 * no function here that clears bit 24. That is deliberate and it is the strongest guarantee available:
 * a read loop physically cannot program or erase a 29LV040A, because that part only enters program or
 * erase mode after the 0xAA/0x55 unlock command sequence, which nothing here can issue.
 * [[feedback_measure_every_direction_before_enabling]] -- the write direction is not measured, so the
 * write direction is not present.
 *
 * ⚠ IT LINKS NO DRIVER SOURCES, exactly like the census app. It installs nothing, opens no driver,
 * mounts nothing and issues no ATA command. It walks the Name Registry for the node, takes BAR5's
 * OF-mapped logical address, and reads. Run it with the eSATA volume idle (the flash interface is
 * independent of the data path, but sharing a chip with an active DMA engine buys nothing).
 *
 * THE ORACLES, which are why this run cannot come back ambiguous
 * ([[feedback_test_content_not_return_codes]]). f1 shipped with ONE and it was the wrong one:
 *   A: the datasheet fixes the top three flash bytes as 0xAA / 0x55 / -- / 0x55 (Table 12). But that
 *      only holds IF THE CARD HAS AN AUTO-INIT BLOCK, and this one does not -- its top 16 bytes are
 *      unprogrammed. Bit 26 of 0x50 reports exactly that, and f1 printed bit 26 = 0 one screen ABOVE
 *      declaring the read broken. The oracle failed for a reason unrelated to what it was testing,
 *      and it suppressed the dump on a run whose read was demonstrably perfect.
 *   B: the PCI expansion ROM's 'PCIR' structure carries the vendor and device IDs -- and we reached
 *      this card by matching those SAME two values in the Name Registry. Two unrelated paths agreeing
 *      on 0x1095/0x3512 is not something a broken read produces.
 * B is the authoritative gate; either passing is sufficient. A missing auto-init block is a fact
 * about the CARD, a bad PCIR is a fact about our READ, and only the second should stop a dump.
 * ⇒ THE GENERAL RULE THIS COST US A RUN TO LEARN: an oracle must not be able to fail for a reason
 * unrelated to what it tests, and the strongest oracle is one an INDEPENDENT path can confirm.
 *
 * WHAT IT REPORTS
 *   1. BAR5+0x50 decoded -- in particular bit 26, which is the chip telling us whether it found a
 *      valid signature in this card's flash at power-on.
 *   2. The 16-byte auto-init block per Table 12: flash speed, and the PCI Device ID / Class Code /
 *      Subsystem IDs / SerialATA PHY Config that this flash pushes into config space at reset.
 *   3. The PCI expansion-ROM header chain: whether there is an option ROM at all and, for each image,
 *      its CODE TYPE -- 0 = x86 BIOS, **1 = Open Firmware FCode**. That single byte settles the
 *      question our own notes only ever inferred: does this card carry Mac-usable FCode?
 *   4. On oracle pass: the full 512 KB to "SiI3512 Flash Dump.bin" in the System Folder.
 */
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
#include <Timer.h>
#include <NameRegistry.h>

#define kFontIDMonaco 4
#define SIL_FLASH_VER "f3"

/* --- the two flash registers, and the bits, straight from the datasheet ----- */
#define kFlashCmdReg      0x50UL
#define kFlashDataReg     0x54UL
#define kFlashInitDone    (1UL << 27)   /* RO: power-on init sequence finished        */
#define kFlashMemInit     (1UL << 26)   /* RO: a correct data sequence was read       */
#define kFlashStart       (1UL << 25)   /* RW: set to begin; chip clears when done    */
#define kFlashTypeRead    (1UL << 24)   /* RW: 1 = read. We never clear this.         */
#define kFlashAddrMask    0x0007FFFFUL  /* bits [18:00] -- 512 KB                     */
/* Preserve the reserved and read-only bits on a read-modify-write, clear address + command.
 * Bits [31:28] and [23:19] are reserved-read-zero and 27/26 are read-only, so this is belt and
 * braces; it is also exactly what flashrom does, and matching known-good code costs nothing. */
#define kFlashKeepMask    0xFCF80000UL

#define kFlashSize        0x00080000UL  /* 512 KB = the 19-bit address space          */
#define kAutoInitBytes    16            /* Table 12: 0x7FFFF down to 0x7FFF0          */

/* OF "assigned-addresses" entry = 5 x UInt32; phys.hi low byte = the BAR's config offset,
 * bits 24-25 = address space (2 = mem32, 3 = mem64). Same decode as the driver's map_bar5. */
#define kAddrEntryWords   5
#define AA_REG(physhi)    ((physhi) & 0xFF)
#define AA_SPACE(physhi)  (((physhi) >> 24) & 0x3)
#define kPCIBAR5Reg       0x24

/* --- byte-reversing MMIO. The card's registers are little-endian; the CPU is not. --------------- */
static inline UInt32 fl_r32(volatile void *base, UInt32 off)
{
    volatile UInt8 *p = (volatile UInt8 *)base + off;
    UInt32 v;
    __asm__ __volatile__("lwbrx %0,0,%1" : "=r"(v) : "r"(p) : "memory");
    return v;
}
static inline void fl_w32(volatile void *base, UInt32 off, UInt32 v)
{
    volatile UInt8 *p = (volatile UInt8 *)base + off;
    __asm__ __volatile__("stwbrx %0,0,%1" : : "r"(v), "r"(p) : "memory");
}

/* --- Pascal-string helpers + the log, same shape as the census app ----------- */
static void PCat(Str255 d, const char *s){ short l=d[0]; while(*s&&l<255)d[++l]=(unsigned char)*s++; d[0]=(unsigned char)l; }
static void PCatDec(Str255 d, long v){ char t[12]; short n=0; unsigned long u;
  if(v<0){ if(d[0]<255) d[++d[0]]='-'; u=(unsigned long)(-v); } else u=(unsigned long)v;
  if(!u){ PCat(d,"0"); return; } while(u){ t[n++]=(char)('0'+(u%10)); u/=10; }
  while(n>0&&d[0]<255) d[++d[0]]=t[--n]; }
static void PCatHex(Str255 d, unsigned long v, int digits){ static const char h[]="0123456789ABCDEF";
  int i; for(i=digits-1;i>=0;i--) if(d[0]<255) d[++d[0]]=(unsigned char)h[(v>>(i*4))&0xF]; }

static short gLogRef=0, gLogVol=0; static long gLogDir=0;
static Str255 gLines[160]; static short gN=0;

static void LogOpen(void){ FSSpec sp;
  if(FindFolder(kOnSystemDisk,kSystemFolderType,kDontCreateFolder,&gLogVol,&gLogDir)!=noErr) return;
  if(FSMakeFSSpec(gLogVol,gLogDir,"\pSiI3512 Flash Probe Log",&sp)==noErr) FSpDelete(&sp);
  if(FSpCreate(&sp,'ttxt','TEXT',smSystemScript)!=noErr) return;
  if(FSpOpenDF(&sp,fsRdWrPerm,&gLogRef)!=noErr) gLogRef=0; }
/* Every line is flushed. A late crash must never cost us the lines already produced -- this project
 * has lost a run to exactly that. */
static void Out(Str255 s){
  if(gLogRef){ long len=s[0]; char cr='\r'; FSWrite(gLogRef,&len,&s[1]); len=1; FSWrite(gLogRef,&len,&cr); FlushVol(NULL,gLogVol); }
  if(gN<160){ BlockMoveData(s,gLines[gN],(long)s[0]+1); gN++; } }
static void Say(const char *s){ Str255 L; L[0]=0; PCat(L,s); Out(L); }
static void Say1(const char *s, unsigned long v){ Str255 L; L[0]=0; PCat(L,s); PCatDec(L,(long)v); Out(L); }
static void SayH(const char *s, unsigned long v, int digits){ Str255 L; L[0]=0; PCat(L,s); PCat(L,"0x"); PCatHex(L,v,digits); Out(L); }

/* --- the flash read, and nothing but the read ------------------------------- */

static volatile void *gBar5 = 0;
static UInt32 gWaitTimeouts = 0, gWorstWaitUs = 0;

static UInt32 NowUs(void){ UnsignedWide w; Microseconds(&w); return w.lo; }

/* Poll bit 25 until the chip clears it. Bounded two ways: a microsecond deadline and an iteration
 * cap. [[reference_os9_delay_granularity_trap]] -- no Delay() anywhere near a data path; Delay(1) is
 * 16.7 ms and would make a 512 KB dump take two and a half hours. A tight spin is correct here: the
 * datasheet's whole auto-init cycle is 9.6 us, so a single byte access is far below that. */
static UInt32 FlashWaitIdle(void)
{
    UInt32 t0 = NowUs(), ctrl, i = 0;
    for (;;) {
        ctrl = fl_r32(gBar5, kFlashCmdReg);
        if (!(ctrl & kFlashStart)) {
            UInt32 el = NowUs() - t0;
            if (el > gWorstWaitUs) gWorstWaitUs = el;
            return ctrl;
        }
        if (++i > 200000UL || (NowUs() - t0) > 100000UL) {   /* 100 ms is enormous for this */
            gWaitTimeouts++;
            return ctrl;
        }
    }
}

/* Read one byte. Bit 24 is SET unconditionally -- this is the only access primitive in the app. */
static UInt8 FlashReadByte(UInt32 addr)
{
    UInt32 ctrl = FlashWaitIdle();
    ctrl &= kFlashKeepMask;
    ctrl |= kFlashStart | kFlashTypeRead | (addr & kFlashAddrMask);
    fl_w32(gBar5, kFlashCmdReg, ctrl);
    (void)FlashWaitIdle();
    return (UInt8)(fl_r32(gBar5, kFlashDataReg) & 0xFF);
}

/* --- find the card and its BAR5, from an app, with no driver code ----------- */

static OSStatus FindNode(RegEntryID *outNode)
{
    RegEntryIter cookie; RegEntryID entry; Boolean done=false, first=true; OSStatus err;
    err = RegistryEntryIterateCreate(&cookie);
    if (err != noErr) return err;
    for (;;) {
        UInt32 vid=0, did=0; RegPropertyValueSize sz;
        /* ⚠ [[reference_os9_nameregistry_iterate]]: the FIRST call takes kRegIterDescendants and every
         * call after it takes kRegIterContinue. Passing kRegIterDescendants every time returns only
         * top-level roots -- zero nodes -- and reads exactly like absent hardware. */
        err = RegistryEntryIterate(&cookie, first ? kRegIterDescendants : kRegIterContinue, &entry, &done);
        first = false;
        if (err != noErr || done) break;
        sz = sizeof(vid);
        if (RegistryPropertyGet(&entry, "vendor-id", &vid, &sz) != noErr) continue;
        if ((vid & 0xFFFF) != 0x1095) continue;
        sz = sizeof(did);
        if (RegistryPropertyGet(&entry, "device-id", &did, &sz) != noErr) continue;
        if ((did & 0xFFFF) != 0x3512) continue;
        *outNode = entry;
        RegistryEntryIterateDispose(&cookie);
        return noErr;
    }
    RegistryEntryIterateDispose(&cookie);
    return -1;
}

/* App-side property read: NewPtr, not PoolAllocateResident (that is DriverServices, not ours). */
static OSStatus GetProp(RegEntryID *node, const char *name, void **outBuf, RegPropertyValueSize *outSize)
{
    RegPropertyValueSize size = 0; void *buf; OSStatus err;
    err = RegistryPropertyGetSize(node, name, &size);
    if (err != noErr) return err;
    buf = NewPtr((Size)size);
    if (buf == NULL) return memFullErr;
    err = RegistryPropertyGet(node, name, buf, &size);
    if (err != noErr) { DisposePtr((Ptr)buf); return err; }
    *outBuf = buf; *outSize = size;
    return noErr;
}

static OSStatus MapBar5(RegEntryID *node)
{
    UInt32 *aa=NULL, *la=NULL; RegPropertyValueSize aaSize=0, laSize=0;
    UInt32 i, nEntries; OSStatus result = paramErr;
    if (GetProp(node, "assigned-addresses", (void **)&aa, &aaSize) != noErr) return paramErr;
    if (GetProp(node, "AAPL,address", (void **)&la, &laSize) != noErr) { DisposePtr((Ptr)aa); return paramErr; }
    nEntries = (UInt32)aaSize / (kAddrEntryWords * sizeof(UInt32));
    for (i = 0; i < nEntries && (i * sizeof(UInt32)) < (UInt32)laSize; i++) {
        UInt32 physHi = aa[i * kAddrEntryWords];
        if (AA_REG(physHi) == kPCIBAR5Reg && AA_SPACE(physHi) >= 2) {
            gBar5 = (volatile void *)la[i];
            result = noErr;
            break;
        }
    }
    DisposePtr((Ptr)aa); DisposePtr((Ptr)la);
    return result;
}

/* --- the whole-flash dump, written only after the oracle passes ------------- */

static void DumpWholeFlash(void)
{
    FSSpec sp; short ref=0; UInt32 addr=0; static UInt8 buf[4096]; Str255 L;
    UInt32 t0, secs;
    if (FSMakeFSSpec(gLogVol, gLogDir, "\pSiI3512 Flash Dump.bin", &sp) == noErr) FSpDelete(&sp);
    if (FSpCreate(&sp, 'ttxt', 'BINA', smSystemScript) != noErr) { Say("!! could not create the dump file"); return; }
    if (FSpOpenDF(&sp, fsRdWrPerm, &ref) != noErr) { Say("!! could not open the dump file"); return; }
    t0 = NowUs();
    while (addr < kFlashSize) {
        UInt32 n = 0; long len;
        while (n < sizeof(buf) && addr < kFlashSize) buf[n++] = FlashReadByte(addr++);
        len = (long)n;
        if (FSWrite(ref, &len, buf) != noErr) { Say("!! write error, dump is INCOMPLETE"); break; }
    }
    FlushVol(NULL, gLogVol);
    FSClose(ref);
    secs = (NowUs() - t0) / 1000000UL;
    L[0]=0; PCat(L,"  wrote "); PCatDec(L,(long)addr);
    PCat(L," bytes to 'SiI3512 Flash Dump.bin' in "); PCatDec(L,(long)secs); PCat(L," s"); Out(L);
}

int main(void)
{
    WindowPtr win; Rect bounds; EventRecord evt; short i, y;
    RegEntryID node; UInt32 ctrl;
    UInt8 hdr[kAutoInitBytes], rom[512];
    /* ★★★★★ f2 -- TWO ORACLES, AND THE f1 RUN PROVED WHY ONE WAS NOT ENOUGH.
     * f1 gated the dump on the auto-init signature alone. On this card that block is UNPROGRAMMED
     * (all FF) -- and bit 26 SAID SO, in the line printed immediately above the oracle: the chip
     * itself reported that it found no valid sequence at power-on. So the oracle failed for a reason
     * that had nothing to do with whether our read works, and it suppressed a dump from a run whose
     * read was demonstrably perfect (a correct 'PCIR' + 0x1095 + 0x3512 came back in the very next
     * step, and there were zero wait timeouts).
     * ⇒ RULE, and it generalises past this app: AN ORACLE MUST NOT BE ABLE TO FAIL FOR A REASON
     * UNRELATED TO WHAT IT TESTS, and the strongest oracle is one an INDEPENDENT path can confirm.
     * Oracle B is that: the expansion ROM's PCIR structure carries the vendor and device IDs, and we
     * reached this card through the Name Registry by matching those same two values -- two unrelated
     * paths agreeing on 0x1095/0x3512 cannot both be a coincidence of a broken read.
     * Either oracle passing is sufficient. A missing auto-init block is a fact about the CARD; a bad
     * PCIR is a fact about our READ. */
    int oracleA = 0;   /* auto-init signature AA/55/../55 -- only meaningful if bit 26 is set */
    int oracleB = 0;   /* expansion ROM: 55 AA + 'PCIR' + vendor/device matching the node    */

    InitGraf(&qd.thePort); InitFonts(); InitWindows(); InitMenus();
    TEInit(); InitDialogs(NULL); InitCursor();
    LogOpen();

    bounds.left=8; bounds.top=40; bounds.right=8+660; bounds.bottom=40+680;
    win=NewWindow(NULL,&bounds,"\pSiI3512 Flash Probe " SIL_FLASH_VER " - READ ONLY, no write path exists",
                  true,documentProc,(WindowPtr)-1L,false,0);
    if(win){ SetPort((GrafPtr)win); TextFont(kFontIDMonaco); TextSize(9); }

    Say("=== SiI3512 BOOT FLASH PROBE " SIL_FLASH_VER " (read-only; contains no flash-write code) ===");
    Say("  Protocol from SiI-DS-0102-D p.64/p.126; agrees with flashrom satasii.c field for field.");
    Say("");

    /* ---- 1. find the card ---- */
    if (FindNode(&node) != noErr) {
        Say("!! No 1095,3512 node in the Name Registry. Card absent, or the iterate failed.");
        Say("   (If the card IS installed, suspect the kRegIterContinue trap -- but this app uses it.)");
        goto idle;
    }
    Say("[1] found the SiI3512 node");
    if (MapBar5(&node) != noErr || gBar5 == 0) {
        Say("!! Could not get BAR5's logical address from assigned-addresses + AAPL,address.");
        goto idle;
    }
    /* A garbage or misaligned address would bus-error on the very first read, which reads as "the
     * card is dead" rather than "the property was wrong". Cheap gate; the address is printed either
     * way so a plausible-but-wrong value is still visible in the log. */
    if (((unsigned long)gBar5 & 3UL) != 0UL) {
        SayH("!! BAR5 logical address is not 4-byte aligned: ", (unsigned long)gBar5, 8);
        Say("   Refusing to do MMIO. Something is wrong with the property pairing, not the card.");
        goto idle;
    }
    SayH("[2] BAR5 logical address = ", (unsigned long)gBar5, 8);
    Say("    ⚠ the first MMIO read follows. If the app dies here, an OF logical address is not");
    Say("      reachable from an application context and the probe must move into the driver.");

    /* ---- 3. the command/status register, decoded ---- */
    ctrl = fl_r32(gBar5, kFlashCmdReg);
    SayH("[3] BAR5+0x50 (Flash Memory Address - Command + Status) = ", ctrl, 8);
    Say1("      bit 27 Memory Init Done = ", (ctrl & kFlashInitDone) ? 1 : 0);
    Say1("      bit 26 Mem Init (valid sequence read from flash) = ", (ctrl & kFlashMemInit) ? 1 : 0);
    Say1("      bit 25 Mem Access Start (busy) = ", (ctrl & kFlashStart) ? 1 : 0);
    Say1("      bit 24 Mem Access Type (1=read) = ", (ctrl & kFlashTypeRead) ? 1 : 0);
    if (!(ctrl & kFlashMemInit)) {
        Say("    ⚠ bit 26 CLEAR. At power-on the chip did NOT read a valid 0xAA/0x55 signature from");
        Say("      the flash. That means EITHER no flash is wired to the flash interface, OR it is");
        Say("      present but blank/garbage at the top. The reads below will tell us which -- they");
        Say("      are harmless either way, so we continue rather than guessing.");
    }

    /* ---- 4. the auto-init block, and the oracle ---- */
    Say("");
    Say("[4] AUTO-INIT BLOCK (Table 12: 0x7FFFF down to 0x7FFF0)");
    for (i = 0; i < kAutoInitBytes; i++) hdr[i] = FlashReadByte(kFlashSize - 1 - (UInt32)i);
    { Str255 L; L[0]=0; PCat(L,"    raw:");
      for (i = 0; i < kAutoInitBytes; i++) { PCat(L," "); PCatHex(L,hdr[i],2); } Out(L); }
    /* ORACLE A. We knew these three before we read them -- IF the block exists at all. */
    oracleA = (hdr[0] == 0xAA && hdr[1] == 0x55 && hdr[3] == 0x55);
    if (oracleA) {
        Say("    ==> SIGNATURE CORRECT (AA / 55 / .. / 55). The read protocol, the byte-swapping and");
        Say("        the address mapping are all PROVEN by data we predicted in advance.");
        SayH("      D02 flash speed byte = ", hdr[2], 2);
        Say(        (hdr[2] == 0xAA) ? "         (0xAA = 120 ns device)" : "         (not 0xAA = 240 ns device)");
        SayH("      PCI Device ID from flash        = ", ((unsigned long)hdr[5] << 8) | hdr[4], 4);
        /* D07 = class [23:16] = base class, D06 = class [15:08] = subclass. The programming-interface
         * byte is NOT loadable from flash, so this is base+sub only, not the full 24-bit class code. */
        SayH("      PCI class base+sub from flash   = ", ((unsigned long)hdr[7] << 8) | hdr[6], 4);
        SayH("      PCI Subsystem Vendor ID         = ", ((unsigned long)hdr[9] << 8) | hdr[8], 4);
        SayH("      PCI Subsystem ID                = ", ((unsigned long)hdr[11] << 8) | hdr[10], 4);
        SayH("      SerialATA PHY Config [31:00]    = ",
             ((unsigned long)hdr[15] << 24) | ((unsigned long)hdr[14] << 16) |
             ((unsigned long)hdr[13] << 8)  |  (unsigned long)hdr[12], 8);
        Say("      ^ the PHY config word is loaded into the chip at every reset and we have never");
        Say("        read it. Record it before anything is ever written to this part.");
    } else if (!(ctrl & kFlashMemInit)) {
        /* The f1 case, and it is NOT a failure: bit 26 predicted this before we read a byte. */
        Say("    ==> NO AUTO-INIT BLOCK, exactly as bit 26 predicted above. This is a fact about the");
        Say("        CARD, not about our read: the top of the flash is unprogrammed, so the chip");
        Say("        loads nothing into config space at reset and the device ID, class code and PHY");
        Say("        config are all silicon defaults. Nothing here is wrong. The dump gate is");
        Say("        oracle B below, which does not depend on this block existing.");
    } else {
        Say("    ==> SIGNATURE WRONG WHILE BIT 26 IS SET -- the chip says it read a valid sequence at");
        Say("        power-on but we cannot see one. THAT is a real contradiction and it points at");
        Say("        our read (byte order, address mapping, or the wrong BAR), not at the card.");
    }

    /* ---- 5. the PCI expansion ROM image chain: is there FCode on this card? ---- */
    Say("");
    Say("[5] PCI EXPANSION ROM HEADER (flash address 0)");
    for (i = 0; i < 512; i++) rom[i] = FlashReadByte((UInt32)i);
    { Str255 L; short r;
      for (r = 0; r < 4; r++) {
        L[0]=0; PCat(L,"    "); PCatHex(L,(unsigned long)(r*16),4); PCat(L,":");
        for (i = 0; i < 16; i++) { PCat(L," "); PCatHex(L,rom[r*16+i],2); } Out(L); }
    }
    if (rom[0] == 0x55 && rom[1] == 0xAA) {
        UInt32 pcir = (UInt32)rom[0x18] | ((UInt32)rom[0x19] << 8);
        Say("    0x55 0xAA present -- this IS a PCI expansion ROM.");
        SayH("      PCI Data Structure offset = ", pcir, 4);
        if (pcir + 0x18UL < sizeof(rom) &&
            rom[pcir] == 'P' && rom[pcir+1] == 'C' && rom[pcir+2] == 'I' && rom[pcir+3] == 'R') {
            UInt32 vid  = (UInt32)rom[pcir+4] | ((UInt32)rom[pcir+5] << 8);
            UInt32 did  = (UInt32)rom[pcir+6] | ((UInt32)rom[pcir+7] << 8);
            UInt32 ilen = (UInt32)rom[pcir+0x10] | ((UInt32)rom[pcir+0x11] << 8);
            UInt8  ctype = rom[pcir+0x14];
            UInt8  ind   = rom[pcir+0x15];
            Say("      'PCIR' found. Decoding the first image:");
            SayH("        vendor-id  = ", vid, 4);
            SayH("        device-id  = ", did, 4);
            Say1("        image size = ", ilen * 512UL);
            Say1("        code type  = ", ctype);
            if (ctype == 0)      Say("          ==> 0 = x86 BIOS. Useless to a Mac by itself.");
            else if (ctype == 1) Say("          ==> 1 = OPEN FIRMWARE FCODE. This card carries Mac-usable FCode.");
            else                 Say("          ==> neither x86 nor FCode.");
            Say1("        last image = ", (ind & 0x80) ? 1 : 0);
            if (!(ind & 0x80))
                Say("          more images follow; re-run with the chain walk once this run is read.");
            /* ORACLE B. The vendor and device IDs in the ROM must match the ones we matched on in the
             * Name Registry to find this node at all -- an INDEPENDENT path to the same two values. */
            oracleB = (vid == 0x1095UL && did == 0x3512UL);
            if (oracleB) {
                Say("      ==> ORACLE B PASSED: the ROM's own vendor/device IDs match the values we");
                Say("          matched on in the Name Registry to find this card. Two independent");
                Say("          paths agree, so the read protocol is PROVEN.");
                /* ★★★★★ f3 -- THE SPACE BUDGET, AND IT MUST TEST FOR ADDRESS ALIASING FIRST.
                 * f2 printed "36352 of 524288 used, 487936 free" because it assumed the 19-bit
                 * address field means 512 KB of DISTINCT storage. The f2 dump then proved otherwise:
                 * d[0 .. 256K] and d[256K .. 512K] are BYTE-IDENTICAL across the whole part. Only
                 * 256 KB is uniquely addressable here -- either A18 is not routed on this board or
                 * the fitted part is 2 Mbit, and a READ cannot tell those apart (nor from a vendor
                 * who simply wrote the image twice).
                 * ⚠⚠ WHY THIS IS A SAFETY FIX AND NOT COSMETICS: acting on "487936 free" by placing
                 * our own FCode at 0x40000 would, under aliasing, write it straight into the LOWER
                 * half and CLOBBER THE SHIPPING FCODE -- on a soldered part, with the backup being
                 * the only way back. A wrong free-space figure in a log is how that decision gets
                 * made. Report the conservative number and say why. */
                { Str255 L; UInt32 used = ilen * 512UL, addressable = kFlashSize;
                  static const UInt32 probeOff[8] =
                      { 0x0040UL,0x0800UL,0x1000UL,0x2000UL,0x4000UL,0x6000UL,0x8000UL,0x8D00UL };
                  int aliased = 1, k, b;
                  /* Sample inside the IMAGE, where content is varied -- comparing erased regions
                   * would match under either hypothesis and prove nothing. */
                  for (k = 0; k < 8 && aliased; k++)
                      for (b = 0; b < 16; b++)
                          if (FlashReadByte(probeOff[k] + (UInt32)b) !=
                              FlashReadByte(probeOff[k] + (UInt32)b + (kFlashSize / 2UL))) { aliased = 0; break; }
                  if (aliased) {
                      addressable = kFlashSize / 2UL;
                      Say("      ⚠ ADDRESS ALIASING DETECTED: the upper half mirrors the lower half at");
                      Say("        8 sampled windows inside the image. Only 256 KB is uniquely");
                      Say("        addressable -- A18 unrouted, a 2 Mbit part, or a duplicated image;");
                      Say("        a read cannot distinguish those. TREAT 256 KB AS THE LIMIT: a write");
                      Say("        above it would land in the lower half and CLOBBER THE SHIPPING FCODE.");
                  }
                  L[0]=0; PCat(L,"      FLASH BUDGET: ");    PCatDec(L,(long)used);
                  PCat(L," of ");                            PCatDec(L,(long)addressable);
                  PCat(L," addressable bytes used, ");       PCatDec(L,(long)(addressable - used));
                  PCat(L," free");                           Out(L); }
                Say("      ^ if that free figure is large, our own FCode can be ADDED rather than");
                Say("        having to replace what ships. That is the goal-3 space question.");
            } else {
                Say("      ⚠ ORACLE B FAILED: the ROM's IDs do NOT match the node we found. Suspect");
                Say("        the read, not the card.");
            }
        } else {
            Say("      no 'PCIR' structure readable at that offset. Either the header is nonstandard,");
            Say("      our read is off, OR the pointer lands beyond the 512 bytes this step reads --");
            Say("      check the printed offset against 0x200 before concluding anything.");
        }
    } else {
        Say("    no 0x55 0xAA at flash address 0 -- no PCI expansion ROM at the base.");
        Say("    NOTE: the node is named 'SunrichSATA3512' by SOMETHING, so if there is no option ROM");
        Say("    here, that naming has another source and goal 3 starts from scratch.");
    }

    /* ---- 6. the dump, gated on the oracle ---- */
    Say("");
    if (oracleA || oracleB) {
        Say1("[6] ORACLE PASSED (A=", (unsigned long)oracleA);
        Say1("                   B=", (unsigned long)oracleB);
        Say("    -> dumping all 512 KB to 'SiI3512 Flash Dump.bin'");
        Say("    (all 512 KB, not just the 36 KB image -- a BACKUP has to restore byte-exact,");
        Say("     erased regions included.)");
        DumpWholeFlash();
        Say("    THIS FILE IS THE BACKUP. Copy it off this machine before anything is ever written");
        Say("    to the card. Verify it by re-running: two dumps must be byte-identical.");
    } else {
        Say("[6] BOTH ORACLES FAILED -> NO DUMP TAKEN. A dump we cannot trust is worse than none,");
        Say("    because it would be kept as a backup. Fix the read first.");
    }
    Say1("    bounded-wait timeouts during this run = ", gWaitTimeouts);
    Say1("    worst single access wait (us)         = ", gWorstWaitUs);
    if (gWaitTimeouts) Say("    ⚠ any timeout at all means bit 25 stuck: treat every byte as suspect.");

    Say("");
    Say("=== done. Log: 'SiI3512 Flash Probe Log' in the System Folder. ===");

idle:
    /* Draw, then sit in a normal event loop so the window can be read and the app quit cleanly. */
    if (win) {
        SetPort((GrafPtr)win);
        y = 12;
        for (i = 0; i < gN; i++) { MoveTo(6, y); DrawString(gLines[i]); y += 11; }
    }
    for (;;) {
        if (WaitNextEvent(everyEvent, &evt, 10, NULL)) {
            if (evt.what == keyDown || evt.what == mouseDown) break;
            if (evt.what == updateEvt && win) {
                BeginUpdate(win); SetPort((GrafPtr)win);
                y = 12;
                for (i = 0; i < gN; i++) { MoveTo(6, y); DrawString(gLines[i]); y += 11; }
                EndUpdate(win);
            }
        }
    }
    if (gLogRef) { FSClose(gLogRef); FlushVol(NULL, gLogVol); }
    return 0;
}
