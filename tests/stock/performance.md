# Performance

What the driver costs in flash traffic, CPU time and memory, how each number was measured, and which
design choices rest on them. `make bench`, `make bench-phone` and `make bench-arm` print current
values; the tables below are of one run.

## Against the stock firmware

The driver read fewer bytes than the stock firmware in all 38 whole-file reads and programmed fewer
in all 76 creates and replacements. Each row sums 19 file sizes from 1 byte to 16 KiB; the read
rows count bytes read, the others bytes programmed, metadata and padding included.

| Phone | Operation | Stock | Driver | Change |
|---|---|---:|---:|---:|
| EL71 | Read | 50,493 | 46,791 | -7.3% |
| EL71 | Create | 52,488 | 45,364 | -13.6% |
| EL71 | Replace | 49,772 | 44,376 | -10.8% |
| S75 | Read | 50,717 | 46,791 | -7.7% |
| S75 | Create | 46,342 | 43,060 | -7.1% |
| S75 | Replace | 45,056 | 41,928 | -6.9% |

The stock firmware ran in pmb887x-emu on EL71 v41 and S75 v40, the driver on copies of the same
`FFS_0` images. All data matched, and neither side erased a block. The two are counted at different
points: the stock's reads are ARM data loads while it serves OBEX, the driver's are requests to its
flash callbacks. [io.csv](io.csv) has the results per file, and
[the procedure](README.md#read-and-write-benchmarks) how to measure again.

`make bench` prints this table. With `EL71v41lg91.bin` or `S75v40lg1.bin` in
`SIEFFS_STOCK_FULLFLASHES` (default `../fullflashes`) it replays the operations with the current
driver on copies in RAM; without them it shows the driver's column of `io.csv` and says so.

## Host benchmark

CPU time, flash calls and bytes per run, from `make bench`: eight erase blocks, pieces of 2,048
bytes, a target file behind 96 others in one directory. Opening and closing are timed; formatting,
seeding and the final check are not. Built with GCC at `-O2` on a shared x86-64 host, one run.

| Workload | EL71 µs | reads / bytes | programs / bytes | S75 µs | reads / bytes | programs / bytes |
|---|---:|---:|---:|---:|---:|---:|
| Read 300 bytes | 0.29 | 26 / 400 | 0 | 0.14 | 4 / 400 | 0 |
| Read 64 KiB at once | 1.77 | 39 / 65,638 | 0 | 1.58 | 35 / 65,638 | 0 |
| Read 64 KiB in 32-byte calls | 19.26 | 2,056 / 65,654 | 0 | 20.66 | 2,052 / 65,654 | 0 |
| 64 random reads of 64 bytes | 1.64 | 73 / 4,200 | 0 | 1.71 | 69 / 4,200 | 0 |
| Replace 2 KiB at once | 0.39 | 16 / 210 | 7 / 2,080 | 0.37 | 8 / 214 | 6 / 2,080 |
| Rewrite 16 KiB unchanged | 0.77 | 36 / 16,652 | 0 | 0.74 | 28 / 16,652 | 0 |
| Overwrite 16 KiB in 2 KiB calls | 1.80 | 50 / 609 | 56 / 16,641 | 1.78 | 45 / 632 | 48 / 16,643 |
| Patch 16 bytes of 16 KiB | 0.44 | 17 / 2,232 | 7 / 2,080 | 0.40 | 11 / 2,235 | 6 / 2,080 |
| Patch 16 bytes unchanged | 0.27 | 14 / 185 | 0 | 0.22 | 7 / 185 | 0 |
| Look up a missing name among 97 | 0.52 | 71 / 1,120 | 0 | 0.24 | 9 / 1,120 | 0 |
| Rename and rename back | 6.41 | 482 / 7,334 | 50 / 3,118 | 2.91 | 72 / 7,334 | 50 / 1,678 |
| List 97 files | 4.17 | 352 / 4,405 | 0 | 2.79 | 106 / 4,405 | 0 |
| Remount with 97 files | 15.66 | 631 / 8,814 | 0 | 18.99 | 346 / 8,814 | 0 |

`make bench-phone` runs the same workloads with FW89's volumes (157 blocks and 32,768 index slots
for the EL71, 317 and 65,536 for the S75). The `-csv` targets give raw counters for all 17
workloads.

The callbacks copy memory with no flash delay, so this measures the driver's own CPU cost and cannot
establish speed on a phone. ELKA reads issue many small calls, to skip the erased half of every
slot: a port with expensive callbacks needs timing on the device.

## What the design rests on

- **Unchanged data is not programmed.** A replacement costs a read of up to 16 bytes, and the rest
  only when they match. Rewriting 16 KiB with the same bytes and a fixed clock programs nothing and
  reads the file once; a late difference costs the full comparison and then the rewrite. A changed
  timestamp still writes a header.
- **Placement remembers** the fullest suitable block and the largest smaller gap while the record
  fits and the spare stays sufficient. Without that every record visits every block, 222 on the S75.
- **The volume caches** 256 record locations, four recent directory lookups (each checked against
  the header it names), and 512 checkpoints along one file's chain, which make seeks in a large file
  cheap. No file data is cached. During a mount the checkpoints' memory lists the occupied slots of
  a small index.
- **Directory handles read 32 entries at once**, and again when the volume changes.
- **ASCII names skip the Unicode table** when folded, and the hash uses a widening multiply instead
  of a division on the ARM926.

The `perf` group of `tests/test_sieffs.c` fails when flash reads or driver work per operation exceed
fixed limits on volumes of the phones' size ([testing.md](../../doc/testing.md)).

## Memory and code on ARM

`make bench-arm`, GCC 14.2.1, ARM926EJ-S, ARM state, `-Os`, default limits. Sizes in bytes; those
with 256-unit names are in [build-limits.md](../../doc/build-limits.md#memory).

| Item | Size |
|---|---:|
| Object text, constants included, before linking (all three layouts) | 65,648 |
| Volume | 7,080 |
| Scratch per volume | 8,192 |
| Per erase block | 24 |
| Per index slot | 8 |
| File handle | 392 |
| Buffer per open writer | one piece |
| Directory handle | 300 |

The volume is large for a stack. The index capacity decides how many live records the driver can
hold, three quarters of its slots.

| Largest stack frames | Bytes |
|---|---:|
| `obj_replay_rename` | 1,192 |
| `sieffs_rename` | 1,144 |
| `tree` | 1,072 |
| `obj_check` | 1,024 |
| `find_moved` | 904 |
| `obj_undo_write` | 768 |
| `sieffs_mount` | 680 |

Frames are per function (`-fstack-usage`) and exclude callers, callees and interrupts. Check the
whole call chain on the target before sizing a task's stack.

## Write rate in the emulator

FW89 updating eight files on freshly formatted flash for 20 seconds of emulated time, in pmb887x-emu
with driver revision `934a4f0`, one run per phone:

| Phone | Updates/s | in 5-second windows |
|---|---:|---|
| EL71 v45 | 379.00 | 374.8, 377.6, 382.0, 381.6 |
| S75 v40 | 429.90 | 425.2, 428.6, 434.2, 431.6 |

The emulator can serve RAM faster than a phone does, so this is not a phone's rate, and the rate on
a phone was not measured.
