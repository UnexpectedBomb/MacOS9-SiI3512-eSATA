/*
 * sil3512_hw.c — SiI3512 controller bring-up (Milestone 2), OS-independent.
 *
 * Mirrors the init that Linux sata_sil.c performs (sil_init_controller +
 * libata SATA link-up), translated to our register helpers:
 *   - per-port FIFO config from the PCI cache-line size
 *   - the RERR-on-DMA-activate errata fix (the 3512/3114 quirk)
 *   - SATA link bring-up: COMRESET via SControl, wait for SStatus DET==3
 *   - clear SError, then unmask the port's IDE interrupt in SYSCFG
 *
 * Runtime behavior is untested until hardware bring-up (M5) — same posture as
 * the EHCI M2 core. What this milestone guarantees: correct register
 * programming and a clean compile/link against the real OS imports.
 */
#include "sil3512.h"

UInt32 sil_scr_read(sil_softc *sc, int port, UInt32 scrOff)
{
    return sil_r32(sc->bar5, kSilPort[port].scr + scrOff);
}
void sil_scr_write(sil_softc *sc, int port, UInt32 scrOff, UInt32 val)
{
    sil_w32(sc->bar5, kSilPort[port].scr + scrOff, val);
}

/*
 * Bring up one SATA port's PHY link.
 * Sequence (SATA SControl/SStatus, per AHCI/libata convention):
 *   1. assert COMRESET (SControl DET=1, IPM=disable partial+slumber)
 *   2. hold ~2 ms, then release (DET=0)
 *   3. poll SStatus until DET==3 (device present + PHY comm established)
 * Returns 1 if a device is present and ready, 0 if the port is empty.
 */
int sil_port_linkup(sil_softc *sc, int port)
{
    UInt32 ssts;
    int tries;

    /* ★★★★★ v121 -- A COMRESET CANNOT CONJURE A DEVICE THAT IS NOT PLUGGED IN. Ask first.
     * SStatus DET == 0 means "no device detected" -- cable pulled, drive powered off. Resetting the PHY
     * and then waiting for it to train is pure dead time in that case, and this function is on the
     * recovery path that a RUDE REMOVAL walks repeatedly: each failed op reaches it, and with the
     * circuit breaker allowing eight consecutive failures the stall multiplies. Fail immediately
     * instead, so a yanked cable produces a prompt offLinErr rather than a frozen machine.
     * (DET == 1 -- device present, no communication -- is still worth a reset, so only 0 exits early.) */
    ssts = sil_scr_read(sc, port, SIL_SCR_STATUS);
    if ((ssts & SIL_SSTS_DET_MASK) == 0) return 0;

    /* ★ v159: sil_spin_ms, not sil_delay_ms. This 2 ms COMRESET-assert width was the ONLY Delay()
     * between a DMA short and a recovered port -- the single line that forced both recovery sites in
     * sil3512_ata.c to be skipped below task level. With a spin, linkup is legal at levels 0 and 2. */
    sil_scr_write(sc, port, SIL_SCR_CONTROL, SIL_SCTL_IPM_NONE | SIL_SCTL_DET_INIT);
    sil_spin_ms(2);
    sil_scr_write(sc, port, SIL_SCR_CONTROL, SIL_SCTL_IPM_NONE | SIL_SCTL_DET_NONE);

    /* ⚠ v121 -- THE COMMENT HERE USED TO SAY "~100 ms" AND IT WAS WRONG BY 16.7x. The loop ran 100
     * iterations of sil_delay_ms(1), and sil_delay_ms is Delay(), whose granularity is one 60 Hz TICK --
     * so the real bound was ~1.67 SECONDS. Same trap as the v98 hang (see the note on tf_wait): a number
     * whose unit is a lie propagates into every conclusion drawn from it.
     * ⚠ AND I AM DELIBERATELY NOT "CORRECTING" IT TO 100 ms. 1.67 s is what this driver has always
     * actually allowed, every successful link-up in the project's history happened under that budget,
     * and a spun-down SSD can genuinely need hundreds of milliseconds. Cutting the real budget by 16x
     * on the strength of a stale comment would be changing behaviour while claiming to fix a comment.
     * So: same effective duration, now stated honestly and measured on a real clock instead of ticks. */
    (void)tries;
    /* ★ v159: the train budget is LEVEL-AWARE. At task level, 1.7 s -- the historical budget every
     * successful link-up ever ran under (see the v121 note above). At deferred level (2), 250 ms:
     * spinning inside a deferred task starves every OTHER deferred task, so the budget must be small
     * -- and it can be, because this path at level 2 only ever follows a FIFO-overrun short on a
     * HEALTHY device: v158's U phase measured detect+recover+PIO at 86 ms worst, so 250 ms is ~10x
     * the observed need. A device that genuinely needs longer (deep GC stall) fails soft here and
     * the next task-level op recovers it under the full budget, exactly as before v159. */
    { extern UInt32 gSilIntLevel;
      UInt32 budget = (gSilIntLevel != 0UL) ? 250000UL : 1700000UL;
      UInt32 t0 = sil_usec_now();
      for (;;) {
          ssts = sil_scr_read(sc, port, SIL_SCR_STATUS);
          if ((ssts & SIL_SSTS_DET_MASK) == SIL_SSTS_DET_READY) {
              sil_scr_write(sc, port, SIL_SCR_ERROR, 0xFFFFFFFFUL);  /* clear SError */
              return 1;
          }
          if ((UInt32)(sil_usec_now() - t0) > budget) return 0;
      } }
}

/* Apply the 3512 R_ERR-on-DMA-activate FIS errata fix on a port
 * (sata_sil.c: if (sfis_cfg & 3) == 1, clear the low two bits). */
/* ★★★★★ v153 -- THE 3512 ERRATA WORKAROUND HAD THREE DEFECTS AND MAY NEVER HAVE BEEN IN FORCE.
 * docs/SERITEK-SHORTCUT.md predicted our exact symptom: the SiI3512 needs the RERR_ON_DMA_ACT
 * workaround that the 3112 does not, and without it a driver can "boot yet be unreliable UNDER DMA
 * LOAD on the 3512". That is the truncation this investigation has been chasing since v92.
 *   1. CONDITIONAL. It only wrote when (tmp & 3) == 1. After a COMRESET clears the field to 0 the
 *      condition is false and it did nothing at all.
 *   2. APPLIED BEFORE THE COMRESET. sil_hc_init called it, then sil_port_linkup -- and v94 already
 *      established that a COMRESET clears the FIFO threshold and xfer_mode, which is exactly why
 *      sil_program_xfer_mode sits AFTER linkup. sfis_cfg (0x14C/0x1CC) lives in the same SATA block
 *      as SControl, so a reset issued through SControl plausibly clears its siblings too.
 *   3. NO READBACK. Nothing ever verified the write landed, so "we handle this" was an assumption.
 * ⇒ Unconditional now (clearing the low two bits is idempotent), applied AFTER link-up, re-applied by
 * sil_program_port_cfg on every recovery path, and the before/after values are STORED so the scan can
 * log them. "Applied" must be provable by reading the register back. */
static void sil_apply_rerr_quirk(sil_softc *sc, int port)
{
    UInt32 before = sil_r32(sc->bar5, kSilPort[port].sfis_cfg);
    /* ★ v156: RESTORED to Linux's exact semantics, read from sata_sil.c directly this time:
     *     tmp = readl(mmio_base + sil_port[i].sfis_cfg);
     *     if ((tmp & 0x3) != 0x01) continue;
     *     writel(tmp & ~0x3, mmio_base + sil_port[i].sfis_cfg);
     * i.e. rewrite ONLY the 0x01 pattern; any other value is left as found. My v153 "fix" made the
     * write unconditional after calling the original conditional a defect -- the prior art says the
     * conditional WAS the design. Harmless on this card either way (the field reads 0x00, so Linux
     * skips and the unconditional write wrote the same value back -- v153b proved before==after on
     * hardware), but there is no reason to differ from the reference driver on a register whose
     * other bits' meaning we do not know. */
    if ((before & 0x3UL) == 0x01UL)
        sil_w32(sc->bar5, kSilPort[port].sfis_cfg, before & ~0x3UL);
    sc->sfisBefore[port] = before;
    sc->sfisAfter[port]  = sil_r32(sc->bar5, kSilPort[port].sfis_cfg);
}

/* ★ v94: the two experiment knobs. Defaults are the ANSWER CANDIDATES, not the old behaviour:
 * xfer_mode = 3 (UDMA) because the register was never programmed at all, and FIFO = 0x0202 because
 * v93 measured the PCI cache-line register at 1 dword -- a nonsense 4-byte line for a G4 -- which
 * drove the FIFO threshold to its 0x0101 minimum. Both are swept by the disk.c matrix. */
UInt32 gSilXferMode = 3;          /* 3 = UDMA; 0xFF = leave as found */
/* ★★★★★ v173 -- 0x0101, THE MINIMUM, BECAUSE THE TWO REGIMES RANK THIS KNOB IN OPPOSITE DIRECTIONS.
 * The FIFO threshold is now the single best-documented illustration of rule 9 in this project:
 *     v164, kOpen, IDLE bus : 0x0202=54%  0x0303=53%  0x0505=54%  0x0909=42%  -> deeper looked BEST
 *     production, CONTENDED : 0x0202=9.5%                         0x0909=43.9% -> deeper is 4.6x WORSE
 * Same register, same card, opposite verdicts, because the regimes differ. v172 shipped 0x0909 on the
 * strength of the idle-bus sweep and the short rate quadrupled; the readback confirmed the write took
 * (reg 0x40 = 0x00000909), so this is a real measurement rather than a failed poke.
 * MECHANISM: the threshold is how much the chip accumulates BEFORE it asks for the bus. On an idle bus
 * waiting costs nothing -- the grant is always there -- so a deeper threshold just means fatter, more
 * efficient bursts. Under contention, waiting is precisely how the FIFO fills to overflowing before it
 * ever wins a grant. Contended transfers want to ask EARLY AND OFTEN and drain continuously.
 * ⇒ Two production points establish the direction (lower is better); 0x0101 is the minimum the field
 * allows and the only untested value below the one that gave 9.5%. If it beats 0x0202 this knob is
 * settled from below; if it is worse, 0x0202 is the optimum and the knob is finished either way.
 * ⚠ v93 originally derived 0x0202 from the PCI cache-line register reading 1 dword and called that a
 * "nonsense 4-byte line". It may not have been nonsense: a minimal threshold is what a contended
 * shared bus actually wants, and the card's own FCode may have known that. */
UInt32 gSilFifoCfg  = 0x0101;     /* v173: minimum threshold -- ask for the bus early and often */
/* v96: 8 sectors = 4096 bytes, the largest size v95 completed by DMA with margin. The worst ceiling
 * v95 observed under contention was 7164 bytes, so 15 (Linux's value, 7680) is NOT safe here -- 8
 * keeps a 1.75x margin against the worst measurement rather than sitting 500 bytes above it. The
 * v96 reliability sweep re-derives this on hardware with repetition instead of a single shot. */
UInt32 gSilMaxSect  = 8;

/* Program per-port FIFO arbitration. gSilFifoCfg wins when nonzero; otherwise derive it the way
 * sata_sil.c does (raw = PCI_CACHE_LINE_SIZE reg; cls = (raw>>3)+1; writew((cls<<8)|cls)). */
static void sil_program_fifo(sil_softc *sc, int port)
{
    UInt8  clsRaw = sil_pci_cacheline();     /* raw register, in 32-bit dwords */
    UInt32 cls;
    /* ★★ v91: NEVER LEAVE THE FIFO UNPROGRAMMED. Linux warns and continues when the PCI cache-line
     * register reads 0 ("Driver may not function"); on this machine it genuinely can read 0, and an
     * unconfigured FIFO stalls any transfer larger than a sector -- the v90 fault. So fall back to a
     * sane 32-byte (8-dword) cache line, which is what these G4-era bridges use anyway, and program
     * the register unconditionally. The value is logged by the caller so it is verified, not assumed. */
    if (clsRaw == 0) clsRaw = 8;             /* 8 dwords = 32-byte cache line */
    cls = (UInt32)(clsRaw >> 3) + 1;
    if (cls > 0x1F) cls = 0x1F;              /* the field is 5 bits per half */
    if (gSilFifoCfg) {                       /* v94: explicit override (the swept value) */
        sil_w16(sc->bar5, kSilPort[port].fifo_cfg, (UInt16)gSilFifoCfg);
        cls = (gSilFifoCfg & 0xFF);
    } else {
        sil_w16(sc->bar5, kSilPort[port].fifo_cfg, (UInt16)((cls << 8) | cls));
    }
    sc->fifoCls = (UInt8)cls;
    sc->fifoRaw = clsRaw;
}

/* ★★★★★ v94 -- THE TRANSFER MODE, PROGRAMMED FOR THE FIRST TIME.
 * sata_sil.c, sil_set_mode(): read the per-port xfer_mode register, clear bits 5,4,1,0, then set
 * bits[1:0] to device 0's mode and bits[5:4] to device 1's. 0 = PIO0/1/2, 1 = PIO3/4, 2 = MDMA,
 * 3 = UDMA. A SATA port has exactly one device, so device 1's field stays 0.
 * This driver has never touched this register. If the FCode left the port in a PIO mode, arming the
 * bus-master engine against a PIO-mode port is precisely the v92/v93 fault: partial data, truncation
 * at a non-deterministic offset, IRQ asserted with ACTIVE still set and bytes remaining -- and one
 * 512-byte sector (a single DRQ block) squeezing through while 8 never do. The as-found value is
 * captured BEFORE the write, so the log answers the question whether or not the fix works. */
static void sil_program_xfer_mode(sil_softc *sc, int port)
{
    UInt32 tmp = sil_r32(sc->bar5, kSilPort[port].xfer_mode);
    /* ★ v95: LATCH IT ONCE. v94 re-captured "as-found" on every call, so once the matrix had
     * programmed UDMA the next cell's control condition read back 3 and the experiment lost its
     * baseline after cell 1 -- the log's own "xfer-mode=3 (as-found)" for cell 2 gave it away.
     * 0xFF = not yet captured (a real value is always <= 0x3F). */
    if (port == 0 && sc->xferAsFound == 0xFF) sc->xferAsFound = (UInt8)(tmp & 0x3F);
    if (gSilXferMode <= 3) {
        tmp &= ~((1UL << 5) | (1UL << 4) | (1UL << 1) | (1UL << 0));
        tmp |= (gSilXferMode & 0x3UL);                   /* device 0 */
        sil_w32(sc->bar5, kSilPort[port].xfer_mode, tmp);
        (void)sil_r32(sc->bar5, kSilPort[port].xfer_mode);   /* flush */
    }
    if (port == 0)
        sc->xferNow = (UInt8)(sil_r32(sc->bar5, kSilPort[port].xfer_mode) & 0x3F);
}

/* v94: re-apply both knobs. A COMRESET may clear them, so the matrix calls this immediately before
 * every attempt rather than trusting that hc_init's values survived the previous cell's recovery. */
void sil_program_port_cfg(sil_softc *sc, int port)
{
    sil_program_fifo(sc, port);
    sil_program_xfer_mode(sc, port);
    /* ★ v153: and the 3512 errata workaround, which was MISSING here. This function is called after
     * every recovery COMRESET precisely because a reset clears port configuration -- leaving the one
     * quirk that the 3512 specifically needs out of it made DMA unreliable exactly when it had just
     * been recovered. */
    sil_apply_rerr_quirk(sc, port);
}

/* ★★★ v76 — MASK the IDE interrupts. INVERTED from every version before it, which UNMASKED them
 * (faithfully copied from sata_sil.c, where it is correct because Linux HAS an interrupt handler).
 * We are a POLLED driver: no handler is ever installed, and the completion path only cleared the
 * BMDMA IRQ latch BEFORE each op -- so from the final scan DMA's completion onward the card held
 * INTA ASSERTED into an interrupt line nobody owns. That is the unserviced-level-interrupt landmine
 * both USB2 precedents name (the B&W b9 storm; the shared-line chaining rule), and its delivery
 * timing -- whenever that line is enabled/serviced, which varies boot to boot -- matches the
 * "kOpen scan works, taskfile gated seconds later" signature exactly. A polled driver wants the
 * chip's interrupts OFF, both ports, unconditionally. */
static void sil_mask_irq(sil_softc *sc, int port)
{
    UInt32 cfg = sil_r32(sc->bar5, SIL_SYSCFG);
    cfg |= (SIL_MASK_IDE0_INT << port);
    sil_w32(sc->bar5, SIL_SYSCFG, cfg);
}

/* ★★★★★ v101 -- ASK THE HARDWARE, DO NOT TRUST A LATCHED FLAG. THE HARDWARE IS THE AUTHORITY.
 * The v100 ring proved that every one of 473 File-Manager operations SUCCEEDED -- reads and writes, at
 * 1, 16, 32, 33 and even 1024 blocks, wide and non-wide, all stage 9 / ret 1. Writes work. So the -65
 * the user saw on every file copy did NOT come from a failed transfer; it came from the ONE offLinErr
 * path that returns before disk_io records anything:
 *     if (!gSil.inited || !gSil.port[d->port].present) return offLinErr;
 * and `present` is a CACHED FLAG that three different recovery paths overwrite with the result of a
 * COMRESET -- sil_ata_rw_dma's wedge handler (twice) and sil_hc_init via sil_remount_recover. One
 * COMRESET that comes back slow, and `present` latches 0: the medium is declared permanently ABSENT,
 * every subsequent op returns -65 with NO ring record, and the volume is dead for the rest of the
 * session with no way back. It also explains the crash when the user tried to copy files in that same
 * session afterwards, on a port that had been torn down under them.
 * ⚠ This is the same disease already recorded in this project's notes as "recovery paths must fail
 * open": a recovery path that can permanently disable the device is worse than no recovery at all.
 * So absence becomes a QUESTION asked of SStatus, not a flag anyone can poison -- and asking repairs
 * the cache as a side effect, so a stale 0 can never strand the volume. SStatus lives in the SCR
 * block, which has never faulted in any run of this project, so this is free and safe. */
int sil_port_ready(sil_softc *sc, int port)
{
    UInt32 ss;
    if (sc->bar5 == 0) return 0;
    ss = sil_scr_read(sc, port, SIL_SCR_STATUS);
    if ((ss & SIL_SSTS_DET_MASK) == SIL_SSTS_DET_READY) {
        sc->port[port].present = 1;          /* self-healing: the link is up, so say so */
        return 1;
    }
    return 0;
}

OSStatus sil_hc_init(sil_softc *sc)
{
    int port;

    sc->nPorts = SIL3512_N_PORTS;
    for (port = 0; port < SIL3512_N_PORTS; port++) {
        sil_program_fifo(sc, port);
        sc->port[port].present = (UInt8)sil_port_linkup(sc, port);
        /* ★ v153: AFTER link-up, not before. The COMRESET inside sil_port_linkup was clearing it --
         * the same reason sil_program_xfer_mode is ordered after this call. */
        sil_apply_rerr_quirk(sc, port);
        /* v94: AFTER link-up -- the mode register is meaningless (and possibly reset) until the PHY
         * is up and the device is addressable, and hc_init's own COMRESET happens right above. */
        sil_program_xfer_mode(sc, port);
        sil_mask_irq(sc, port);          /* v76: BOTH ports, present or not -- polled driver */
        /* ★ v77: also zero SIEN, the SATA-side interrupt enables (0x148/0x1C8) -- the second
         * interrupt door, which nothing ever programmed: it sat at whatever OF's FCode left.
         * PhyRdy-change / CRC / device-exchange events otherwise assert the same INTA line the
         * v76 mask closed on the IDE side. Also makes the SATA block's state DETERMINISTIC for
         * the healthy-vs-gated diff. */
        sil_w32(sc->bar5, kSilPort[port].sien, 0);
        /* IDENTIFY + capacity/model come in M3 (command engine). */
    }
    return 0;
}
