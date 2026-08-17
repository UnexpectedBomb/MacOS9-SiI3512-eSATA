# v86 test card — the vehicle pivot: no ROM at all

**★ NO ROM INSTALL. Boot the plain USB2 ROM (`USB2_MDD_G4_ROM.hqx`, h97rel) — the one WITHOUT our eSATA
parcel — and just run the app.** One driver instance, no claim, no plant, no ROM swap.

## Why

v51 crashed at **the identical `bar5+0x87`**, via the identical call path
(`disk_io→disk_rw→sil_ata_rw_dma→wait_not_busy→sil_r8`), while running an `InstallDriverFromMemory`
instance — no ROM, no claim. So the taskfile gate is **vehicle-independent**, and the Mac-OS-ROM
claim never fixed the thing it was adopted to fix.

Dropping it buys: a healthy dispatch chain for free (no DCE plant), decoupling from USB2's ROM
release cycle, and iteration at file-copy speed instead of ROM-install speed. It costs nothing on
boot-from-eSATA, which was always gated on FCode in the **card's** flash, never the Mac's ROM. All ROM
tooling stays committed and is one command away.

**Untested combination:** every fix from v75–v85 (wide positioning, engines-off, the BMDMA-IRQ
completion gate, the I/O-window taskfile rebase, SIEN=0, IRQ masking) has only ever run on the
ROM/claimed path. This is their first run on the app-installed path.

## Artifacts

| file | md5 |
|---|---|
| `SiI3512Probe_v86.bin` | see staging line in the session log |

Banner must read **v86**. No ROM artifact this round.

## Run

1. Boot the plain **USB2 h97rel** ROM (no eSATA parcel). Delete any `SiI3512 *` logs first.
2. Run `SiI3512Probe_v86.bin`.
3. **Reboot before each run** — the installed driver is resident; a second run double-installs.

## What to read, in order

**`[2c]` InstallDriverFromMemory** — expect `err=0` and a negative refNum (v21/v22 got -70/-73).
Then `APP-INSTALLED` binding dump: `fragMain` should be healthy (code word inside our PEF), unlike
the parcel-claimed one's garbage.

**`[3]` OpenInstalledDriver + kOpen beacon** — step 9 with `err=`(drive count) means full bring-up.

**★ the Driver Log's `v85 spaced-read discriminator` block** — the real prize, and it runs in the safe
scan context where logging works:
- **a read FAILS** ⇒ the gate is timing/idle-related and now reproducible **at task level with full
  logging**, no File Manager involved. That is the debugging breakthrough — next step is bisecting the
  gap length and dumping chip state around the failing read.
- **`result (1=all passed): 1`** ⇒ 12 spaced reads survived; the fault needs the FM/MixedMode context,
  so the `gInIoMax` re-entrancy figure and the taskfile-site beacon become the focus.

**`[5]` PBMountVol** — if it mounts on this vehicle, we are back in business *and* free of the ROM.

**If it crashes:** in MacsBug run `f 1C00000 800000 'Si3S'`, then `dm <first hit> 100` — the stash now
carries the taskfile-site beacon (1=entry poll, 2=reg setup, 3=cmd write, 4=completion read,
5=IDENTIFY), `wedgeResets`, and `inIoMax`. v51's historical crash was in `wait_not_busy` = **site 1**;
confirming that means we stop reading the taskfile at op entry entirely and trust the completion
signal — exactly what FirmTek's interrupt model does.

## Send back
`SiI3512 Probe Log` + `SiI3512 Driver Log`, and the stash photo if it crashes.
