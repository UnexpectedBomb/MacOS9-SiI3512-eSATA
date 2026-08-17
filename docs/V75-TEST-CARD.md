# v75 test card — the wide fix, the fail-soft guard, and your icon

**v74 was Goal 2** — the first SiI3512 volume ever mounted on Mac OS 9, plus a full write/copy/trash
session, USB2 coexistence, and ASP alongside. The hardening pass then surfaced three defects and one
gift; v75 addresses all four.

## ⚠ SAFETY FIRST — retire v74 now

**Do not copy anything more onto `ESATA` with v74 installed.** v74 ignores wide positioning: any File
Manager access beyond 2 GiB into the volume lands on the wrong block, and a wide **write** would land
near block 0 — on the volume header. Your copies survived because a fresh volume allocates low. This
is exactly why Disk First Aid said *"this is not an HFS disk"*: its Verify reads the **alternate
volume header near the end of the volume** (a wide read), and v74 handed it the boot block instead.
The data already on the volume is fine.

## What v75 changes

1. **Wide positioning** (`pb_block`, ported verbatim from `usb_disk.c`): honors
   `kUseWidePositioning`/`ioWPosOffset`, plus the unsigned cast that fixes the 2–4 GiB sign-wrap.
   DFA's Verify is the direct test of this fix.
2. **Fail-soft guard at the issue site.** Your reboot crash was the old `bar5+0x87` access exception,
   seconds after the desktop appeared — the mapping/decode was dead when the op's first MMIO touched
   it, and the config-only reassert can't restore a torn page mapping. Every op now starts with two
   **fault-free** checks (page-table query + config snapshot); on failure it runs the full v57
   recovery (wake D0 + decode + BAR + **re-map** + re-init), and if still dead returns `offLinErr` —
   the File Manager reports an offline drive instead of the machine dropping into MacsBug. Honest
   scope: this narrows the window (a teardown *mid-transfer* can still fault); the v74 crash lived at
   the op-start read, which is now guarded.
3. **Your icon is in.** The `ICN#` from your "eSATA disk" file now fills the kDriveIcon/kMediaIcon
   response, so mounted volumes should wear it. (If the desktop still shows a generic icon, the
   Finder may have cached the old one in this volume's desktop DB — tell me, it's cosmetic and
   chaseable.)
4. **The SStatus instrument line actually reads SStatus now** (it was reading SControl — the
   mysterious `0x300` on both ports was our own IPM-disable value; expect `0x113`-style values on
   the populated port).

## Artifacts (staged on the Pi share)

| file | md5 |
|---|---|
| `MDD_G4_MassStorage_ROM_v75.hqx` | `7641938eeaeb7a217de4f2283eeb86d7` |
| `SiI3512Probe_v75.bin` | `fd65450f9cbccbc621d4f108c13de42d` |

Base unchanged: USB2 **h97rel**. Verifier 8/8. Banners must read **v75**.

## The run — two boots, one question each

**Boot A (the reboot-crash discriminator):** install v75, reboot, and **wait a full 60 seconds at the
desktop** before launching the probe. Everything should behave as v74's first boot did.
- Then: **Disk First Aid → Verify** on `ESATA`. With the wide fix it should now recognize and verify
  the volume — this is also the proof that wide reads work.
- Check the desktop icon.
- If you have time: copy a **large** amount of data (> 2.5 GB total on the volume) and verify a file
  from the far end opens — that exercises wide *writes* the same way DFA exercises wide reads. Slow
  (the engine is still polled — see below), so optional.

**Boot B (only if Boot A was clean):** reboot and launch the probe **immediately** at the desktop —
deliberately inside the window that crashed v74's second boot.
- **No crash + everything mounts** ⇒ the guard + recovery handled the window.
- **No crash but the volume fails to mount / I/O errors** ⇒ the guard correctly refused a dead
  aperture — we learn the window is real and the recovery can't fully restore it that early; the
  app-less vehicle will simply defer (USB2 solved the same thing with a defer gate).
- **Still a MacsBug crash at `bar5+0x87`** ⇒ the teardown hit mid-transfer, past the guard — send the
  photo; that points at a different repair.

## Known and deliberately deferred

**Transfer speed / OS lag.** Real, expected, and architectural: the engine is **polled synchronous
DMA** — every File Manager request spins the CPU until the hardware completes, which is both the lag
you felt and the throughput ceiling. USB2 went through the same evolution (its early polled builds
felt identical) and ended up async with interrupt completions. The card's interrupt line is already
described in the Name Registry (`driver-ist` present), so the machinery exists — it's the next big
engineering phase after packaging, not a quick fix. Noted as such.

## Send back

`SiI3512 Probe Log` + `SiI3512 Driver Log` from each boot, DFA's verdict, whether the icon showed,
and a MacsBug photo if anything crashes.
