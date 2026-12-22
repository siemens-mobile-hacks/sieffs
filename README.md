# sieffs

A file system driver for Siemens FFS on SGOLD and SGOLD2 phones, written
from what the stock firmware does, to replace littlefs where the phone's own file system is
wanted.

**Extended names are for private volumes only.** A volume with names longer
than 126 UTF-16 units can stop Siemens firmware from booting. Keep such a
volume away from stock firmware. See [build limits](doc/build-limits.md)
for the optional Symbian profile and ABI requirements.

- [SGOLD](doc/sgold.md) supports S66 and related models. Reads are the default.
  Enable experimental writes explicitly on disposable copies or private volumes.
  A writable mount repairs what a cut of power left there too. The details
  below are those of ELKA (EL71) and SGOLD2 (S75).
- One C library, no operating system dependencies: `src/`, the API in `include/sieffs.h`.
  C17, MIT.
- With the default limits the driver uses the stock layout and write order
  (`doc/stock-ffs.md`), so that the stock firmware and the other implementations read what it
  wrote, and it reads what they wrote. Where it differs: `doc/differences.md`.
- The caller gives the flash (read, program, erase over `nblocks` blocks) and all memory; the
  driver allocates nothing and keeps no state outside the structures it is given.
- Power loss protection applies to individual record replacements. A new record becomes
  valid only when complete. Each piece of a file commits independently, so an interrupted
  overwrite can leave new pieces alongside old ones. The size and chain commit separately.
  Shrinking commits the shorter header before reclaiming the old tail. An interrupted
  rewrite with `O_TRUNC` can leave the old file, an empty file or committed new data.
  On mount, the driver selects the same records as the stock firmware. It uses the tree
  to repair interrupted renames, half-cleared entries and unreachable records
  when the evidence is consistent (`doc/differences.md`). ELKA and SGOLD2 use
  stock journal operation 4 for file and directory moves and recover validated
  moves before ordinary writes resume, as SGOLD does its own operation 0x0b. An unresolved stock operation
  makes the volume read-only to preserve the state needed for stock replay.
  Check `vol.readonly` even when mount succeeds. A clean mount or a mount with
  `cfg.readonly` writes nothing.

## Build

    make                  lib/libsieffs.a
    make test-all         all host, private-image and stock emulator suites
    make -j test-power    a cut of power at every flash operation, and nearly full volumes
    make test-host        all regular host suites, including limits and black-box tests
    make test-phones      simulated NOR using 26 firmware profiles and all 78 drives
    make test-images      real filesystem checks on private copies of those 78 drives
    make test-stock       stock emulator checks for all four ready-screen fixtures
    make test-limits      UTF-16, long paths, relocation and cross-build refusal
    make test-journal     stock operation recovery checks on simulated NOR
    make test-found       states found in backups of phones, with power cuts
    make test             the host tests (tests/, with the NOR simulator tests/nor_sim.c), ASan/UBSan
    make bench            readable tables of CPU time, flash traffic and erases for each layout
    make bench-csv        raw benchmark results, with CPU ns per run and total flash counters
    make bench-phone      the same workloads with FW89 volume sizes and index capacities
    make bench-phone-csv  raw results for the FW89 volume sizes
    make bench-arm        ARM926EJ-S object, RAM and stack sizes (arm-none-eabi GCC and binutils)
    make img              build/sieffsimg, the driver on an image of a volume (tools/sieffsimg.c)
    make build/sgold-pack build a fresh SGOLD test volume from a host directory (doc/sgold.md)

The [phone matrix](tests/stock/README.md) lists supported firmware versions,
private input requirements and how to resume long emulator runs. For a checkout
without phone dumps use `make test-host`. Missing private inputs fail `test-all`.

See [the FW89 speed results](tests/stock/speed.md) for timings, flash counts and RAM costs.

`make bench` and `make bench-phone` also compare flash traffic with recorded EL71 and S75 firmware runs.
With `EL71v41lg91.bin` or `S75v40lg1.bin` in `../fullflashes` (override with
`SIEFFS_STOCK_FULLFLASHES`), it replays the operations on RAM copies using the current
driver. For each missing dump it labels and uses the saved Sieffs results from
[`io.csv`](tests/stock/io.csv). Negative percentages mean fewer bytes than stock.
CPU times are host measurements. See [the benchmark procedure](tests/stock/README.md#read-and-write-benchmarks)
to measure stock firmware again.

`make bench-arm` uses ARM state and `-Os`. Override the tool prefix with `CROSS_COMPILE`.
Stack numbers are per function and exclude callees and interrupt handlers. See the
[embedded results](tests/stock/embedded.md) for FW89 measurements and allocation changes.

## Use

```c
#include "sieffs.h"

sieffs_flash_t flash = { my_ctx, my_read, my_program, my_erase, base, block_size, nblocks,
                         my_blank };       /* optional, NULL: the chip's blank check, 1 when it
                                              finds a block completely erased (no erase before
                                              its format then) */
sieffs_config_t cfg = { 0 };
sieffs_volume_t vol = {0};

cfg.layout      = SIEFFS_LAYOUT_ELKA;      /* or SIEFFS_LAYOUT_SGOLD2, SIEFFS_LAYOUT_SGOLD (read-only by default) */
cfg.name        = "FFS_0";                 /* the name in the blocks' headers */
cfg.chunk_size  = 2048;                    /* the largest piece size the piece buffers take: 2048 for
                                              FFS_0 and FFS_1, 4096 for FFS_2; a volume of larger
                                              pieces is SIEFFS_ERR_OVERFLOW */
cfg.index.keys  = keys;                    /* two arrays of n uint32_t, n a power of two: */
cfg.index.vals  = vals;                    /*   the record index, for 3n/4 records at most */
cfg.index.n     = n;
cfg.blocks      = blocks;                  /* nblocks sieffs_block_t */
cfg.scratch     = scratch;                 /* sieffs_scratch_size() bytes */
cfg.scratch_size = sizeof(scratch);

sieffs_mount(&vol, &flash, &cfg);          /* a volume that was never formatted mounts
                                               empty and read only: sieffs_format() it then */
sieffs_set_clock(&vol, sieffs_fat_time(year, month, day, hour, min, sec));
sieffs_mkdir(&vol, "/dir");
sieffs_file_t f;
uint8_t piece[sieffs_piece_size(cfg.chunk_size)];  /* one piece per writer */
sieffs_open(&vol, "/dir/file", SIEFFS_O_WRONLY | SIEFFS_O_CREAT, piece, &f);
sieffs_write(&f, data, sizeof(data));
sieffs_close(&f);
```

Zero-initialize the volume before its first mount and preserve it across mounts. A new mount
attempt invalidates all handles and discards buffered writes even if validation fails. Call
`sieffs_unmount` first to flush pending writes.

The API: `mount`, `unmount`, `format`, `formatted`; files `open`, `close`, `flush`, `read`, `write`,
`seek`, `truncate`; names `unlink`, `mkdir`, `rmdir`, `rename`, `stat`, `set_time`, `set_attr`;
directories `opendir`, `readdir`, `closedir`; `statvfs`, `obex_space` (stock firmware figures), `gc`.
Paths are UTF-8 with `/` as the separator and are stored as the firmware stores them, in UTF-16. `sieffs_write(file, NULL, n)`
writes `n` zero bytes. What is written is on the flash in whole pieces: a piece the writes
leave short of its end, and the file's header, go to the flash when the piece is complete, the
file is truncated, flushed or closed (`doc/differences.md`, W3). A new file is written at its first
flush, truncate or close, data, header, entry: until then no path finds it. A file has one handle open for writing
at a time, and 25 files at most are open for writing (`SIEFFS_ERR_BUSY`); a handle open for
writing needs its piece buffer, and is not moved until it is closed. A write past a file's end
fills what lies between with zeros. The driver is not reentrant: one caller at a time per volume is the
caller's to see to.

A full volume can always delete: every write leaves room for the directory record an `unlink`
or `rmdir` writes, outside the empty block kept for reclaims, and is refused
(`SIEFFS_ERR_NOSPC`) a little earlier than the bytes alone would say when it cannot
(`doc/differences.md`, "A full volume can always delete").

A flash port programs as its chip takes it. On the EL71 that is words at even addresses, and the
regions of 1 KiB of the index area are in the chip's control mode, which the driver's layout
keeps to (`tests/nor_sim.c` enforces both rules; `tools/trace-ops.py TRACE LO HI rules` replays
them over an emulator's flash trace).

## Checking against the other implementations

    sieffsimg IMAGE OFFSET BLOCK_SIZE NBLOCKS ELKA|SGOLD2|SGOLD NAME CHUNK COMMAND

mounts the volume at `OFFSET` of `IMAGE` (blocks one behind the other; a file named by
`SIEFFSIMG_MAP` gives the image offset of each block otherwise) and runs one command: `ls`,
`tree`, `hash` (each file's size and an FNV-1a of its bytes), `get`, `put`, `mkdir`, `rm`, `mv`,
`stat`, `info`, `format [tree DIR]`, `gc`. `SIEFFSIMG_RO` keeps the image as it is. `CHUNK` is
`cfg.chunk_size`: 4096 mounts any volume, and is what `format` of a never formatted one writes.

What was checked this way, against node-sie-ffs over flash dumps (the host tests: 4965 checks,
255 power cuts on each layout):

- EL71, three volumes: the same number of records, the same trees (320, 94 and 278 entries),
  and 544 of 544 files with the same bytes.
- S75, three volumes: the same number of records, 708 of 709 files with the same bytes. The one
  that differs is a file the stock firmware named with a NUL unit inside its name
  (`differences.md`).
- Both ways: a volume the driver formats and fills from a directory tree, and one it writes
  into, renames in and deletes from, read back by node-sie-ffs with identical files.

## The stock firmware

[Read and write benchmarks](tests/stock/performance.md) compare flash traffic on the EL71 and S75.

The stock EL71 and S75 firmware, run in the emulator over volumes the driver wrote, keeps what
the driver wrote: files added to the phone's own volumes, and a volume the driver formatted. The
driver can be the phone's file system with the stock one beside it (`doc/differences.md`,
"Checked against the stock firmware").

## Documents

- `doc/stock-ffs.md`: the facts of the stock file system, with where each came from.
- `doc/differences.md`: where the driver's behaviour is not the firmware's, and why.
