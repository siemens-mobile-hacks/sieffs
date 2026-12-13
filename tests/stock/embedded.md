# Sieffs on limited hardware

These measurements compare the driver before this round (`9ba0061`) with `ce3394b`.
The on-flash format is unchanged. Rebuild all users with the new header. The public
structures have changed size, including the removal of the unused `first_fit` and
`pend_link_next` fields. The block erase counter now uses its on-flash width of 16 bits.

## RAM and code size

Run `make bench-arm` with the GNU Arm toolchain. These figures use GCC 14.2.1,
`-mcpu=arm926ej-s -marm -mfloat-abi=soft -Os`. Object text includes constants and
excludes link-time effects. Sizes are bytes.

| Item | Before | After |
|---|---:|---:|
| Object text | 38,248 | 37,828 |
| Volume | 368 | 368 |
| Scratch per volume | 12,352 | 8,192 |
| Per erase block | 32 | 24 |
| File handle | 392 | 388 |
| Writer buffer for 2 KiB pieces | 4,096 | 2,048 |
| Directory handle | 28 | 28 |

On FW89's flash builds, the scratch and block arrays together save **5,416 bytes**
on EL71 (157 blocks) and **6,696 bytes** on S75 (317 blocks). Each open writer
saves another 2,052 bytes including the handle. These are allocation sizes before
heap rounding. The two 32-bit index arrays still require eight bytes per slot.
Their capacity determines the number of live records the driver can index.

GCC reports these individual frame sizes with `-fstack-usage`. They exclude callers,
callees, interrupt frames and the rest of the operating system.

| Function | Before | After |
|---|---:|---:|
| sieffs_rename | 1,704 | 880 |
| obj_check | 1,352 | 1,040 |
| mark_reached | 1,192 | 624 |
| sieffs_opendir | 848 | 584 |
| sieffs_write | 448 | 160 |
| lookup | 320 | 40 |

## Host measurements

The [per-workload CSV](embedded.csv) contains the median CPU time per iteration
from 11 alternating runs of both revisions on one shared host. Both used the
same `tests/bench.c` from `ce3394b` and `cc -O2`. Read, program and erase counters
are totals and matched across repetitions. Small timing differences may be noise.

| Workload | EL71 µs before → after | S75 µs before → after |
|---|---:|---:|
| Write 16 KiB in 2 KiB calls | 3.70 → 2.70 | 3.51 → 2.63 |
| Patch 16 bytes | 0.91 → 0.71 | 0.84 → 0.67 |
| List 97 files | 9.77 → 8.78 | 7.31 → 6.77 |
| Remount with 97 files | 72.34 → 37.49 | 73.53 → 35.80 |

The 2,000 unchanged timestamp and attribute pairs used to program 480,000 bytes
on EL71 and 288,000 on S75. They now issue zero programs. Neither revision erased
a block in that workload. Other workloads kept the same program and erase counts.

The phone-sized simulator test counts block and index visits. With
`SIEFFS_PERF_PRINT=1` and the `perf` test, a 20 KiB write while filling a volume
went from 5,796 to 1,509 visits on EL71 and from 17,895 to 4,535 on S75 across
the allocator change (`cc33e1f` to `8727048`). The allocator still checks the
firmware's reclaim reserve when an empty spare cannot guarantee it.
