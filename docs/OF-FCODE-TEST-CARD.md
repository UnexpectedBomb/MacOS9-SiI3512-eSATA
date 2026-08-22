# Open Firmware test card: does the Sunrich FCode's block interface actually WORK?

**Cost:** one reboot. **Risk:** none persistent — every command below is read-only.
**Prerequisite:** an eSATA disk attached with a normal HFS/HFS+ volume, ideally the one that already
mounts under OS 9. Note which port it is on.

## The question

The f2 flash dump proved the card carries 36 KB of Sunrich FCode (2008) that *contains* the whole
Open Firmware block-device and boot vocabulary: `read-blocks`, `write-blocks`, `block-size`,
`#blocks`, `max-transfer`, `deblocker`, `disk-label`, `label-package`.

**Containing those names is not the same as having working methods.** This run settles which it is.

## What we already know, so do not re-test it

**The FCode already runs at every boot.** OS 9's Name Registry reports the node as
`SunrichSATA3512` — and that string exists only in the flash we dumped. Nothing but the card's own
FCode could have put that name in the device tree. So "does the FCode execute" is answered; the
open question is only whether its *block methods* function.

## Bonus from the dump: we have the error dictionary in advance

These exact strings are in the ROM image, so any failure names its own stage:

| String seen | Stage that failed |
|---|---|
| `FAILED TO OPEN BLOCK DEVICE !!!` | the device open itself |
| `FAILED TO OPEN DISK-LABEL !!!` | partition-map / disk-label package |
| `FAILED TO OPEN DEBLOCKER !!!` | the deblocker (block→byte) layer |
| `Block Transfer Unsuccessful !!!` | an actual `read-blocks` transfer |
| `NO ADDRESSES ASSIGNED !!!` | PCI BAR assignment — OF gave it no window |

## Getting in

Power on and hold **Cmd-Opt-O-F** until the `0 >` prompt appears.

⚠ The USB keyboard must be plugged **directly into the Mac**, not through a hub — OF's USB support is
minimal and hub-attached keyboards frequently do not register the key combination.

⚠ **There is no scrollback and no serial port on an MDD.** Photograph each screen. Run the commands
**one at a time** rather than pasting a block, or the output you need scrolls away.

## The sequence

### D1 — is the node in OF's tree, under the FCode's own name?

```
dev /
dev SunrichSATA3512
pwd
```

`dev <node-name>` searches the subtree below the current node, so there is no need to know which PCI
bridge the slot is on.

- **PASS:** `pwd` prints a full path ending in `SunrichSATA3512`. Record the whole path — every later
  command needs it.
- **FAIL:** not found. See the fallback ladder below.

### ⛔ NEVER RUN `install-console` ON THIS MACHINE

An earlier revision of this card offered `probe-all install-console banner` as the D1 fallback. **It
killed the Open Firmware session on the first attempt** (2026-08-22): the screen blinked, the prompt
came back looking live as `0 >` — and accepted no keystrokes at all.

**Mechanism:** `install-console` tears down and rebuilds the console, re-binding stdin/stdout from the
`input-device` / `output-device` variables. On New World Macs the **USB keyboard binding is frequently
lost** in that rebuild. The blink is the console re-initialising; the dead prompt is a console with no
input device attached. This is a documented trap, not a local fault.

**Recovery is a power cycle and nothing else** — none of those three words writes NVRAM, so the next
boot is completely normal.

⚠⚠ **AND NEVER PUT IT IN `nvramrc`.** Interactively it costs one reboot. In `nvramrc` it runs on
*every* boot and strands the machine in a keyboard-dead Open Firmware permanently — that is the
version people have to recover from with a PRAM/NVRAM reset.

**Why it was the wrong tool at all:** the `probe-all install-console banner` incantation comes from the
PowerPC Linux world, where it is used on machines that reach the OF prompt with *no working console*.
On a Mac whose console is demonstrably fine — you just typed D1 on it — it can only break what already
works.

### D1 fallback ladder, safest first

None of these touch the console:

```
dev /
ls
```
Shows the top-level nodes, including the PCI bridges. Entirely safe.

```
dev /pci@f2000000
ls
```
Walk each `/pci@...` bridge from the previous listing and look for the card by hand. Safe.

```
show-devs
```
Read-only dump of the device tree. It will scroll on an MDD, so prefer the targeted walk above.

```
probe-all
```
**Alone — never with `install-console`.** Probes the buses and evaluates FCode without touching the
console, then repeat D1.

### D2 — did the FCode install real methods? *(the key discriminator)*

```
words
```

- **PASS:** `read-blocks`, `write-blocks`, `block-size`, `#blocks`, `max-transfer`, `open`, `close`
  appear as methods of this node. This is the difference between a ROM containing those names and a
  live node able to serve them.
- **FAIL:** only a handful of words, or none of the block ones. The FCode registered a node but not a
  block interface, and goal 3 needs real FCode work after all.

### D3 — what does the node advertise?

```
.properties
```

Look for and record:

- `device_type` — **this is the one that matters.** OF will only boot from a device whose
  `device_type` is `block`. If it says something else (`ata`, `sata`, or absent), that alone can be
  why the machine never offers the card as a boot option.
- `model` (expect `SunrichSATA3512`), `compatible`
- `#blocks`, `block-size`, `max-transfer` — if these carry real values, the FCode has already talked
  to the drive
- `assigned-addresses` — present means OF gave the card its BARs

### D4 — are the drives enumerated as children?

```
ls
```

- Children like `disk@0` / `ata-disk@0` mean the FCode probed the port and published the drive.
- Empty is *not* automatically a failure — some FCode only creates children on `open`. D5 still
  decides.

### D5 — can OF actually read the disk? *(the decisive test)*

Using the path from D1, with `<PATH>` replaced by it:

```
dir <PATH>:2,\
```

Syntax notes: `:2` is the partition number, the comma separates device from filesystem path, and
HFS/HFS+ paths use **backslashes**. `\` alone is the volume root.

If `:2` gives nothing, sweep the partition numbers — all read-only, all cheap:

```
dir <PATH>:3,\
dir <PATH>:4,\
...up to :10
```

On an Apple Partition Map disk the HFS partitions can land anywhere in that range depending on how
many driver partitions precede them.

- **PASS — a directory listing appears.** The FCode's `read-blocks`, `deblocker` and `disk-label` all
  work. **The card is already an OF-readable block device**, and goal 3 collapses from "write our own
  FCode" to "point NVRAM at a blessed volume."
- **FAIL:** match the message against the error table above — it names the exact stage that broke.

### D6 — what does the machine currently think it boots from? (read-only)

```
printenv boot-device
```

Just record it. Do not change anything this run.

## Do NOT do this yet

**Do not run `setenv`.** Per Apple's own documentation, `setenv` changes are **permanent**. Setting
`boot-device` is a decision for *after* D5 answers, not part of the investigation. If it is ever set
and needs undoing: `set-defaults` then `reset-all`.

## Getting out

`mac-boot` continues the normal boot. A power cycle is the guaranteed fallback and is also the
recovery if `dir` hangs OF — a hang there costs a power button press and nothing else, because
nothing in this card writes.

## Rule this run bought

**A "read-only" command is not automatically a safe command.** `install-console` writes no NVRAM and
changes no state we care about, and it still ended the session — because it reconfigures the very
channel the investigation depends on. The safety question is not only "does this persist" but **"can
this break the instrument I am reading through."** Console, input device, and interrupt plumbing all
fall in that second category, and the same logic is why this project logs from task level and not from
an ISR.

## What each outcome means for goal 3

| Result | Meaning |
|---|---|
| D2 + D5 both pass | Best case. The boot machinery already ships on the card; goal 3 is NVRAM plus a blessed volume. No FCode authoring. |
| D2 passes, D5 fails | Methods exist but the read path is broken. The dumped image is now the reference for fixing exactly the failing stage. |
| D2 fails | The FCode names the node and little else. Goal 3 needs real FCode work — but we have ~220 KB free and a working example to study. |
| D3 shows `device_type` ≠ `block` | Possibly the whole reason the card is never offered as a boot device, and possibly a small fix. |
