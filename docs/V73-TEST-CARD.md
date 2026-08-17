# v73 test card — the node fix, and the first real bring-up attempt

**Where v72 got to.** For the first time in this project, `OpenInstalledDriver` **did not crash**. It
dispatched into our driver, our `kOpen` ran, and it returned `-2538` = **`nrInvalidNodeErr`** — a Name
Registry error from our own first `ExpMgrConfigReadWord`.

**The bug.** `sil_os_init_stash` saved the card's node with `gInitNode = info->deviceEntry;` — a
bitwise struct copy of a `RegEntryID`. That is an opaque handle, not a value. Apple's own OHCI UIM
uses **`RegistryEntryIDCopy`** into its soft state, and our own M2 glue notes recorded that; we simply
didn't follow it. A raw copy does not stay valid between `kInitialize` and a later `kOpen`.

**v73 fixes it two ways:** `RegistryEntryIDInit` + `RegistryEntryIDCopy` for the stash, **and** a
fallback that re-finds the card with `sil_find_node()` if the stashed node is unusable for any reason.
`sil_find_node` is the most-exercised routine in the project — the probe calls it every run — so it is
a far safer source of truth than a handle carried across that gap.

Two things v72 also taught us, both reflected here:

- **The dispatch chain was already healthy in v72**, so we cannot credit the plant for the clean open.
  v71's broken-fragMain state did **not** reproduce. Treat it as intermittent; the plant stays as
  insurance, not as a proven fix.
- `kInitialize` **does** run (`Si3I` = 1). My v71 "nothing is ever dispatched to us" reading was wrong,
  and the marker I added is what caught it.

## Artifacts (staged on the Pi share)

| file | md5 |
|---|---|
| `MDD_G4_MassStorage_ROM_v73.hqx` | `0b94f41fcc7ddde2f98a63e49768822b` |
| `SiI3512Probe_v73.bin` | `76db6beb495c4503a2ae371657983e4a` |

Base unchanged: USB2 **h97rel** (`2eb05b9d…`). Verifier 8/8. Driver at `SIL_LOG_LEVEL=1`.

⚠ The v72 log printed a `v71` banner (the run really *was* v72). The version string now comes from a
single `SIL_PROBE_VER` define shared by the window title, the banner and the log, so it cannot drift
again. **The banner must read `v73`** — if it doesn't, you're running the wrong app and the run is void.

## Before the run

1. Back up the `Mac OS ROM` you're replacing; keep a boot CD to hand.
2. Delete any `SiI3512 *` logs from the System Folder.
3. Install the decoded ROM, reboot.

## The new instrument: the kOpen beacon

`kOpen` now publishes `Gestalt('Si3O')` = `(step << 16) | err` as it advances, and the app decodes it
at step [3]. This exists because v72's bring-up died at its *first* call and wrote **no log at all** —
the driver log is only opened much later, inside `sil_disk_scan_and_add`.

| step | meaning |
|---|---|
| 1 | entered `kOpen`, died before the first checkpoint |
| 2 | stashed node **rejected** — fell back to a fresh `sil_find_node` |
| 3 | bring-up failed **even with a freshly found node** |
| 4 | PCI enabled + BAR5 mapped OK |
| 5 | `sil_hc_init` failed (reset / SATA link-up) |
| 6 | controller up + link established |
| 7 | APM scan / `AddDrive` failed |
| 9 | fully brought up + `AddDrive`'d |

## What to read

**[3] `OpenInstalledDriver` + beacon.** This is the run's centre of gravity.
- `result=0` with beacon **step 9** ⇒ bring-up, link-up and `AddDrive` all succeeded — go to [4]–[6].
- **step 2 then 4+** ⇒ the stashed node was still bad but the fallback saved us. Working as designed;
  worth knowing the copy alone wasn't enough.
- **step 3** ⇒ bring-up fails even with a fresh node — the problem isn't the node at all, and the
  `err` value names it.
- **step 5** ⇒ we reached the hardware and the SATA reset/link-up failed. That's a *real* bring-up
  problem and the first one we could act on directly (check the drive is attached and powered).
- **step 7** ⇒ hardware is up and the partition scan failed — read `SiI3512 Driver Log`, which should
  finally exist.
- beacon **absent** ⇒ `kOpen` never ran; something regressed ahead of it.

**[4]–[6] drive queue → `PBMountVol` → VCB count.** Only reachable if the open succeeds. `[5]` is the
question open since v66: does routing the File-Manager mount through the **claimed** driver keep the
taskfile aperture alive? Every mount read that ever crashed at `bar5+0x87` went through an *unclaimed*
instance.
- `result=0` + a volume on the desktop ⇒ **Goal 2, first-ever SiI3512 mount on OS 9**
- `bar5+0x87` bus error ⇒ the aperture death is card/context-level, independent of driver identity;
  next move is own-the-decode (force D0 + re-assert MemorySpace|BusMaster per I/O)

**Also:** Apple System Profiler → Devices and Volumes after a successful open, and confirm USB 2.0
still works (the EHCI parcel is byte-identical to h97rel).

## Send back

`SiI3512 Probe Log`, plus `SiI3512 Driver Log` if it appears, and a MacsBug `sc` / `wh` photo for any
crash. **Reboot before each run** — the driver brings the card up once.
