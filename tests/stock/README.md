# The driver against the stock firmware

`stock.mts` boots the stock EL71 or S75 firmware in pmb887x-emu on images the driver wrote, and
the driver on images the firmware wrote, and compares what each lists and reads. It is not part of
`make test`: it needs the emulator, the phones' fullflashes and node-sie-ffs's emulator helpers
(`tests/e2e/phone.ts`: boot to the idle screen, OBEX), and a run takes from minutes to hours. The
model of the firmware's mount (`tests/fw_model.c`) is what `make test` checks every volume
against; these runs check the model and the driver on the firmware itself.

```
make build/sieffsimg
cd /workspace/node-sie-ffs && npx tsx /workspace/sieffs/tests/stock/stock.mts SUITE [el71|s75]
```

`NODE_SIE_FFS` (default `/workspace/node-sie-ffs`) and `SIEFFS_STOCK_FULLFLASHES` (default
`/workspace/fullflashes`, which holds `EL71v41lg91.bin` and `S75v40lg1.bin`) say where those are;
`SIEFFS_STOCK_WORK` where the images go (a new temporary directory by default). The volume is the
phone's `FFS_0`, `/Data` over OBEX, with its `ids=` and `first=` as in FW89. Cases run in parallel,
`SIEFFS_STOCK_JOBS` emulators at most (16 by default; starts 3 s apart). Run nothing else heavy
meanwhile: the phones' clocks run at real time.

- `driver-cuts`: from a directory `/t` the driver wrote, a new file, a replace, a delete, a
  rename, a move to another directory and a reclaim, each cut after a few of its flash operations
  (`sieffsimg` with `SIEFFSIMG_CUT`). Each cut image is booted twice: as it is, when the phone
  must list and read what the driver reads of it read only, and the driver then what the phone
  left; and after the driver's mount and one more file, when the phone must read what the driver
  reads.
- `phone-cuts`: the phone pushes, replaces, deletes and renames over OBEX, and the emulator is
  stopped part way: QEMU on `SIGTERM` stops the CPU and completes the flash writes it was given,
  so the fullflash is what a cut of power leaves. The driver's view of it, read only, must be what
  the phone then lists and reads, and the driver's view after the phone's boot the same.
- `roundtrip`: a 2 MiB file and a directory of 120 files, 40 deleted, written by the driver and
  read by the phone; four files of 48 KiB and 40 small ones with deletes written by the phone
  and read by the driver, before and after the phone's next boot; then the driver's changes in
  the phone's directory read by the phone. A file over 64 KiB is checked by the size the phone
  lists: the emulated phones' serial link drops OBEX transfers of a MiB or two, and stalls after
  a few hundred KiB or some forty files in one session, on an untouched stock image too; the
  phone's writes go in sessions of at most 100 KiB, each operation counted as 3 KiB.
- `order`: a valid record copied byte for byte into a block the phone's table lists before the
  original's; the phone's mount must keep the copy and delete the original (W4), which shows the
  order of its scan (`first=32` on the S75's `FFS_0`).

The EL71 panics in `l1bbcsg` in about a third of its boots in the emulator, before anything is
sent to it; such a boot is tried again on the image as it was, up to four times.

Expected failures: a delete cut after its first program, a rename cut after its sixth and a
move cut after its eighth, with the phone booted first. The phone lists a file it cannot open,
until the driver's next mount mends it (`doc/differences.md`, "No operation journal"). With the
driver first they pass. `SIEFFS_STOCK_VERBOSE=1` prints each file the phone is asked for or
sent.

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
added to FFS_0. Stock boots normally and can reclaim blocks. The host driver remounts its
copy before each operation. Neither boot nor mount traffic enters the counters. Each side
reads the seeded files, creates an equal number of new files and replaces them with different bytes of the
same length. Every read and each write's separate readback must match byte for byte.
The benchmark counts a complete file operation including open and close. The host uses
one data call per file. Stock uses its usual OBEX request handling and buffering.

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
