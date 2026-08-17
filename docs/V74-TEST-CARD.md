# v74 test card — the true refNum, and (if a drive is attached) the mount

**What v73 proved.** ★ **The wall is down.** `OpenInstalledDriver` returned **0** and the beacon read
**step 9** — PCI enable, BAR5 map, SATA bring-up and the partition scan all ran through the
ROM-claimed driver for the first time in the project's life. The plant is also now **proven
load-bearing**: this boot the unit-table vector was broken *again*, and in the most satisfying way
possible — its code word was `0x9141003C`, the exact v69 crash PC. The app's plant replaced it, and
the open that used to crash succeeded.

**What v73 exposed.** The Driver Log's one line ended `refNum=0`. The USL passes **no refNum** in
`DriverInitInfo` at `kInitialize` (it registers the unit entry only after init returns — USB2's h88),
so the stash held 0 and any `AddDrive` bound its drive to refNum 0 — invisible to the probe's
"ours" filter and useless to the File Manager. And because the scan narrative lived on the level-2
log channel, "no drives in the queue" was indistinguishable between *no device present* and
*AddDrive'd under the wrong refNum*.

**v74 fixes the refNum and the blindness:**
- `kOpen` now takes the refNum from **the open command's own param block** (`ioParam.ioRefNum` —
  verified against my OpenInstalledDriver disassembly: the PB sits at `r1+0x3C`, the refNum at
  `r1+0x54` = `PB+0x18`), falling back to the node's `driver-ref` property, then the stash.
- The **scan narrative is now on the level-1 channel**: every port's raw SStatus (present *or*
  absent), the APM verdict, each `AddDrive` with its drive# *and refNum*, and the final count.
- Beacon **step 9's err field = the number of drives added**.
- The probe's [4] dumps the **entire drive queue** with every entry's `dQRefNum` — a refNum-0 entry
  can never hide again.

## Artifacts (staged on the Pi share)

| file | md5 |
|---|---|
| `MDD_G4_MassStorage_ROM_v74.hqx` | `4e413a2714e1461d5b93fc5945a7c8b8` |
| `SiI3512Probe_v74.bin` | `877cf516ee7cfd844dc3a167cc0ffbdb` |

Base unchanged: USB2 **h97rel** (`2eb05b9d…`). Verifier 8/8. Driver at `SIL_LOG_LEVEL=1`.
Banner must read **v74** (app *and* driver — the driver's banner had its own drift, now fixed).

## Before the run

1. ★ **Confirm the SATA drive is attached to port 0 and powered.** After v73, a genuinely absent
   drive is a live possibility — the new port lines will now say so explicitly (`SStatus` DET=3 means
   device present + PHY up; 0 means nothing on the port).
2. Back up the `Mac OS ROM` you're replacing; keep a boot CD to hand.
3. Delete any `SiI3512 *` logs from the System Folder. Install the decoded ROM, reboot.

## What to read

**[3] beacon step 9, err = drive count.**
- `count ≥ 1` ⇒ drives were added under the true refNum — [4] should show them tagged `<-- OURS`,
  and the run proceeds to the mount.
- `count = 0` ⇒ read the **Driver Log**: it now says, per port, whether a device was even present
  (`SStatus`), and if present, where the APM scan stopped. `SStatus=0` on both ports = no drive
  seen — check cabling/power before anything else.

**[4] the full drive queue.** Every entry with its `dQRefNum`. Ours are tagged. A `refNum 0!` tag
means the refNum fix didn't take — diagnosis is printed.

**[5] `PBMountVol`** — ★ the question open since v66: does the File-Manager mount through the
**claimed** driver keep the taskfile aperture alive? Every mount read that ever crashed at
`bar5+0x87` went through an *unclaimed* instance.
- `result=0` + a volume on the desktop ⇒ **Goal 2 — the first SiI3512 volume ever mounted on OS 9.**
- a `bar5+0x87` bus error ⇒ the aperture death is card-level and independent of driver identity;
  the next move is own-the-decode (force D0 + re-assert MemorySpace|BusMaster per I/O).

**Afterwards, if it mounted:** open a file from the volume, copy something small onto it (writes are
enabled and the data is expendable), and try Apple System Profiler → Devices and Volumes. Confirm
USB 2.0 still works.

## Send back

`SiI3512 Probe Log` + `SiI3512 Driver Log` (now genuinely informative), and a MacsBug photo for any
crash. **Reboot before each run.**
