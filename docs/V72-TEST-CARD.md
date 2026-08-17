# v72 test card — the repair moves out of the driver

**What v71 proved.** The fix was correct but *unreachable*. Your probe log showed two different
bindings for the same driver:

- the **node's** binding (`GetDriverForDevice`): fragMain `0x01CE87D0` → `{code 0x001246DC, TOC
  0x01CE880C}` — **healthy**, and `0x1246DC` lies inside our PEF (loaded at `driver-ptr 0x00124660`)
- the **unit-table** entry (refNum -52, `openCount 0`): fragMain `0x00211340` → `{code 0x00000080,
  TOC 0x00211390}`, pointing into property-name *string* data — **garbage**, and branching through it
  gives `PC=0x80 / TOC=0x00211390`, which is exactly the v71 crash, both registers

The Device Manager dispatches **every** command through that broken fragMain, so our `kInitialize`
was never delivered, so the in-driver repair never ran, so the chain stayed broken. A perfect circle.

**What v72 changes.** The unit-table walk now takes its target as a **parameter**, and the **app**
drives it — because the app's code definitely runs. It hands the walk the *healthy* fragMain it just
got from `GetDriverForDevice`, so `dCtlWindow` ends up pointing at a RoutineDescriptor wrapping our
real `DoDriverIO`. Then, and only then, it opens the driver.

The RoutineDescriptor is allocated in the **system zone** — the app quits, the driver does not.

## Artifacts (staged on the Pi share)

| file | md5 |
|---|---|
| `MDD_G4_MassStorage_ROM_v72.hqx` | `b0f999dc43959b4463fa38a652b43df0` |
| `SiI3512Probe_v72.bin` | `d3cc8866b8a461a2e5e2b3b53e16ecd4` |

Base is unchanged: the finalized USB2 **h97rel** MDD ROM (`2eb05b9d…`). Verifier 8/8. Driver at
`SIL_LOG_LEVEL=1`.

## Before the run

1. **Back up the `Mac OS ROM` you are replacing.** Keep a boot CD to hand.
2. **Delete** any `SiI3512 *` logs from the System Folder (stale logs have cost a cycle before).
3. Install the decoded ROM, **reboot**.

## What to read, in order

### [1b] `Gestalt('Si3I')` — the instrument v71 was missing
The driver now publishes a marker from `kInitialize`, memory-only (no File Manager), so this is
answered directly instead of inferred:
- **"NO — 'Si3I' absent"** ⇒ confirms v71's conclusion: nothing has ever been dispatched to our
  driver. Expected on this run, and it is *not* a failure.
- **"YES — kInitialize ran, count=N"** ⇒ something *did* reach us, which changes the picture and is
  worth stopping to think about.

### [2] the claimed binding
`fragMain` should again be the garbage one (code word `0x00000080`) and `openCount` 0.

### [2c] ★ THE PLANT
- `entries found=1 planted=1` is what we want.
- `dCtlWindow BEFORE=` should be the broken vector; `AFTER=` our RoutineDescriptor.
- `found=0` ⇒ the unit entry was not there or the name did not match — the walk is wrong, not the idea.
- `planted=0` with `found=1` ⇒ `NewRoutineDescriptor` failed (system-zone allocation).
- If the plant fails the app **stops before the open**, deliberately: opening then would just
  reproduce the v71 crash and tell us nothing new.

### [3] ★★ `OpenInstalledDriver` — the wall
- `result=0` + `>>> THE CLAIMED DRIVER OPENED WITHOUT CRASHING <<<` ⇒ **the wall that has blocked
  this project since v64 is down**, and `kOpen` has run our bring-up.
- A crash *still* at `PC=0x80` ⇒ the open path does not read `dCtlWindow`; we are patching the wrong
  field and the next step is to trace what it *does* read.
- A crash somewhere **new** ⇒ progress: dispatch worked and we died inside our own `kOpen`. Capture
  `sc` / `wh`.
- Non-zero result, no crash ⇒ our `kOpen` returned an error; read `SiI3512 Driver Log`, which should
  now exist for the first time.

### [4]–[6] bring-up, `AddDrive`, `PBMountVol`
Only reachable if the open succeeds. `[5] PBMountVol` is the **second** open question: does routing
the File-Manager mount through the *claimed* driver keep the taskfile aperture alive? Every mount
read that ever crashed at `bar5+0x87` went through an *unclaimed* instance, so this has genuinely
never been tested.
- `result=0` + a volume on the desktop ⇒ **Goal 2, first-ever SiI3512 mount on OS 9**
- a `bar5+0x87` bus error ⇒ the aperture death is card/context-level and independent of driver
  identity; next move is own-the-decode (force D0 + re-assert MemorySpace|BusMaster per I/O, the way
  USB2's UIM owns its own PCI state)

### Also
- **Apple System Profiler → Devices and Volumes.** ASP walks the unit table and opens every driver —
  the very thing that exposed this bug in USB2. Worth trying *after* a successful plant.
- **USB 2.0 still works.** The EHCI parcel is byte-identical to h97rel, so a USB regression would
  mean parcel coexistence, not the driver.

## Send back

`SiI3512 Probe Log`, plus `SiI3512 Driver Log` and `SiI3512 DCE Log` if they appear, and a MacsBug
`sc` / `wh` photo for any crash.

**Reboot before each run.** The plant is idempotent, but the driver brings the card up once.

## Known limitation

This is the **app-driven** repair. It fixes the entry for as long as that boot lasts, which is what we
need to answer the open and mount questions. The app-less end state (an INIT doing the plant at
startup, so no application is required) comes once this run proves the mechanism.
