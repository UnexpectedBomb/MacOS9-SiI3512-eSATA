# SiI3512 SATA, a from-scratch Mac OS 9 driver for the LaCie 130823 eSATA card

> **This project has ended (December 2026). For these cards, see [Mac OS 9 bootable Silicon Image 3512 ROM](https://68kmla.org/bb/threads/mac-os-9-bootable-silicon-image-3512-rom.53353/) on 68kmla instead.**
> The Finale of Seem has made a ROM for the card itself, with a separate version for a LaCie card. The driver is then on the
> card, so the Mac OS ROM file doesn't need to be modified, and Mac OS 9 can start from a disk on the card. Read the thread
> before you flash a card, and save a copy of the card's own ROM first.
>
> This repository stays as the record of the driver. The rest of this page describes the state of August 2026.

A native PowerPC `ndrv` for the Silicon Image **SiI3512** 2-port SATA controller (the LaCie 130823 eSATA
PCI card) on a Power Mac G4 MDD, Mac OS 9.2.2, written from scratch with Retro68 (no CodeWarrior).

> ### Status (August 2026): it works. The volume mounts at boot with no application, and reads run at 36 to 69 MB/s.
> The mount wall that this README described in July is solved. The driver is claimed at boot by a parcel
> injected into the Mac OS ROM, brings the card up post-boot, scans the Apple Partition Map, and mounts
> the HFS+ volume on the desktop with no application or manual step. Disk First Aid verifies clean.
>
> To the best of our knowledge this is the first working Mac OS 9 driver for the SiI3512.

## What works, on real hardware, repeatably

- Mounts an eSATA volume **at boot, with no application**, from a patched Mac OS ROM
- **Bus-master DMA reads**, byte-verified against known on-disk data (LBA48, usable to OS 9's 2 TB ceiling)
- Sequential read throughput, measured with QuickBench: **39.7 MB/s at 16 KB, 59.6 at 64 KB, 69 to 72 at
  512 KB**. Roughly 20 to 35 times the PIO baseline, in the access patterns applications actually use
- Disk First Aid **Verify and Repair** both clean
- Both ports; coexists with our USB 2.0 EHCI driver on the same machine
- Rude-removal handling: unplugging the drive reports the medium absent rather than wedging
- Survives thousands of transfer-level SATA COMRESET recoveries per copy with no data loss

## Honest limitations

These are measured, not guessed.

- **Disk-to-disk copies are slow, roughly 1 to 3 MB/s.** This is bus contention, not the card. Reading
  109 MB with the card as the only bus master produced **exactly zero** short transfers; the moment a
  second controller bus-masters the same 33 MHz PCI bus, about 9 to 45 percent of DMA chunks truncate
  and fall back to PIO. Applications, file opens and streaming are fast. Whole-disk copies are not.
- **Writes are PIO only, roughly 2.5 MB/s.** DMA writes have never been byte-verified, so they are
  disabled by construction. Enabling an unmeasured direction corrupted a test volume once already.
- The card's FIFO is **256 bytes**. That is about 1.7 microseconds of PCI bus-grant latency at SATA-150
  before data is lost, which is the physical root of the contention behaviour above.
- **Audio CD Access must be disabled.** With it enabled, something in the CD/DVD subsystem tears down
  the card's PCI memory decode and the next register read faults. The workaround is reliable; the
  interaction is not fully understood.

## Which build to use

**Use v126.** It is the conservative choice: months of use, no disk errors, and the longest test record
of any build here. Reads run at roughly 2 MB/s.

```
git checkout v126-stable
```

Later builds (v160 onward) turn on bus-master DMA and are far faster on reads, but they are newer and
have less time behind them. If you want speed over caution, build from `main` and read the commit log
first; it is a detailed and honest record, including the mistakes.

Testing a build on someone else's hardware is our job, not yours. v126 is what we are willing to
recommend without reservation today.

## Boot from an eSATA disk

This was assumed to require writing our own Open Firmware FCode and flashing the card's soldered ROM.
It does not.

The card already carries **36 KB of genuine Open Firmware FCode** (Sunrich Technology, 2026 dump,
copyright 2008), and on 2026-08-23 Open Firmware listed the contents of an eSATA volume directly:

```
0 > dir /pci@f2000000/SunrichSATA3512@15/sd:3,\
eSATA
  1829888  8/21/26  BTFL DMGR  Desktop DB
  ...
```

So the whole Open Firmware read chain works on the card unmodified: `open`, `read-blocks`, deblocker,
disk-label. The `sd` child node reports `device_type = block`, which is Open Firmware's own definition
of a bootable device.

What remains is a blessed System Folder whose `tbxi` is a **patched** Mac OS ROM (a stock ROM has no
SiI3512 driver, so Open Firmware would load it and the OS would then lose the disk underneath itself),
plus one untested question: whether OS 9's early boot path opens the claimed driver before it needs to
read the System file. See [`docs/OF-FCODE-TEST-CARD.md`](docs/OF-FCODE-TEST-CARD.md) for the full
command sequence and the traps, including two Open Firmware commands that will end your session.

## Installing

You must build the ROM from **your own machine's** `Mac OS ROM` file. The driver is injected as a parcel
alongside the stock ones; it is not a drop-in binary, and a ROM built from someone else's machine is not
safe to boot.

```bash
# inject the driver into a copy of YOUR Mac OS ROM and emit a BinHex archive
TBXI_PATCHES=/path/to/tbxi-patches python3 rom/sil_rom_inject.py "/path/to/Mac OS ROM" -o out/
```

Then, on the Mac:

1. Back up the existing `Mac OS ROM` from your System Folder. Keep it reachable; a bad ROM will not boot
   and Shift-boot will not save you.
2. StuffIt-Expand the archive and put the new `Mac OS ROM` in the System Folder.
3. Install the activator extension into Extensions.
4. Move `Audio CD Access` out of Extensions.
5. Restart.

**Test disk-driver code on an expendable OS 9 volume, never your primary.** A bad boot-time build can
wedge startup.

⚠ Never stamp a `vers` resource into a patched Mac OS ROM. That file's resource fork is the System
Enabler's; adding `vers` (1) mis-versions the Enabler and you get a grey screen. Put the build tag in
the filename only.

## Building the driver

Requires [Retro68](https://github.com/autc04/Retro68) with the PowerPC toolchain.

```bash
cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=<retro68>/powerpc-apple-macos/cmake/retroppc.toolchain.cmake
cmake --build build          # -> build/SiI3512SATA.pef
```

`patch-pef-main.py` runs post-MakePEF to point the PEF `main` at `DoDriverIO`, which is the shape OS 9
requires of a native driver.

## Layout

- `src/`, the driver. `sil3512_driver.c` (DoDriverIO dispatch and `TheDriverDescription`),
  `sil3512_os.c` (PCI, BAR mapping, DMA, Name Registry), `sil3512_hw.c` (bring-up),
  `sil3512_ata.c` (ATA engine), `sil3512_disk.c` (drive queue and block I/O),
  `sil3512_regs.h` (BAR5 register map)
- `rom/`, the ROM parcel injector, plus a dump of the card's own 512 KB flash
- `probe/`, hardware-validation apps, including a read-only flash reader that needs no PC and no flasher
- `census/`, a read-only app that dumps live production I/O counters from a running driver with no reboot
- `startup/`, `resident/`, older launch vehicles kept for the record
- `docs/`
  - [`FIXED-BENCHMARK.md`](docs/FIXED-BENCHMARK.md), the measurement procedure. Read this before quoting
    any throughput number, including ours
  - [`OF-FCODE-TEST-CARD.md`](docs/OF-FCODE-TEST-CARD.md), the Open Firmware investigation and its traps
  - [`SIL3512-REGISTERS.md`](docs/SIL3512-REGISTERS.md), BAR5 register reference
  - [`SERITEK-SHORTCUT.md`](docs/SERITEK-SHORTCUT.md), why patched SeriTek firmware is not a drop-in
  - [`FINDINGS.md`](docs/FINDINGS.md), the July 2026 mount investigation. Historical: that wall is solved
  - [`FEASIBILITY.md`](FEASIBILITY.md), the original feasibility analysis. Historical

## Goals

- **Goal 1, boot the Mac with the card installed.** Done. The old "card prevents boot" report was a
  dual-boot artifact; OS 9 boots to the desktop with the card in.
- **Goal 2, read and mount drives under OS 9.** Done, app-less at boot, DFA-clean.
- **Goal 3, boot from the card.** Open Firmware can already read the disk using the card's own FCode. No
  FCode authoring and no flash write required. One untested handoff remains.

## A note on how this was built

This driver was developed with heavy use of Claude (Anthropic). The commit history is the honest record,
including the wrong turns, the retracted conclusions and the builds that measured the wrong thing. If
you are working on similar hardware, the mistakes are probably more useful than the successes.

## License

MIT. See [LICENSE](LICENSE).
