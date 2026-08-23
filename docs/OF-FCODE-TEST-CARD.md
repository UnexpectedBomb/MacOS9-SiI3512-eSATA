# Open Firmware and the Sunrich FCode — ANSWERED 2026-08-22

## ★★★ THE RESULT: Open Firmware reads the eSATA disk using the card's own FCode

```
0 > dir /pci@f2000000/SunrichSATA3512@15/sd:3,\
eSATA
     Size/       GMT                          File/Dir
     bytes    date      time     TYPE CRTR    Name
   1829888  8/21/26  14:29:06    BTFL DMGR    Desktop DB
    149714  8/21/26  14:28:33    DTFL DMGR    Desktop DF
                                              *Desktop Folder
                                              *Music2
                                              *PP
                                              *TheFindByContentFolder
                                              TheVolumeSettingsFolder
                                              Trash
 546833382  7/21/26  15:38:59    rohd ddsk    Unreal Tournament.img
  ok
```

Real sizes, real dates, real type/creator codes. **The complete Open Firmware read chain works on this
card, unmodified, today:** `open` → `read-blocks` → deblocker → disk-label / MAC-PARTS → HFS traversal.

⇒ **GOAL 3 COLLAPSES from "author our own FCode and flash a soldered part" to "give OF something to
boot."** No FCode authoring. No flash write. None of the ~220 KB free budget needed.

**The only missing piece: the eSATA volume has no System Folder.** Nothing on it is blessed, so there
is nothing to boot — see "What is left" below.

## The verified sequence

Paths are exact and confirmed on hardware. Substitute nothing.

```
                                    (power on holding Cmd-Opt-O-F)
probe-all
dev /pci@f2000000/SunrichSATA3512@15/sd
words
.properties
dir /pci@f2000000/mac-io@17/ata-4@1f000/@0:9,\      ← THE CONTROL. Run it FIRST.
dir /pci@f2000000/SunrichSATA3512@15/sd:3,\
```

### Why the control comes first

`dir` on the known-good **internal** disk lists `OS9 LAB` (including `*System Folder`). That proves
`dir` exists on this ROM, that the syntax is right, and that a listing is what success looks like —
so the card's result is real information rather than a possible syntax artifact.

**This control is the only reason the card's `:3` listing could be trusted the moment it appeared.**
Four separate mistakes were made getting here (below); the control is what made the session recoverable.

## Confirmed facts

| Fact | Value |
|---|---|
| Controller node | `/pci@f2000000/SunrichSATA3512@15` (SLOT-5) |
| Disk child node | `/sd` |
| `sd` `device_type` | **`block`** — OF's own definition of a bootable device |
| `sd` `name` | `sd` |
| Apple_HFS partition | **`:3`** (matches our driver's own `AddDrive drive#=9`) |
| `boot-device` (internal) | `/pci@f2000000/mac-io@17/ata-4@1f000/@0:9,\\:tbxi   hd:,\\:tbxi` |
| Internal disk path | `/pci@f2000000/mac-io@17/ata-4@1f000/@0` — the **`@0`** unit-address form |

`words` on `sd`, all **real installed methods**, not strings in a ROM image:

```
read-blocks  write-blocks  block-size  #blocks  max-transfer
open  close  seek  read  write  load
read-ahead  write-ahead  deblocker  init-deblocker
label-package  init-label-package  /block  offset-high  offset-low
dma-alloc  dma-free  size  timeout  cmdbuf
```

## Two results that look like failures and are not

**`:2` → `MAC-PARTS: specified partition is not valid`.** This is the Apple partition-map package
*correctly* reporting that entry 2 is not mountable — which it can only know **after reading the map
off the disk**. The `:2` error is therefore itself proof the read path works. It was first misread as a
possible card defect.

**`dir hd:9,\` → `can't OPEN the DIR device`.** The **`hd` devalias does not resolve on this machine**,
despite appearing in `boot-device`. Use the full path. Harmless, but it is why the first control attempt
looked like a failure.

⇒ Both are the same shape as the flash probe's auto-init oracle: **a test that can fail for a reason
unrelated to what it is testing.** Read every failure here for *which* stage reported it.

## The error dictionary, extracted from the flash dump

These exact strings live in `rom/SunrichSATA3512-stock-flash.bin`, so any FCode failure names its own
stage instead of leaving you to guess:

| String | Stage that failed |
|---|---|
| `FAILED TO OPEN BLOCK DEVICE !!!` | the device open itself |
| `FAILED TO OPEN DISK-LABEL !!!` | partition-map / disk-label package |
| `FAILED TO OPEN DEBLOCKER !!!` | the deblocker (block→byte) layer |
| `Block Transfer Unsuccessful !!!` | an actual `read-blocks` transfer |
| `NO ADDRESSES ASSIGNED !!!` | PCI BAR assignment — OF gave the card no window |

Having the dump *before* the OF session is what makes this card's failure modes pre-decoded.

## ⚠⚠ THE FOUR TRAPS — each one cost a reboot

All four are the same underlying error: **confusing Open Firmware's BROWSING vocabulary with its
EXECUTION vocabulary, and trusting an instrument's output without checking the instrument was ready.**

### 1. ⛔ NEVER run `install-console`

`probe-all install-console banner` **killed the OF session**: screen blinked, prompt returned looking
live as `0 >`, and accepted no keystrokes at all.

`install-console` tears down and rebuilds the console, re-binding stdin/stdout from `input-device` /
`output-device`. On New World Macs **the USB keyboard binding is frequently lost** in that rebuild.

- **Recovery:** power cycle. None of those three words writes NVRAM.
- ⚠⚠ **NEVER put it in `nvramrc`** — there it runs on every boot and strands the machine in a
  keyboard-dead Open Firmware permanently.
- **Why it was wrong at all:** that incantation comes from the PowerPC Linux world, for machines that
  reach OF with *no* console. On a Mac whose console is demonstrably fine, it can only break what works.

⇒ **RULE: a "read-only" command is not automatically a SAFE command.** It persists nothing and still
ended the session, because it reconfigured the channel the investigation reads through. Ask not only
"does this persist" but **"can this break the instrument I am reading through."**

### 2. Cmd-Opt-O-F is the wrong door — but `probe-all` alone fixes it

Apple OF's startup order is *probe the buses and build the device tree*, **then** consult `auto-boot?`.
**Cmd-Opt-O-F interrupts before the probe**, so the card's FCode has not run and its node does not
exist. `dev SunrichSATA3512` → **not found**, which is evidence about the *tree*, not the card.

**Fix: `probe-all` alone** (never with `install-console`). That populated the full tree — USB, keyboard,
mouse and the card — and **no NVRAM change was needed**.

`setenv auto-boot? false` also works (OF completes probing, then halts at the prompt) and is reversible
with `setenv auto-boot? true`, `set-defaults` + `reset-all`, or Cmd-Opt-P-R. **It proved unnecessary —
prefer `probe-all`.**

### 3. `dev` selects; `open-dev` instantiates

`dev` selects a node for *browsing* and creates **no instance**, so `open .` after `dev` gives
**`no current instance`**. Methods need an instance:

```
variable dh
" /pci@f2000000/SunrichSATA3512@15/sd" open-dev dh !
dh @ .                                  \ nonzero = opened
" #blocks" dh @ $call-method .
dh @ close-dev
```

⚠ Forth gotcha: `"` is a *word*, so there must be **a space after the opening quote**.

**But `dir` needs none of this** — it manages its own instance and tests the whole chain in one line.
Reach for `dir` first; `open-dev` only to isolate a stage after `dir` fails ambiguously.

### 4. `dev` vs `dir` — one letter voided a whole round

A transcript slip ran `dev <path>:2,\` instead of `dir`. `dev` just selects a node and answers `ok`, so
an entire round of results — **including a deliberate `:99` known-bad control** — came back bare `ok`
and were **void, not negative**. A control that cannot fail is not a control.

## What is left for goal 3

The boot chain is now assembled entirely from proven parts:

| Step | Status |
|---|---|
| 1. OF reads the eSATA disk via the card's FCode | **PROVEN 2026-08-22** |
| 2. OF loads the blessed `tbxi` | same mechanism as the internal disk |
| 3. That ROM's SiI3512 parcel claims the card | **PROVEN since v65/v69** (goal 2) |
| 4. OS 9 continues booting off the eSATA volume | **the untested join** |

★ The elegance of step 3: our driver lives **inside** the `tbxi` that OF loads, so it is resident before
the OS ever needs a disk. The chicken-and-egg solves itself.

### Next actions

1. **Cheap, read-only:** `dir /pci@f2000000/SunrichSATA3512@15/sd:3,\\` — **double** backslash, the
   blessed directory. **Expect failure**, and it is benign: a fact about a volume with nothing blessed,
   not about the FCode. It pre-tests the exact blessed-lookup mechanism `boot` needs.
2. **The real work:** build a bootable eSATA volume — a blessed System Folder whose `tbxi` is our
   **patched** Mac OS ROM. On the **expendable** volume per
   [[feedback_os9_bootcode_testing_safety]], never the primary.
3. Then: `boot /pci@f2000000/SunrichSATA3512@15/sd:3,\\:tbxi`

⚠ It **must** be the patched ROM. A stock Mac OS ROM has no SiI3512 driver: OF would load it off the
card and the OS would then lose the disk underneath itself.

⚠ A failed boot may want a power cycle, and possibly Cmd-Opt-P-R if OF ends up confused about the boot
device. Do it deliberately, not as the last command of a long session.
