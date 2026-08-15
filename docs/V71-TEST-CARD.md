# v71 test card — the first MASS-STORAGE ROM, and the open that has never worked

**The question this run answers:** does the driver's own DCE dispatch fix make the ROM-claimed
SiI3512 driver **openable**? Every previous attempt died in the OS's open path — v64 via the expert
auto-open, v69 via `OpenInstalledDriver` — both branching through a wild pointer at `PC=0x9141003C`.

**Why we think it works now.** The USL's parcel machinery leaves a claimed driver's dispatch chain
unfinished: `DCE → (+0x1E dCtlWindow) → RoutineDescriptor → TVector` whose code word is garbage. The
ROM's open path calls `CallUniversalProc(*(DCE+0x1E), 0xFFF1, …)` straight through it. The sibling
USB2 project root-caused this from the same crash (its Apple System Profiler failure) and fixed it in
h87–h91; we verified their ROM anchor `base+0x18B598` is **byte-for-byte the same instruction** we
disassembled from the v69 MacsBug photo. The driver now plants its own
`NewRoutineDescriptor(DoDriverIO, 0xFFF1, kPowerPCISA)` in that slot, from the system zone,
unconditionally.

## Artifacts (staged on the Pi share)

| file | md5 | what |
|---|---|---|
| `MDD_G4_MassStorage_ROM_v71.hqx` | `10ece2025f9840bb6b496428a8f22d8b` | USB2 **h97rel** + the eSATA parcel |
| `SiI3512Probe_v71.bin` | `499d07bcf35c4a1136bebd3562011b3e` | opens the claimed driver, then mounts |

Built on the finalized USB2 MDD release `USB2_MDD_G4_ROM.hqx` (`2eb05b9d2583622ed3e56620cba06f71`,
driver h97rel). Verifier: **8/8**, all 40 base parcels intact, the EHCI parcel byte-identical, the
eSATA parcel added, SysEnabler/Bootscript/MacOS.elf untouched, +45 KB.

Driver built at **`SIL_LOG_LEVEL=1`** — deliberately, not level 0: level 1 is where the DCE fix
reports whether it landed, and USB2 lost a hardware run to exactly that report being invisible.

⚠ This ROM carries **both** drivers. USB 2.0 still needs its own extension (`MDD G4 EHCI`) as usual —
this ROM does not change that. A later build will offer eSATA on the **stock** ROM for people who
don't want USB 2.0.

## Before the run

1. **Back up the current `Mac OS ROM`** you are replacing. Keep a bootable CD to hand, as always.
2. **Delete** any existing `SiI3512 DCE Log`, `SiI3512 Driver Log`, `SiI3512 Probe Log` from the
   System Folder — a stale appended log has cost this project a cycle before.
3. Install the decoded ROM into the System Folder and **reboot**.

## What to read, in order

### 1. Did it boot?
The claimed driver's `kInitialize` is deliberately silent and does no hardware, no `Delay`, no DMA and
no File Manager work — the same discipline that let v65/v69 reach a stable desktop. A boot failure
here would be a genuine surprise and the run stops.

### 2. `SiI3512 DCE Log` — **the file's very existence is the first result**
- **File absent entirely** ⇒ the post-boot Notification Manager retry never fired (`NMInstall` failed
  at `kInitialize`). That absence *is* the diagnosis, not a missing instrument — the fix would then
  need a different trigger.
- **File present** ⇒ read it:
  - `!! DCE post-boot retry fired, attempt N`
  - `!! DCE found our unit entry; slot<<16|refNum`
  - `!! dCtlWindow (+0x1E) BEFORE …` — expect garbage (`0xFFFFFFFF`, or a real RD whose TVector code
    word is junk). **This is the v69 crash, captured as data.**
  - `!! dCtlWindow AFTER — DoDriverIO UPP planted` — a plausible system-heap pointer
  - `!! DCE fix LANDED` ⇒ proceed
  - `!! DCE pass found no SiI3512SATA unit entry yet` on every attempt ⇒ the claim did not produce a
    unit-table entry at all; that is a different problem and the open will still fail.

### 3. Run `SiI3512Probe_v71.bin` → `SiI3512 Probe Log`
- **[2] CLAIMED driver** — `dCtlWindow(0x1e)` should now hold the **same pointer** the DCE Log said it
  planted. If it does not, something re-wrote it after the fix.
- **[3] `OpenInstalledDriver`** — ★ **the moment of truth.**
  - `result=0` + `>>> THE CLAIMED DRIVER OPENED WITHOUT CRASHING <<<` ⇒ **the wall that has blocked
    this project since v64 is down.**
  - A crash here, again at `0x9141003C` ⇒ the fix did not take; capture `sc` / `wh` as before.
  - A non-zero result **without** a crash is still progress — that is our `kOpen` returning an error,
    not the OS failing to dispatch.
- **[4] drive queue** — our partitions, tagged with the **claimed** refNum.
- **[5] `PBMountVol`** — ★ **the second, older question:** does routing the File-Manager mount through
  the *claimed* driver keep the taskfile aperture alive? Every mount read that ever crashed at
  `bar5+0x87` went through an *unclaimed* instance, so this has genuinely never been tested.
  - `result=0` + a volume on the desktop ⇒ **Goal 2, first-ever SiI3512 mount on OS 9.**
  - a `bar5+0x87` bus error ⇒ the aperture death is card/context-level and independent of driver
    identity; the claim cannot fix it and the next move is own-the-decode (force D0 + re-assert
    MemorySpace|BusMaster per I/O, the way USB2's UIM owns its own PCI state).
- **[6] VCB count** — an independent witness that a volume appeared, regardless of what `PBMountVol`
  returned.

### 4. Also worth a look
- **Apple System Profiler → Devices and Volumes.** ASP walks the unit table and opens every driver —
  it is what exposed this bug in USB2. With the fix in, it should populate instead of crashing.
- **USB 2.0 still works.** The EHCI parcel is byte-identical to h97rel, so any USB regression would
  point at parcel coexistence, not at the driver.

## Send back

`SiI3512 DCE Log`, `SiI3512 Probe Log`, `SiI3512 Driver Log` — plus a MacsBug `sc` / `wh` photo if
anything crashes.

**Reboot before each run.** The driver is resident and brings the card up exactly once; a second run
without a reboot tests a state we did not build.
