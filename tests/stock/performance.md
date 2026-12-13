# Sieffs read and write performance

The optimized driver read fewer bytes than stock in all 38 whole-file reads and programmed
fewer bytes in all 76 creates and replacements. The biggest additional wear savings came
from repeated writes of identical data, measured separately on a small simulated volume.

See [Sieffs on limited hardware](embedded.md) for ARM memory use, host timings and FW89 emulator results.

## Stock firmware comparison

Each row sums 19 file sizes from 1 byte to 16 KiB. The read rows count bytes read.
The other rows count bytes programmed, including metadata and padding.
The stock firmware ran in pmb887x-emu on EL71 v41 and S75 v40. Both driver columns use
copies of the same seeded FFS_0 images. Before means the local working tree on top of
ce23537, including the pending reader, mount and GC fixes present before optimization.

| Phone | Operation | Stock | Before | After | Reduction vs stock |
|---|---|---:|---:|---:|---:|
| EL71 | Read | 50,493 | 57,541 | 46,791 | 7.3% |
| EL71 | Create | 52,488 | 45,364 | 45,364 | 13.6% |
| EL71 | Replace | 49,772 | 44,628 | 44,376 | 10.8% |
| S75 | Read | 50,717 | 49,653 | 46,791 | 7.7% |
| S75 | Create | 46,342 | 43,060 | 43,060 | 7.1% |
| S75 | Replace | 45,056 | 42,084 | 41,928 | 6.9% |

Two cases explain much of the change.

- Reading a 300-byte file on EL71 now takes 662 bytes, down from 1,364. Stock read 862.
  Lookup keeps the header it already checked. Reads skip the erased halves of ELKA slots.
- Replacing exactly 2,048 bytes now programs 2,080 bytes on both phones. Previously the
  driver checked the size before the completing write had updated it and truncated the
  file first. This cost 2,332 bytes on EL71 and 2,236 on S75. Stock used 2,290 and 2,182.

All data matched. No measured stock comparison erased a block. These short tests measure
traffic, and the measurement points differ. Stock includes ARM data loads during OBEX
handling. Sieffs counts requests to its flash callbacks. Serial timing cannot measure
filesystem throughput. See [per-file results](io.csv) and [the procedure](README.md#read-and-write-benchmarks).

## First round of host measurements

Run `make bench` at the repository root. [Host results](host.csv) give the median process
CPU time per iteration over 11 alternating runs of each version at `-O2`. Program calls,
programmed bytes and erases are totals per workload. Counters agreed across repetitions.
Use the same host and compiler for comparisons. Other jobs were running, so small timing
differences may be noise.

Each workload starts with eight erase blocks, 2,048-byte pieces and a target following 96
files in one directory. Open and close are timed. Formatting, seeding and a final remount
and verification are outside the timing. RAM callbacks use memory copies with no flash
delay. This estimates driver CPU cost and cannot establish speed on phone hardware.

| Workload per iteration | Iterations | EL71 µs before → after | S75 µs before → after |
|---|---:|---:|---:|
| Read 300 bytes | 10,000 | 4.66 → 2.64 | 2.12 → 1.79 |
| Read 64 KiB in one call | 1,000 | 11.46 → 7.58 | 7.65 → 6.71 |
| Read 64 KiB in 32-byte calls | 100 | 89.28 → 77.15 | 91.48 → 76.58 |
| 64 scattered 64-byte reads and comparisons | 500 | 40.47 → 30.65 | 27.89 → 25.73 |
| Replace 2 KiB in one call | 2,000 | 9.72 → 4.15 | 7.15 → 3.26 |
| Replace 2 KiB in 32-byte calls | 2,000 | 25.80 → 5.72 | 18.76 → 4.55 |
| Replace 300 bytes with identical data | 2,000 | 7.19 → 3.45 | 4.29 → 2.35 |
| Overwrite 16 KiB in 2 KiB calls | 300 | 41.41 → 12.23 | 36.02 → 9.30 |
| Patch 16 bytes in 16 KiB | 2,000 | 7.29 → 4.02 | 4.82 → 2.95 |
| Repeat unchanged 16-byte patches | 2,000 | 7.34 → 3.06 | 4.96 → 2.18 |

For 2,000 full-piece replacements, erases fell from 11 to 9 on EL71 and 27 to 25
on S75. Identical patches dropped from 10 and 26 erases respectively to zero. Changing
every piece of a 16 KiB file still takes the same number of programs and erases.

Three tradeoffs matter for interpreting these results.

- ELKA reads fewer bytes but issues more small callbacks. In the 300-byte host test the
  count rose from 46 to 121 per open/read/close. Ports with expensive callbacks need
  on-device timing.
- Comparing a whole replacement costs a read of up to 16 bytes and the remainder if that
  prefix matches. Only an exact match can skip programming. The unchanged tests use a
  fixed clock. Changing the timestamp can still write a header. Multi-piece truncation
  retains its existing power-loss behavior.
- The caller-owned file handle adds an eight-byte union for the next link or the free
  directory slot. Rebuild users of the library with the updated header.


## Further reductions in repeated lookups and rewrites

Run `make bench` for the current results or `make bench-csv` for host counters.
The [second round](followup.csv) compares the first optimized driver with the additional
changes below. Each time is the median of nine interleaved runs with the same harness
and compiler settings on a shared host. The stock totals above stayed the same.
The stock replay remounts for every file. The host tests reuse the mount across iterations.

| Workload | EL71 µs before → after | S75 µs before → after |
|---|---:|---:|
| Read 300 bytes | 2.96 → 0.95 | 2.04 → 0.79 |
| Replace 2 KiB | 4.46 → 2.00 | 3.36 → 1.84 |
| Rewrite 16 KiB unchanged | 19.26 → 2.63 | 14.15 → 2.39 |
| Patch 16 bytes | 4.39 → 2.00 | 3.04 → 1.82 |
| Patch 16 bytes unchanged | 3.24 → 1.22 | 2.36 → 1.06 |

Four recent directory lookups are kept per volume. A hit still checks the current
parent and full name. Reopening and reading 300 bytes took about 30 flash calls
instead of 121 on EL71 and 8 instead of 24 on S75. Rebuild callers because the
volume and file structures changed. Short sequential reads on S75 took about 2%
longer in this sample.

Unchanged 16-byte patches needed about 245 bytes of reads instead of 3,681 on
both layouts. A full 16 KiB truncating rewrite in one call now checks the old
chain before deleting it. With identical data and a fixed clock, 300 rewrites went
from 14 erases on EL71 and 32 on S75 to zero, with no programming. This costs
about 16.8 kB of reads per iteration. A late difference can cost a full comparison
followed by the normal rewrite.
