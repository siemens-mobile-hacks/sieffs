# sieffs

A C driver for the flash file system (FFS) of Siemens SGOLD and SGOLD2 phones. It reads what the
stock firmware wrote and writes what the stock firmware reads, so that other firmware can share a
volume with the phone's own.

- One C17 library with no operating system dependencies: `src/`, the API in
  [`include/sieffs.h`](include/sieffs.h). MIT.
- The caller gives the flash (read, program, erase over `nblocks` blocks) and all memory. The driver
  allocates nothing and keeps no state outside the structures it is given.
- Three layouts: ELKA (EL71, C81, E71, M81, S68), SGOLD2 (S75, SL75) and [SGOLD](doc/sgold.md) (S66
  and related models). SGOLD is read-only by default; its writes are experimental, for disposable
  copies and private volumes. What follows describes ELKA and SGOLD2.
- With the default limits the driver uses the stock layout and write order
  ([facts](doc/stock-ffs.md)). [Where it differs](doc/differences.md) is listed with the reasons.

**Extended names are for private volumes only.** A volume with names longer than 126 UTF-16 units
can stop Siemens firmware from booting. Keep such a volume away from the stock firmware. The build
option is described in [build limits](doc/build-limits.md).

## Power loss

- A new record becomes valid only when it is complete, and replaces the old one after that.
- **Each piece of a file commits on its own.** An interrupted overwrite can leave new pieces beside
  old ones; the size and the chain commit separately. An interrupted rewrite with `O_TRUNC` can
  leave the old file, an empty file or committed new data. A caller that needs the old or the new
  file whole writes a new file, deletes the old one and renames.
- Shrinking commits the shorter header before it deletes the old tail.
- A rename or move is journaled as the firmware's own (operation 4, on SGOLD 0x0b) and completed at
  the next writable mount.
- The mount takes the same records as the stock firmware, and repairs interrupted operations when
  the evidence is consistent. When it is not, or when an operation of the stock firmware is pending
  that the driver can't finish, the volume is read-only: **check `vol.readonly` even when the mount
  succeeds.** A clean mount, or one with `cfg.readonly`, writes nothing.

## Build

    make                  lib/libsieffs.a
    make test-host        all host tests, without private inputs
    make test             the main part of them
    make -j test-power    a cut of power at every flash operation, and nearly full volumes
    make bench            CPU time, flash traffic and erases for each layout
    make bench-phone      the same with FW89's volume sizes and index capacities
    make bench-arm        ARM926EJ-S object, RAM and stack sizes
    make img              build/sieffsimg, the driver on an image of a volume
    make build/sgold-pack builds a fresh SGOLD volume from a host directory (doc/sgold.md)
    make test-all         the host tests, then those on private images and in the emulator

The host tests need a C compiler with ASan and UBSan, and Python 3. The other test targets, what
they check and what is not covered are in [testing.md](doc/testing.md). `make test-all` fails
without the private inputs described in [tests/stock](tests/stock/README.md). `bench-csv` and
`bench-phone-csv` print raw counters. `bench-arm` uses `arm-none-eabi-` tools; `CROSS_COMPILE`
overrides the prefix. [Performance](tests/stock/performance.md) has the results.

## Use

```c
#include "sieffs.h"

sieffs_flash_t flash = { my_ctx, my_read, my_program, my_erase, base, block_size, nblocks,
                         my_blank };       /* optional, NULL: the chip's blank check, 1 when it
                                              finds a block completely erased (no erase before
                                              its format then) */
sieffs_config_t cfg = { 0 };
sieffs_volume_t vol = { 0 };

cfg.layout      = SIEFFS_LAYOUT_ELKA;      /* or SIEFFS_LAYOUT_SGOLD2, SIEFFS_LAYOUT_SGOLD */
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
cfg.id_limit    = 0xC400;                  /* on a volume the stock firmware reads: the ids its
                                              index holds (stock-ffs.md, F14) */

sieffs_mount(&vol, &flash, &cfg);          /* a volume that was never formatted mounts
                                              empty and read only: sieffs_format() it then */
sieffs_set_clock(&vol, sieffs_fat_time(year, month, day, hour, min, sec));
sieffs_mkdir(&vol, "/dir");
sieffs_file_t f;
uint8_t piece[2048];                       /* sieffs_piece_size(cfg.chunk_size), one per writer */
sieffs_open(&vol, "/dir/file", SIEFFS_O_WRONLY | SIEFFS_O_CREAT, piece, &f);
sieffs_write(&f, data, sizeof(data));
sieffs_close(&f);
```

**Mounting.** Zero-initialize the volume before its first mount and keep it across mounts. A mount
attempt invalidates all handles and discards buffered writes even if it fails; call `sieffs_unmount`
first to flush them. `cfg.scan_first` (the block the phone's table lists first), `cfg.wear_spread`
and `cfg.trust_blank` are described in the header.

**The flash callbacks** get offsets within the volume, from 0; the driver never uses `base` itself,
so the port adds it. A port programs as its chip takes it. On the EL71 that is words at even
addresses, and 1 KiB regions, which the driver's layout keeps to (`tests/nor_sim.c` enforces the
rules; `tools/trace-ops.py TRACE LO HI rules` replays them over an emulator's flash trace).

**The API**, without its `sieffs_` prefix:

| For | Functions |
| --- | --- |
| Volumes | `mount`, `unmount`, `format`, `formatted`, `set_clock`, `fat_time` |
| Files | `open`, `close`, `flush`, `read`, `write`, `seek`, `truncate`, `extent` (where a file lies on the flash, for a reader without this driver) |
| Names | `unlink`, `mkdir`, `rmdir`, `rename`, `stat`, `set_time`, `set_attr` |
| Directories | `opendir`, `readdir`, `closedir` |
| Room | `statvfs`, `obex_space` (the stock firmware's figures), `gc`, `gc_ahead` (for an idle caller) |

- Paths are UTF-8 with `/` as the separator, at most 511 bytes.
- `sieffs_write(file, NULL, n)` writes `n` zero bytes. A write past a file's end fills the gap with
  zeros.
- A piece that isn't full waits in the writer's buffer, and the header is written when the file is
  truncated, flushed or closed. A new file has no path until its first flush, truncate or close.
- A file has one writer at a time, and 25 files at most are open for writing (`SIEFFS_ERR_BUSY`). A
  writer needs its piece buffer, and its handle is not moved until it is closed.
- A full volume can always delete: a write that would take that room is refused
  (`SIEFFS_ERR_NOSPC`).
- The driver does not lock. One caller at a time per volume is the caller's to see to.

## The image tool

    sieffsimg IMAGE OFFSET BLOCK_SIZE NBLOCKS ELKA|SGOLD2|SGOLD NAME CHUNK COMMAND

mounts the volume at `OFFSET` of `IMAGE` and runs one command. `CHUNK` is `cfg.chunk_size`: 4096
mounts any volume, and is what `format` writes to one that was never formatted.

| Command | Does |
| --- | --- |
| `ls [PATH]`, `hash [PATH]` | lists the tree; `hash` gives each file's size and an FNV-1a of its bytes |
| `stat PATH`, `file-id PATH` | size, attributes and time; the header's id |
| `get PATH OUT`, `put PATH IN` | copies a file out or in |
| `mkdir PATH`, `rm PATH`, `mv FROM TO` | edits the tree |
| `tree DIR` | copies a host directory's tree into the volume |
| `format [tree DIR]`, `gc` | formats the volume, and fills it; reclaims every block with dead records |
| `info`, `obex-info` | state, repairs, capacity and free space, in the driver's or the stock's figures |

A command that writes, and the mount's repairs before it, change `IMAGE` in place, except on
[SGOLD](doc/sgold.md#edit-a-disposable-volume).

| Variable | Effect |
| --- | --- |
| `SIEFFSIMG_RO` | mounts read-only and keeps the image as it is |
| `SIEFFSIMG_MAP` | a file with the image offset of each block, in hexadecimal, for a volume in several runs |
| `SIEFFSIMG_SCAN_FIRST`, `SIEFFSIMG_ID_LIMIT` | `cfg.scan_first`, `cfg.id_limit` |
| `SIEFFSIMG_SGOLD_OUT` | the new image an SGOLD edit writes |
| `SIEFFSIMG_CUT=N` | cuts the power after N flash operations |
| `SIEFFSIMG_IO` | prints the bytes read and programmed and the blocks erased by `get` and `put` |

## What was checked

- **Against node-sie-ffs**, an independent reader, over flash dumps: the same trees and records on
  three EL71 and three S75 volumes, and the same bytes in 544 of 544 and 708 of 709 files. The one
  that differs has a NUL unit inside its name
  ([names](doc/differences.md#directories-names-and-paths)). node-sie-ffs also reads identical files
  from volumes the driver formatted, filled and edited.
- **Against the stock firmware** in the emulator: the EL71, S75, CX70 and SL65 firmware boots on
  volumes the driver wrote, reads them and writes on, also after power cuts
  ([ELKA and SGOLD2](doc/differences.md#checked-against-the-stock-firmware),
  [SGOLD](doc/sgold.md#checked-against-the-stock-firmware)).

## Documents

| Document | Holds |
| --- | --- |
| [stock-ffs.md](doc/stock-ffs.md) | the facts of the stock file system, with where each came from |
| [stock-journal.md](doc/stock-journal.md) | the stock firmware's operation journal and its replay |
| [differences.md](doc/differences.md) | where the driver's behaviour is not the firmware's, and why |
| [sgold.md](doc/sgold.md) | the SGOLD layout: reading, editing, repairs, format facts |
| [build-limits.md](doc/build-limits.md) | longer names and paths, and what they cost |
| [testing.md](doc/testing.md) | what the host tests check, and what they don't |
| [tests/stock/README.md](tests/stock/README.md) | tests on private images and with the stock firmware |
| [tests/stock/performance.md](tests/stock/performance.md) | flash traffic, CPU time, memory |
