# Tests on real volumes and with the stock firmware

These tests need private fullflashes: checks of the driver on the volumes of 26 firmware images, and
suites that boot the stock firmware in the emulator over what the driver wrote. The tests that need
neither are in [testing.md](../../doc/testing.md).

`make test-all` runs the host tests, private-image checks and stock emulator
suites. Each independent target runs even if another target fails. A missing
input, an unavailable emulator or a failed comparison makes the run fail.
Benchmarks and the optional extended soak remain separate.

## Phone profiles

[profiles.json](profiles.json) lists 26 firmware variants across 21 models.
Each row contains the fixture filename, platform and three volume descriptions.
Each volume gives its name, physical block size, count, piece size and pairs
of raw byte offset and consecutive block count in firmware scan order. The
maps were read from the stock partition tables and configuration records
using the independent node-sie-ffs reader. No stock data is distributed.

| Layout | Models and versions |
| --- | --- |
| SGOLD | C65 v56, C72 v22, C75 v24, CF75 v23, CX65 v50, CX70 v56 (two images), CX75 v13 and v25, M65 v58, M75 v25, ME75 v22, S65 v58, S66 v34, SK65 v50, SL65 v49 TIM and v53 |
| SGOLD2 | S75 v40 and v52, SL75 v52 |
| ELKA | C81 v51, E71 v45, EL71 v41 and v45, M81 v51, S68 v52 |

`make test-phones` runs host and black-box cases on simulated volumes of all 78 geometries, without
private images ([phone matrix](../../doc/testing.md#phone-matrix)).

## Stock volumes without an emulator

`make test-images` looks for every filename under `SIEFFS_STOCK_FULLFLASHES`
(default `../fullflashes`) or its `clean-fullflashes` subdirectory. Use
`make test-images PHONES="s66 s68"` to select models. The tests read the
originals through their physical block maps and compare every file hash
with a temporary logical copy. Only the temporary copy receives edits.
Each writable drive gets create, overwrite, read, stat, rename and delete
checks for empty, boundary and multipart files, including accented and
Cyrillic names. The tests verify same-folder and cross-folder file moves,
then rename populated folders and check that child file IDs remain stable.
The original tree and input SHA-256 must still match.

CX75 v13 Data has 71 usable blocks and fails the mount integrity check.
The test expects a read-only volume, and no edits, for this exact input. The three
[embedded NUL names](../../doc/differences.md#directories-names-and-paths) are tracked by digest and
path. Every other rejected volume and file read failure fails the suite.

## Emulator checks with real stock firmware

Four phones have the ready screen, serial and firmware-file fixtures used
by node-sie-ffs. They are EL71 v41, S75 v40, CX70 v56 and SL65 v49 TIM.
Only these four can currently run the OBEX suites. Install node-sie-ffs
and its dependencies and build pmb887x-emu. Use the fullflashes named by
`tests/e2e/phones.ts` at the top of the fixture directory.

```sh
export NODE_SIE_FFS=/path/to/node-sie-ffs
export SIEFFS_STOCK_FULLFLASHES=/path/to/fullflashes
export SIE_FFS_E2E_EMU=/path/to/pmb887x-emu
make test-stock
make test-stock STOCK_PHONE=cx70 STOCK_SUITE=roundtrip
python3 tests/stock/matrix.py --status build/stock-EXAMPLE
make test-stock STOCK_RESUME=build/stock-EXAMPLE
```

Each run prints a unique results directory with one log and status file
per model and suite. Keep logs private. A resumed run skips passed suites
and appends logs for the others. Stop the old run before resuming and use
a fresh results directory after source or fixture changes. The status
command returns success only after all scheduled suites pass. The runner
divides `SIEFFS_STOCK_JOBS` (default 16) among simultaneous suites. Reserve
tens of GiB of temporary space and allow several hours for all power cuts.

Each run copies its image tools into the results directory before launching
workers. Set `SIEFFS_STOCK_TOOL` to select a prebuilt `sieffsimg` with the
matching `sieffsimg-cuts` alongside it for SGOLD. Failed suites retain their
private working trees. For driver cuts, `driver-OP-N/as-cut.bin` holds the
raw interruption. In a failed boot comparison, `before-boot.bin` holds the
input to the emulator and the stock-named file records the result. The
`-phone` directory tests stock first. The other tests another driver edit
before boot. Successful suites remove their scratch directories.

To repeat particular flash operation numbers, use a fresh filtered run.
Operation counts depend on the image and driver revision. A filtered run
cannot be resumed as a full run.

```sh
SIEFFS_STOCK_CUTS=rm:1,mv:6,mvdir:7,folder:1 make test-stock STOCK_PHONE=el71 STOCK_SUITE=driver-cuts
```

Set `SIEFFS_STOCK_EMU_SL65` or the corresponding uppercase model suffix to override the executable
per phone. The SGOLD tests wait for the phone to serve a known file over OBEX, not for a ready
screen, because the screen varies with the wallpaper, the network status and the panel emulation
(the SL65's comes out at 130x130 instead of 132x132). EL71 and S75 also compare their ready screens.
The runner never modifies the emulator.

For EL71 and S75, host load can trigger stock radio panics before the
first OBEX request. To run those models with the same fixed guest clock
as the benchmark, set `SIEFFS_FIXED_CLOCK=1` and `PMB_EMU` to the checkout
containing `build/pmb887x-emu` and `build/qemu-install/bin/qemu-system-arm`.
This takes precedence over the emulator path for these two models.
The runner uses a private launcher copy and passes `shift=3,sleep=off`
to QEMU. Ready screens and file comparisons stay enabled.

- `driver-cuts`: from a directory `/t` the driver wrote, a new file, a replace, a delete, a
  rename, a move to another directory, a populated folder move and a reclaim,
  each cut after a few of its flash operations
  (`sieffsimg` with `SIEFFSIMG_CUT`). Each cut image is booted twice: as it is, when the phone
  must list and read what the driver reads of it read only, and the driver then what the phone
  left; and after the driver's mount and one more file, when the phone must read what the driver
  reads. SGOLD uses a test-only cut injector that emits a new file.
  The public CLI still refuses to combine SGOLD output and cut injection.
  The driver must read and repair every cut on SGOLD as on the other layouts.
  For deletes and moves it also requires a complete old or new file tree.
  The move to `/c` checks the root listing and reads the destination as a
  file. A listed file that fails OBEX GET always fails the comparison.
- `phone-cuts`: the phone pushes, replaces, deletes and renames over OBEX, and the emulator is
  stopped part way: QEMU on `SIGTERM` stops the CPU and completes the flash writes it was given,
  so the fullflash is what a cut of power leaves. The driver's view of it, read only, must be what
  the phone then lists and reads, and the driver's view after the phone's boot the same.
- `roundtrip` on EL71 and S75 covers a 2 MiB file and a directory of 120 files, 40 of them deleted,
  written by the driver and read by the phone; four files of 48 KiB and 40 small ones with deletes
  written by the phone and read by the driver, before and after the phone's next boot; then the
  driver's changes in the phone's directory read by the phone. A file over 64 KiB is checked by the
  size the phone lists: the emulated phones' serial link drops OBEX transfers of a MiB or two, and
  stalls after a few hundred KiB or some forty files in one session, on an untouched stock image
  too; the phone's writes go in sessions of at most 100 KiB, each operation counted as 3 KiB. On
  CX70 and SL65 it uses a two-piece file, CP1252 and UTF-8 names, a rename, stock-side replacement
  and deletion, then another driver edit and cold boot. The SGOLD transport loses large transfers.
  Its cut cases also use shorter payloads.
- `order` duplicates a record in another block. The mount must retain the
  record the table lists first and delete the other, even across disjoint
  runs (`first=32` on the S75).

Outcome of the suites on EL71 and S75: every image booted. Three cuts (a delete after its first
program, a rename after its sixth, a move after its eighth) made the phone, booted first, list a
file it could not open, in a revision of the driver that did not journal its moves and cleared
entries in place. The driver now replaces the whole directory record, and the suites fail on any
such listing.

The EL71 panics in `l1bbcsg` in about a third of its boots in the emulator, before anything is
sent to it; such a boot is tried again on the image as it was, up to four times.

Any disagreement fails the suite, including one that appears only with the
phone or only with the driver booted first. `SIEFFS_STOCK_VERBOSE=1` prints
the individual file requests.

## Read and write benchmarks

Run one profile with `tests/stock/perf.sh el71 small`. To reproduce the full comparison
from the repository root, run

```sh
export SIEFFS_FIXED_CLOCK=1
for phone in el71 s75; do
    for profile in basic small boundary; do
        tests/stock/perf.sh "$phone" "$profile" || exit 1
    done
done
```

| Profile | Payloads in bytes |
|---|---|
| basic (default) | 300, 2048, 2049, 16384 |
| small | 1, 31, 32, 33, 255, 256, 257, 512 |
| boundary | 1023, 1024, 1025, 2047, 4095, 4096, 4097 |

The fixed clock option replaces QEMU's adaptive `precise-clocks=on` with
`shift=3,sleep=off` for these runs. This avoids boot failures under host load.
Omit it to keep the launcher's normal timing.

Each invocation uses a fresh temporary directory and prints its path. The phone's directory
under it contains `perf/io.csv`, the raw flash trace, sample boundaries in `rows.json` and
copies of the fullflash. Remove the temporary directory when done. Keep the images and
trace private. The benchmark is separate from `all`.

This needs the above fullflashes and node-sie-ffs checkout, plus a Linux pmb887x-emu build
(`PMB_EMU`, default `/workspace/pmb887x-emu-master`), GLib development headers and a QEMU
with plugins enabled. Tested with launcher 1af0441 and its QEMU checkout 9cb5eac1be
(plugin API 7). Set `BENCH_QEMU` to that binary or build one locally if the emulator's
default build disables plugins. The script prefers the local build below to the installed
one. From the sieffs root, with an absolute path for PMB_EMU, run

```sh
export PMB_EMU=/workspace/pmb887x-emu-master
mkdir -p build/bench-qemu
(
    cd build/bench-qemu
    "$PMB_EMU/qemu/configure" --target-list=arm-softmmu --without-default-features \
        --enable-gettext --enable-iconv --enable-pixman --enable-tcg --enable-plugins \
        --enable-fdt --disable-docs --disable-werror --disable-install-blobs
    ninja qemu-system-arm
)
```

The two implementations start from copies of the same dump with one deterministic file per size
added to FFS_0. Stock boots normally and can reclaim blocks. The host driver remounts its copy
before each operation. Neither boot nor mount traffic enters the counters. Each side reads the
seeded files, creates an equal number of new files and replaces them with different bytes of the
same length. Every read and each write's separate readback must match byte for byte. The benchmark
counts a complete file operation including open and close. The host uses one data call per file.
Stock uses its usual OBEX request handling and buffering.

- Stock reads count ARM data load widths in the FFS_0 window, including the B0000000 alias.
  The plugin excludes instruction fetches. Counts can include status reads and background
  activity during the request and 100 ms settling interval. Stock programs and erases come
  from the emulator's FLASH trace restricted to the same volume.
- Driver counts come from `SIEFFSIMG_IO=1` on `sieffsimg get` and `put`, which prints
  bytes read, bytes programmed and blocks erased at the flash callbacks.
- Compare bytes per file, or divide by payload size for amplification. These are different
  observation points. The counters cannot establish CPU time, hardware latency or
  throughput. OBEX elapsed time is dominated by the serial link. The short workload
  does not characterize sustained writes or garbage collection.

See [measured results](performance.md).
