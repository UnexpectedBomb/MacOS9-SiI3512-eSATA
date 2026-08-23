# The fixed benchmark — run this, and only this, for every throughput claim

## Why this exists, and it is the uncomfortable part

For roughly eighty-five builds this project quoted short rates and MB/s figures at each other as if they
were comparable. **They were not.** Every run copied whatever file happened to be at hand: different
sizes, different data, different cache state, sometimes a different direction.

We even *measured* how much that matters and then failed to act on it:

| Condition | Short rate | Source |
|---|---|---|
| freshly wiped volume | **2.8%** | v170 |
| same volume after files written back | **7.0%** | v170 |
| 51 MB Finder copy | **9.5%** | v172 |
| 15.7 MB copy | **~45% of DMA chunks** | v179 |

The v170 pair is the killer: **the same driver, the same machine, the same file — 2.8% vs 7.0%, purely
because of whether the data had recently been written.** Cache-hot blocks stream out of the drive's
SLC/cache at line rate, which is exactly the fill rate that overruns our FIFO; cold TLC reads arrive
slowly enough to drain.

So the v179 number cannot be compared to the v172 number, and I should never have presented it as a
regression or a baseline. A tuning campaign that cannot compare two runs is not converging — it is
generating noise and reading it as signal.

⇒ **RULE: no throughput or short-rate figure may be compared across builds unless both runs used the
procedure below, verbatim.**

## The procedure

### Fixed inputs — never vary these

| Parameter | Value |
|---|---|
| File | ONE file, same file every time. `Unreal Tournament.img` (546,833,382 bytes) is already on the eSATA volume and is a good pick: large enough to swamp boot noise, single file so there is no directory-walk overhead, and non-compressible. |
| Direction | eSATA → internal disk (the READ path under contention, which is the case being measured). |
| Destination | The same folder on the internal boot volume, every time. |
| Cache state | **COLD.** See below — this is the parameter that was silently varying. |
| Concurrency | Nothing else running. No other copy, no QuickBench, no disk utility. |

### Establishing a COLD read, which is the whole point

1. Reboot. This clears the OS-side cache.
2. **Do not write to the eSATA volume before the measurement.** Any file written in this session is
   cache-hot on the drive and will short at 2-3x the cold rate.
3. Copy the file OFF the eSATA disk. One copy. Do not repeat it in the same boot.

If a run needs a HOT measurement instead, say so explicitly and label it HOT — a hot number and a cold
number are two different benchmarks, not two samples of one.

### The run order, which is not negotiable

```
boot  →  DFA Verify (eSATA volume)  →  ONE copy  →  DFA Verify  →  census, SAME boot
```

- **Census last, same boot.** The counters are cumulative since boot and there is no reset. A census
  from a later boot describes a different run — the v174 wasted run was exactly this.
- **Check the census's own VERNUM line** against the ROM you booted before reading a single number.
- **Delete the three logs before booting** (`SiI3512 Driver Log`, `SiI3512 Census Log`,
  `SiI3512 Activate Log`). The driver appends; a stale file reads as a fresh one.

## What to record, every time

Copy this block into the run notes and fill it in. A figure without these fields is not comparable to
anything:

```
build            : v___          census app : c___
file             : Unreal Tournament.img (546,833,382 B)
direction        : eSATA -> internal
cache state      : COLD (rebooted, nothing written to eSATA this boot)  /  HOT
wall-clock       : ___ s        => ___ MB/s
ioOps / ioBlocks : ___ / ___
dmaShorts        : ___   => ___ % of DMA chunks   (chunks = ioBlocks / maxSect)
wedgeResets      : ___
pioFallbacks     : ___
rejCount         : ___   rejReason : ___
DFA before/after : pass / pass
```

**Compute the short rate the same way every time:** `dmaShorts / (ioBlocks / maxSect)`. Quoting shorts
as a fraction of *requests* instead of *chunks* changes the number by the average chunks-per-request
(1.6 in v179) and has been a second source of incomparable figures.

## The control that makes a bad run detectable

Every run must also record the **sole-master** number, because it is the one figure that has never
moved and therefore validates the harness:

- Run QuickBench (or any read-to-memory benchmark) on the eSATA volume with nothing else active.
- Expect **36-69 MB/s and zero shorts** (v172 measured 109 MB read with exactly 0 shorts as sole
  master).
- **If that number is wrong, the run is invalid** — something about the setup changed and the
  contention figure means nothing. This is the positive control, and the Open Firmware session proved
  again how much a control is worth.

## What this does not cover

Write throughput. Writes are PIO-only at ~2.5 MB/s and `kSilDmaWriteProven` is 0, so a write benchmark
needs its own procedure *and* an LBA-stamped oracle on an expendable volume before DMA writes are ever
enabled — see [[feedback_measure_every_direction_before_enabling]], which exists because v129 corrupted
a volume by enabling a direction it had not measured.
