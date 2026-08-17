# v76 test card — interrupt hygiene: the unmask-without-handler landmine, removed

**What the v75 captures established.** The chip-gate is real and live-proven: SCR readable with
SStatus `0x113` (link up, device present) while the taskfile in the **same 4K page** bus-errors.
The gate slams in the seconds between the kOpen scan (which works) and the first File-Manager read.
USB-at-boot was falsified as the variable (crashed with it unplugged).

**What the audit then found in our own code.** `sil_hc_init` **UNMASKED** the SiI's per-port IDE
completion interrupts (copied from Linux's `sata_sil.c`, where a handler exists) — but we are a
POLLED driver: no handler, and the BMDMA IRQ latch was cleared only *before* each op. Net effect:
from the final scan DMA's completion onward, **the card held INTA asserted into an interrupt line
nobody owns.** Delivery of that screaming level interrupt depends on when/whether the line is
enabled — which varies boot to boot, matching the intermittency. Both USB2 precedents name this
exact hazard class. Whether the storm's endpoint is THE chip-gate mechanism is unproven — but the
configuration was wrong regardless.

**v76:** (1) interrupts **MASKED**, both ports, unconditionally; (2) the IRQ|ERR latches cleared at
op END as well; (3) a **global-block dump** (bar5+0x00..0x4C — BMDMA, FIFO, SYSCFG; readable even
when gated) written at scan end (healthy BASELINE) and from the guard's failure path (GATED) — so
if the gate ever fires again, the log itself carries the before/after diff of the chip's state.

## Artifacts (staged)

| file | md5 |
|---|---|
| `MDD_G4_MassStorage_ROM_v76.hqx` | `c753a77f5a1752b7a554bdfbf2d7fbcf` |
| `SiI3512Probe_v76.bin` | `024f2d8f9940cf16c992254e25cd4ef8` |

Banners must read **v76**. USB drive: leave it UNPLUGGED for run 1 (keep the variable set identical
to the run that just crashed — the only change is the driver).

## Run 1 — same conditions as the crash, new driver

Install v76, **warm boot** (as before), run the probe.
- **Clean mount** ⇒ the interrupt landmine was load-bearing. Then immediately re-run the whole
  v74-style session (writes, DFA Verify — the wide fix still awaits its proof — icon check), and a
  second warm reboot + immediate probe for repeatability.
- **Gated again** ⇒ the Driver Log now ends with the **GATED global-block dump** — send it; the
  BASELINE/GATED diff names the chip state (a changed BMDMA status byte, FIFO cfg, or SYSCFG word
  points straight at the mechanism). Then two things, no rebuild:
  1. MacsBug: `dm 80081000 40` (the same block, from the debugger) + `sc`
  2. **Cold boot test**: full shutdown, power off, count to ten, power on, probe — the
     warm-state-persistence question, still unasked.

## Send back
Both logs (+ the MacsBug photo if it crashed). The global-block dump lines are the payload.
