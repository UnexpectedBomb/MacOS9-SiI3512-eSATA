#!/usr/bin/env python3
"""check-measure-block.py — an EXECUTABLE version of the pre-stage verification checklist.

    check-measure-block.py <src/sil3512_disk.c> <built.pef> [--block SIL_DMA_TUNE]

WHY THIS EXISTS. The checklist in [[feedback_second_verification_pass_before_every_build]] is prose,
and prose gets forgotten between builds. v143 hung the user's machine by reintroducing PCI latency
240 -- the exact value v141 had removed for causing the v140 hang -- and by writing to the log while
that latency was live. Both are mechanically detectable: a literal in an array, and an ordering of
two calls. "Be more careful" is not a mechanism; a script that refuses to pass is.

Every check here maps to a REAL regression that cost a boot:

  1. LATENCY CEILING          v140 (240) and v143 (192,240) hung; v141/v142 (max 128) did not. A
                              192..240 clock bus-hold starves the shared 33 MHz bus that also carries
                              the boot disk, so anything doing File Manager I/O crawls.
  2. LOG WRITE WHILE HOT      the actual hang mechanism: 8 FSWrite+FlushVol calls executed while the
                              card held the bus. This project measured FSWrite at ~190 ms/line under
                              load and up to 30 s in the USB2 case.
  3. WALL-CLOCK ABORT         v140 had none at all; kOpen blocks the boot, so an unbounded sweep is a
                              hang by construction.
  4. CONFIG RESTORED          v129 corrupted a volume partly because state was left changed; every
                              measurement must put the shipping config back on every exit path.
  5. PROOF FLAGS AT 0         a measurement build must never ship DMA enabled. v129 set a proof flag
                              by omission and corrupted a user's volume.
  6. STRINGS REACH THE PEF    a python replace where new == old printed "ok" and changed nothing; only
                              `strings` on the built PEF caught it.

Exit status 0 = safe to stage. Non-zero = do not stage.
"""
import os, re, subprocess, sys

LATENCY_CEILING = 128
WORST_CASE_LIMIT_S = 60

def fail(msgs, m):
    msgs.append(("FAIL", m))

def ok(msgs, m):
    msgs.append(("ok", m))

def strip_comments(text):
    """Blank out /* ... */ and // ... so a regex cannot match code that is only being DESCRIBED.
    CLAUDE.md states this for the interrupt-level static audit -- "strip comments and string literals
    first or function names inside comments create phantom edges" -- and this tool needs the same
    discipline. It flagged v151 for "gSilMaxSect is assigned from kSilDmaMaxReq" when the only
    remaining occurrence was a comment explaining the v150 bug we had just fixed."""
    out, i, n = [], 0, len(text)
    while i < n:
        if text.startswith("/*", i):
            j = text.find("*/", i + 2); j = n if j < 0 else j + 2
            out.append(" " * (j - i)); i = j
        elif text.startswith("//", i):
            j = text.find("\n", i); j = n if j < 0 else j
            out.append(" " * (j - i)); i = j
        else:
            out.append(text[i]); i += 1
    return "".join(out)


def enabled_block(src, name):
    """Return the CONCATENATED text of every #if <name> ... #endif region, or None.
    v159 split one feature across two regions (a DeferredTask proc at file scope + the kOpen block
    that drives it); returning only the first region made the guard demand aborts and restores from
    a lump of statics and fail a correct build. A flag's code is the UNION of its regions."""
    out, pos = [], 0
    while True:
        start = src.find("#if " + name + "\n", pos)
        if start < 0:
            break
        end = src.find("#endif /* " + name + " */", start)
        if end < 0:
            end = src.find("#endif", start)
            if end < 0:
                end = len(src)
        out.append(src[start:end])
        pos = end + 1
    return "\n".join(out) if out else None

def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    srcpath, pefpath = sys.argv[1], sys.argv[2]
    block_name = "SIL_DMA_TUNE"
    if "--block" in sys.argv:
        block_name = sys.argv[sys.argv.index("--block") + 1]
    src = open(srcpath, encoding="utf-8").read()
    msgs = []

    # ⚠ REFUSE A STALE PEF. On 2026-08-19 this script reported "all checks passed" for a source tree
    # that DID NOT COMPILE: it read the PEF left over from the previous successful build. A guard that
    # validates yesterday's binary against today's source is worse than no guard.
    try:
        if os.path.getmtime(pefpath) < os.path.getmtime(srcpath):
            fail(msgs, "the PEF is OLDER than the source -- this build did not compile, or was not "
                       "rebuilt. Every check below would describe a stale binary.")
    except OSError as _e:
        fail(msgs, "cannot stat the PEF or source (%s)" % _e)

    # ---- 1. latency ceiling, anywhere in the file -------------------------------------------
    bad_lat = []
    for m in re.finditer(r'sil_pci_set_latency\(\s*(\d+)\s*\)', src):
        if int(m.group(1)) > LATENCY_CEILING:
            bad_lat.append(int(m.group(1)))
    for m in re.finditer(r'static const UInt8\s+lats\[\]\s*=\s*\{([^}]*)\}', src):
        for v in re.findall(r'\d+', m.group(1)):
            if int(v) > LATENCY_CEILING:
                bad_lat.append(int(v))
    if bad_lat:
        fail(msgs, "PCI latency %s exceeds the ceiling of %d. v140 (240) and v143 (192,240) HUNG the "
                   "machine; v141/v142 (max 128) did not." % (sorted(set(bad_lat)), LATENCY_CEILING))
    else:
        ok(msgs, "latency ceiling: nothing above %d" % LATENCY_CEILING)

    blk = enabled_block(src, block_name)
    if blk is None:
        fail(msgs, "could not find the #if %s block in %s" % (block_name, srcpath))
        report(msgs); return 1

    # ---- 2. no File Manager log write while a raised latency is live -------------------------
    events = [(m.start(), m.group(0)) for m in re.finditer(
        r'sil_pci_set_latency\(lats\[[^\]]*\]\)|sil_pci_set_latency\(\s*16\s*\)|DWriteRaw|D1S|D1N|D1X', blk)]
    hot, hot_writes = False, 0
    for _, ev in events:
        if ev.startswith("sil_pci_set_latency(lats"):
            hot = True
        elif ev.startswith("sil_pci_set_latency("):
            hot = False
        elif hot:
            hot_writes += 1
    if hot_writes:
        fail(msgs, "%d File Manager log write(s) occur while a raised PCI latency is live. That is the "
                   "v140/v143 hang mechanism: FSWrite+FlushVol on a starved bus." % hot_writes)
    else:
        ok(msgs, "no log write happens while latency is raised")

    # ---- 2b. IS THIS A kOpen SWEEP, OR INLINE PRODUCTION INSTRUMENTATION? --------------------
    # ⚠ v174: checks 3 and 4 encode the shape of a kOpen MEASUREMENT BLOCK -- a bounded loop that
    # raises hardware config, so it needs a wall-clock abort and a restore. Rule 9 forced a second,
    # legitimate shape: instrumentation that lives in the PRODUCTION path (rotate a parameter per
    # real request, count the outcome) because an idle-bus sweep cannot measure contention at all.
    # That shape has no loop to abort and no config to restore, so demanding them is the guard
    # applying the wrong template -- and silently exempting it would be how the next v143 happens.
    # So the exemption is MECHANICALLY DETERMINED, not asserted: it holds only if the block contains
    # no loop construct AND never writes the latency or FIFO registers. If either appears, the block
    # is treated as a sweep and must satisfy both checks in full.
    blk_nc = strip_comments(blk)
    has_loop = re.search(r'\b(for|while)\s*\(', blk_nc) is not None
    touches_hw = ('sil_pci_set_latency' in blk_nc) or ('gSilFifoCfg' in blk_nc)
    inline_instr = (not has_loop) and (not touches_hw)
    if inline_instr:
        ok(msgs, "INLINE PRODUCTION INSTRUMENTATION (no loop, no latency/FIFO write) -- checks 3 and "
                 "4 are inapplicable by construction, not waived")

    # ---- 3. a wall-clock abort must exist and be checked inside the innermost loop -----------
    n_abort = len(re.findall(r'kAbortUs|kWallAbortUs', blk))
    if inline_instr:
        pass
    elif n_abort < 2:
        fail(msgs, "only %d wall-clock abort check(s) in the block. kOpen blocks the boot, so every "
                   "phase needs one (v140 had zero and hung ~17 min)." % n_abort)
    else:
        ok(msgs, "wall-clock abort checked %d times" % n_abort)

    # ---- 4. shipping config restored ---------------------------------------------------------
    # ⚠ v156: this check used to REQUIRE `gSilUsePio = 1` and `sil_pci_set_latency(16)` -- the
    # v147-era shipping config, frozen into the CHECKER. That is the very stale-restore disease that
    # let v154 ship a dead config (the SIL_DMA_SHIP block "restoring" PIO over a DMA-shipping
    # driver). The shipping posture changes across versions, so each key accepts the historical
    # literal OR the current-constants form; what stays invariant is that SOME restore of each knob
    # is present in the block.
    need = {"transport restored": ["gSilUsePio = 1", "gSilUsePio = 0"],
            "fallback re-armed":  ["gPioNoFallback = 0"],
            "latency restored":   ["sil_pci_set_latency(16)", "sil_pci_set_latency(kSilDmaLatency)"],
            "cap restored":       ["gSilMaxSect = kSilDmaChunk"]}
    missing = [d for d, pats in need.items() if not any(k in blk for k in pats)]
    if inline_instr:
        missing = []
    if missing:
        fail(msgs, "shipping config not fully restored in the block: missing %s" % ", ".join(missing))
    else:
        ok(msgs, "shipping config restored (transport, fallback, latency, cap)")

    # ---- 5. proof flags -------------------------------------------------------------------
    # A MEASUREMENT build must never enable DMA in the shipping path (v129 did it by omission and
    # corrupted a volume). But a SHIPPING build legitimately sets a flag once a run has earned it, so
    # --shipping converts this from a hard FAIL into a citation review: the flag may be 1, and the
    # comment above the #define must cite the run that proved it. A flag set with no citation still
    # fails, because "flipping a flag to 1 must cite a hardware run" is the whole rule.
    shipping = "--shipping" in sys.argv
    for flag in ("kSilDmaReadProven", "kSilDmaWriteProven"):
        m = re.search(r'#define\s+%s\s+(\d+)' % flag, src)
        if not m:
            fail(msgs, "%s not found -- the per-direction gate is missing" % flag)
            continue
        val = m.group(1)
        if val == "0":
            ok(msgs, "%s = 0" % flag)
        elif not shipping:
            fail(msgs, "%s is %s, not 0. A measurement build must not enable DMA in the shipping path; "
                       "v129 did this by omission and corrupted a volume. Pass --shipping only for a "
                       "real release build." % (flag, val))
        else:
            # find the comment block immediately above the #define and require a run citation
            head = src[:m.start()]
            tail = head.rsplit("*/", 1)[0] if "*/" in head else ""
            just = tail[-1400:] if tail else ""
            cited = re.findall(r'\bv1[0-9][0-9]\b', just)
            if cited:
                msgs.append(("warn", "%s = %s (SHIPPING). Justification cites %s -- REVIEW that the "
                                     "cited run actually measured this direction." % (flag, val,
                                     ", ".join(sorted(set(cited))[-4:]))))
            else:
                fail(msgs, "%s is %s but the comment above it cites NO hardware run. Flipping a proof "
                           "flag must name the run that earned it." % (flag, val))

    # ---- 5b. a block that FORCES DMA must not use request sizes the gate will reject ----------
    # v147 measured PIO in both regimes and reported a triumphant 2058 KB/s: it forced DMA via
    # gSilTestForceDmaReads but used kReq = 128 blocks, while the gate rejects anything above
    # kSilDmaMaxReq (96). Every request took the PIO branch and DMA never ran. Mechanically checkable,
    # so it is now checked.
    m_gate = re.search(r'#define\s+kSilDmaMaxReq\s+(\d+)', src)
    gate = int(m_gate.group(1)) if m_gate else None
    if gate and "gSilTestForceDmaReads = 1" in blk:
        too_big = []
        for m in re.finditer(r'const UInt32 k(?:Req|Blocks|Size)\s*=\s*(\d+)UL', blk):
            if int(m.group(1)) > gate:
                too_big.append(int(m.group(1)))
        if too_big:
            fail(msgs, "this block forces DMA but uses request size(s) %s, above the gate's "
                       "kSilDmaMaxReq=%d. The gate would send every such request to PIO and the run "
                       "would measure PIO while reporting success (v147 did exactly this)."
                       % (sorted(set(too_big)), gate))
        else:
            ok(msgs, "forced-DMA request sizes are within the gate (kSilDmaMaxReq=%d)" % gate)

    # ---- 5c. the shipping config must use the VALIDATED chunk cap, not the request gate --------
    # v150 shipped gSilMaxSect = kSilDmaMaxReq. Raising the request gate 96 -> 128 therefore raised the
    # CHUNK CAP to 128 too -- 65536 bytes, the PRD 16-bit overflow that v128 measured at 0/6 -- and left
    # latency at 16. Every 64 KB request truncated and fell back to PIO, so five hardening tests passed
    # while bulk I/O never used DMA. The cap and the gate are DIFFERENT quantities; only the cap was
    # ever validated. Mechanically checkable, so check it.
    m_rp = re.search(r'#define\s+kSilDmaReadProven\s+(\d+)', src)
    if m_rp and m_rp.group(1) != "0":
        code = strip_comments(src)   # comments DESCRIBE bugs; never match them
        bad = []
        if re.search(r'gSilMaxSect\s*=\s*kSilDmaMaxReq', code):
            bad.append("gSilMaxSect is assigned from kSilDmaMaxReq (the REQUEST GATE) somewhere -- it "
                       "must come from the validated chunk cap")
        if not re.search(r'#define\s+kSilDmaChunk\s+\d+', src):
            bad.append("no kSilDmaChunk constant -- the validated chunk cap is not named")
        if re.search(r'sil_pci_set_latency\(\s*16\s*\)', code) and \
           not re.search(r'sil_pci_set_latency\(kSilDmaLatency\)', code):
            bad.append("the shipping config still sets latency 16; the validated value is 128")
        if bad:
            for bmsg in bad:
                fail(msgs, "DMA reads are ENABLED but " + bmsg)
        else:
            ok(msgs, "shipping config uses the validated chunk cap and latency constants")

    # ---- 6. worst-case runtime, from the actual loop bounds ---------------------------------
    DEADLINE_S = 3.0          # the DMA engine's hard deadline per failing attempt
    # ⚠ DO NOT SILENTLY DEFAULT A MISSING ARRAY TO 1. The v147 SIL_DMA_SHIP block uses a different
    # shape entirely (two regions x a batch count), so every array defaulted to 1 and this reported
    # "2 attempts / 6 s worst case" for a block whose real pathological path is ~34 s. A guard that
    # cannot parse the loop shape must SAY SO, not manufacture a reassuring number -- the same
    # dangerous direction as the earlier first-match-wins bug.
    arrays, missing_arrays = {}, []
    for nm in ("lats", "fifos", "caps"):
        m = re.search(r'static const \w+\s+%s\[\]\s*=\s*\{([^}]*)\}' % nm, blk)
        if m:
            arrays[nm] = len(re.findall(r'0x[0-9A-Fa-f]+|\d+', m.group(1)))
        else:
            arrays[nm] = 1
            missing_arrays.append(nm)
    if len(missing_arrays) == 3:
        msgs.append(("warn", "CANNOT DETERMINE THE LOOP SHAPE -- none of lats[]/fifos[]/caps[] found in "
                             "this block, so the worst case below is NOT a measurement. Compute it by "
                             "hand and state it out loud before staging."))
    # ⚠ TAKE THE MAXIMUM read count in the block, not the first match. The first version of this
    # script matched phase A's "k < 2UL" and reported 8 attempts / 24 s while phase B was doing up to
    # 20 reads per cap -- a falsely LOW worst case, which is the v140 failure mode with a green light
    # on top. A guard must err toward overestimating. Early-outs (a per-cap failure cap, a row that
    # ends at its first failure) are invisible here BY DESIGN: they are exactly the kind of reasoning
    # that should be justified out loud rather than assumed by a script.
    read_counts = [int(x) for x in re.findall(r'for \(k = 0; k < (\d+)UL', blk)]
    reads = max(read_counts) if read_counts else 2
    if len(set(read_counts)) > 1:
        msgs.append(("warn", "read loops differ in this block (%s); using the largest, %d"
                             % (sorted(set(read_counts)), reads)))
    combos = arrays["lats"] * arrays["fifos"] * arrays["caps"]
    worst = combos * reads * DEADLINE_S
    ok(msgs, "loop bounds: %d lats x %d fifos x %d caps x %d reads = %d attempts"
             % (arrays["lats"], arrays["fifos"], arrays["caps"], reads, combos * reads))
    if worst > WORST_CASE_LIMIT_S:
        note = ("naive worst case %.0f s exceeds %d s. This is only acceptable if an EXPLICIT bound "
                "makes it unreachable -- a per-cap failure cap, a row that ends at its first failure, "
                "and the wall-clock abort. State that bound out loud when staging; do not let a warn "
                "read as a pass." % (worst, WORST_CASE_LIMIT_S))
        msgs.append(("warn", note))
    else:
        ok(msgs, "pathological worst case %.0f s (limit %d s)" % (worst, WORST_CASE_LIMIT_S))

    # ---- 7. every log literal in the block must reach the built PEF -------------------------
    lits = set()
    for m in re.finditer(r'(?:D1S|PApp)\(\s*(?:L\s*,\s*)?"((?:[^"\\]|\\.){8,})"', blk):
        s = m.group(1)
        if "%" in s or "\\" in s:
            continue
        lits.add(s)
    try:
        raw = subprocess.run(["strings", "-a", pefpath], capture_output=True, text=True,
                             errors="replace").stdout
    except FileNotFoundError:
        raw = ""
    absent = sorted(s for s in lits if s not in raw)
    if not lits:
        msgs.append(("warn", "no long log literals found to verify (check the regex if unexpected)"))
    elif lits and max(lits, key=len) in absent:
        # ⚠ "ALL absent" was too brittle: a literal shared with code OUTSIDE the block (e.g. "READ THIS
        # AS", which the v153 close-census also uses) makes it 20/21 and reads as a partial edit. The
        # robust proxy for "is this block in the binary" is its LONGEST literal, which is far too
        # specific to appear anywhere else.
        msgs.append(("ok", "the %s block is compiled OUT of this PEF (its longest literal is absent; "
                           "%d/%d absent overall) -- expected for a release build"
                           % (block_name, len(absent), len(lits))))
    elif len(absent) == len(lits):
        # ALL absent = the block is compiled out, which is exactly right for a release build.
        # PARTIAL absence is the dangerous case: a silent no-op edit. Distinguish them, because
        # failing a correct release build teaches everyone to ignore the guard.
        msgs.append(("ok", "the %s block is compiled OUT of this PEF (all %d literals absent) -- "
                           "expected for a release build; its internals are not checked here"
                           % (block_name, len(lits))))
    elif absent:
        fail(msgs, "%d/%d log literal(s) are NOT in the built PEF -- a PARTIAL absence means the edit "
                   "did not compile in (a silent no-op). First missing: %r"
                   % (len(absent), len(lits), absent[0][:60]))
    else:
        ok(msgs, "all %d log literals present in the built PEF" % len(lits))

    # ---- 8. a SHIPPING PEF must carry NO measurement block at all -----------------------------
    # v154 (2026-08-19) shipped from build-ship/, whose CMakeCache had SIL_DMA_SHIP=1. That block's
    # exit path does `gSilUsePio = 1` and `sil_pci_set_latency(16)` -- "restoring the shipping PIO
    # path", a truth from the v147 era baked into the block -- so the ROM measured DMA at boot and
    # then ran the ENTIRE session as pure PIO at latency 16. Every check above passed, because each
    # one inspects the block under test, not the SET of blocks in the binary. The census caught it
    # (usePio=1, 134 boot DMA reads, 0% production DMA) at the cost of a boot.
    # The fix is structural: in --shipping mode, take each measurement region's LONGEST source
    # literal (the same too-specific-to-collide proxy as check 7) and require it ABSENT from the
    # PEF. A directory name is not a build config; the binary is.
    if shipping:
        MEASURE_FLAGS = ["SIL_SELFTEST", "SIL_DMA_MEASURE", "SIL_DMA_SWEEP", "SIL_HIGH_LBA",
                         "SIL_DMA_RELY", "SIL_DMA_BISECT", "SIL_DMA_MAPTEST", "SIL_DMA_TUNE",
                         "SIL_DMA_SHIP", "SIL_DMA_PRD32", "SIL_DMA_CURVE", "SIL_DMA_THRU", "SIL_DMA_L2R", "SIL_DMA_STREAM", "SIL_DMA_CONF", "SIL_DMA_POLL"]
        compiled_in = []
        for flg in MEASURE_FLAGS:
            # A measurement ROM legitimately carries ITS OWN block -- the one named with --block --
            # and no others. "--shipping --block X" therefore means: the shipping config plus exactly
            # the X experiment. Without --block, no measurement block may be present at all.
            if "--block" in sys.argv and flg == block_name:
                continue
            region = enabled_block(src, flg)
            if not region:
                continue
            rl = set()
            for m in re.finditer(r'(?:D1S|PApp)\(\s*(?:L\s*,\s*)?"((?:[^"\\]|\\.){12,})"', region):
                s = m.group(1)
                if "%" not in s and "\\" not in s:
                    rl.add(s)
            if not rl:
                msgs.append(("warn", "%s region has no long literals to test -- cannot prove it "
                                     "absent from the PEF" % flg))
                continue
            # ⚠ the probe literal must be UNIQUE to this region. v157's first guard run flagged
            # SIL_DMA_PRD32 as compiled-in because its longest literal -- the config-restore line --
            # was shared verbatim with the SIL_DMA_CURVE block that WAS compiled in. A literal that
            # also appears elsewhere in the source proves nothing about this region.
            # ⚠ v160: remove each region INDIVIDUALLY. enabled_block concatenates multi-region flags
            # with "\n", and replacing the concatenation removes NOTHING -- so every literal looked
            # shared, the flag was skipped with a warn, and the "all regions absent" summary silently
            # overcounted. A skipped test must never read as a pass.
            outside = src
            pos2 = 0
            while True:
                s2 = outside.find("#if " + flg + "\n", pos2)
                if s2 < 0:
                    break
                e2 = outside.find("#endif /* " + flg + " */", s2)
                if e2 < 0:
                    e2 = outside.find("#endif", s2)
                    if e2 < 0:
                        e2 = len(outside)
                outside = outside[:s2] + outside[e2:]
                pos2 = s2 + 1
            unique = [s for s in rl if s not in outside]
            if not unique:
                msgs.append(("warn", "%s region has no literal unique to it -- cannot prove it "
                                     "absent from the PEF (give its log lines distinct text)" % flg))
                continue
            if max(unique, key=len) in raw:
                compiled_in.append(flg)
        if compiled_in:
            fail(msgs, "SHIPPING PEF CARRIES MEASUREMENT BLOCK(S): %s. A measurement block's exit "
                       "path restores ITS idea of the shipping config (v147-era = pure PIO, latency "
                       "16), so a shipping ROM that carries one runs the whole session in the wrong "
                       "mode after boot. Rebuild from a directory whose CMakeCache has every SIL_* "
                       "measurement flag at 0 (build/ or build-rel/)." % ", ".join(compiled_in))
        else:
            ok(msgs, "no measurement block is compiled into this PEF (all %d regions' longest "
                     "literals absent) -- the binary, not the build-dir name, says it is a "
                     "release build" % len(MEASURE_FLAGS))

    return report(msgs)

def report(msgs):
    bad = 0
    for kind, m in msgs:
        if kind == "FAIL":
            bad += 1
            print("  FAIL  %s" % m)
        elif kind == "warn":
            print("  warn  %s" % m)
        else:
            print("  ok    %s" % m)
    print()
    if bad:
        print("RESULT: %d CHECK(S) FAILED -- DO NOT STAGE THIS BUILD" % bad)
        return 1
    print("RESULT: all checks passed -- safe to stage")
    return 0

if __name__ == "__main__":
    sys.exit(main())
