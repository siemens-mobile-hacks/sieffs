# Sieffs speed on FW89 volumes

This study compares Sieffs `dcbd2f1` with driver `934a4f0`. The earlier
[embedded study](embedded.md) covers the preceding changes.

## Host measurements

`make bench-phone` runs the same operations as `make bench` with 157 erase
blocks and 32,768 index slots on EL71, and 317 blocks and 65,536 slots on S75.
`make bench` keeps its eight-block volume so the short write tests also exercise
reclamation. Add `-csv` to either target to get the raw results.

Each cell below shows median host CPU time per iteration in microseconds,
before → after. The [full results](speed.csv) include all 34 cases and total
flash counters. Both revisions used the same benchmark source, `cc -O2` and
11 alternating runs on one shared host. Timings can vary with host load.
Flash callbacks use RAM copies. The timings exclude device latency.

| Operation | EL71 µs | S75 µs |
|---|---:|---:|
| Read 300 bytes | 0.71 → 0.47 | 0.60 → 0.30 |
| Read 64 KiB at once | 4.41 → 2.62 | 4.49 → 2.67 |
| Read 64 KiB in 32-byte calls | 54.54 → 35.97 | 58.58 → 37.59 |
| Read 64 random 64-byte ranges | 21.12 → 3.84 | 19.86 → 3.79 |
| Replace 2 KiB | 1.73 → 1.03 | 2.14 → 1.03 |
| Overwrite 16 KiB in 2 KiB calls | 8.34 → 5.27 | 11.99 → 5.41 |
| Rename and rename back | 11.02 → 6.44 | 8.30 → 3.73 |
| List 97 files | 15.50 → 7.66 | 12.81 → 5.58 |
| Remount with 97 files | 118.75 → 51.45 | 201.47 → 74.52 |

All 34 cases used fewer flash reads. The random workload went from 1,011 to
73 calls per iteration on EL71 and from 1,007 to 69 on S75. Program calls,
programmed bytes and erases matched exactly in every case. These runs measure
traffic per operation. A higher sustained update rate can still increase wear
per hour.

To repeat the comparison from the repository root, use the same harness for
both drivers. The following writes one CSV per run in a temporary directory.

```sh
set -eu
out=$(mktemp -d)
echo "$out"
git show 934a4f0:tests/bench.c > "$out/bench.c"
for rev in dcbd2f1 934a4f0; do
    mkdir "$out/$rev"
    git archive "$rev" include src | tar -x -C "$out/$rev"
    cc -std=c17 -O2 -I"$out/$rev/include" -I"$out/$rev/src" \
       "$out/$rev"/src/*.c "$out/bench.c" -o "$out/$rev/bench"
done
for run in $(seq 1 11); do
    for rev in dcbd2f1 934a4f0; do
        "$out/$rev/bench" --phone > "$out/$rev/$run.csv"
    done
done
```

## Where the work went

- Placement remembers the fullest suitable block and the largest smaller gap.
  It reuses that choice while the record fits and the spare remains sufficient.
  In the simulator's mixed-size create test, average block and index visits fell
  from 370 to 29 on EL71 and from 1,107 to 95 on S75.
- The volume caches 256 record locations. Replacement, movement and removal
  evict the affected slot. The cache stores no file payload.
- Readers share 512 checkpoints for one file. The distance between checkpoints
  grows with file size. A different file or a volume change starts a new walk.
  During mount the same memory holds occupied slots for small indexes. Deletion
  invalidates that list because it can shift keys.
- Directory handles read 32 entries at once and refresh on mutation. They
  track cycles across calls. Directory lookup checks hashes and reusable
  slots in the same pass.
- ASCII case folding skips the Unicode table search. The name hash uses a
  widening multiply and a remainder correction on ARM926. Tests compare
  every UTF-16 code unit with the firmware table.

## ARM memory cost

Rebuild callers against the updated header. The flash format is unchanged.
With GCC 14.2.1 in ARM state at `-Os`, `make bench-arm` reports the following
sizes in bytes. The volume and directory handle grow by 6,684 and 268 bytes
respectively. Ports allocating these structures on the stack should check
their task budgets.

| Item | Before | After |
|---|---:|---:|
| Volume | 368 | 7,052 |
| Directory handle | 28 | 296 |
| File handle | 388 | 388 |
| Scratch | 8,192 | 8,192 |
| Object text before linking | 37,828 | 39,282 |
