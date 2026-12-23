# SGOLD volumes

The SGOLD layout is the 16-bit object format of the S66 and related phones: how to read and edit
such a volume, what the mount repairs, what was checked against the stock firmware, and where the
format's facts come from. Select `SIEFFS_LAYOUT_SGOLD` explicitly. It has its own object, name,
link and directory handling: sharing a block format with SGOLD2 does not make the two object
formats interchangeable.

**Keep mounts of a phone's own storage read-only.** Writing is experimental, for disposable copies
and private volumes. The checks against the stock firmware below ran in the emulator only.

## Read a volume

Supply one volume per mount, with blocks in the order of its firmware's
address/length table. The read callback translates logical offsets to
physical blocks. By default the mount is read-only: it refuses format, writes and
metadata changes, and the program and erase callbacks may be NULL. It needs a
readable configuration record, root header and root directory data.
Open files with `SIEFFS_O_RDONLY`. Regular stat, directory traversal, file
reads and seek use the existing public API. The reported capacity and free
space estimate the stock volume's contents, not permission to write. A
volume a cut of power left in the middle of an edit can be read too, as the
stock firmware reads it, and nothing is written.

For the host tool run `make img`. For example, given a disposable S66 image
with FFS_B at offset 260000 hex, four 128 KiB blocks and 1024-byte pieces:

```sh
build/sieffsimg copy.bin 0x260000 0x20000 4 SGOLD FFS_B 1024 info
build/sieffsimg copy.bin 0x260000 0x20000 4 SGOLD FFS_B 1024 ls
```

The read commands are `info`, `obex-info`, `ls [PATH]`, `hash [PATH]`,
`stat PATH` and `get PATH NEW_FILE`. Extraction from a read-only volume
requires an unused output name and never replaces an existing file.

For a split volume set `SIEFFSIMG_MAP` to a text file with the image offset of
each block, in hexadecimal, one per line. The first column of the partition
table is a NOR address, so subtract the device's mapped base first. Pass zero
as the image offset and the total number of blocks as the count. On the
tested S66, FFS has 25 blocks at 4E0000 and 64 at 1800000, both hex. Check
the exact table on each variant before using a map. SGOLD images open in
binary read-only mode, and the tool does not infer a platform from its name.

## Edit a disposable volume

### On the host

`sieffsimg` (`make img`) always opens an SGOLD image read-only. To edit, set `SIEFFSIMG_SGOLD_OUT`
to an unused filename: a successful edit writes a complete new image of the same size there. The
variable cannot be combined with `SIEFFSIMG_RO`, `SIEFFSIMG_CUT` or another layout. Inspection
commands do not save edits. For a four-block volume made by `sgold-pack`
([below](#create-a-fresh-test-image)):

```sh
SIEFFSIMG_SGOLD_OUT=added.bin build/sieffsimg new.bin 0 131072 4 SGOLD FFS_B 1024 put /test.txt input.txt
build/sieffsimg added.bin 0 131072 4 SGOLD FFS_B 1024 get /test.txt extracted.txt
cmp input.txt extracted.txt
SIEFFSIMG_SGOLD_OUT=moved.bin build/sieffsimg added.bin 0 131072 4 SGOLD FFS_B 1024 mv /test.txt /renamed.txt
```

For a split volume use the verified block list of that exact image (`SIEFFSIMG_MAP`, above). An
edit needs exactly one offset per block, and the blocks must be disjoint and entirely within the
image. Compare the original and edited file trees before using an output in the emulator. Do not
flash it to a phone. If the input was left in the middle of an edit, the output also holds the
mount's repairs.

### In the C API

Zero-initialize the configuration, set `cfg.sgold_write = 1`, leave `cfg.readonly = 0`, and supply
both program and erase callbacks. The callbacks must take writes during `sieffs_mount` already.
Check `vol.readonly` on return. The driver walks the root tree, checking ownership, links, piece
lengths, stored name hashes, duplicate names and missing or unreachable records. A four-byte slot
in the 80-byte journal is treated as completed only with a cleared state byte, and what follows the
last slot used must be erased. These checks detect structural problems. They cannot detect all
changes to file contents.

### After a cut of power

A volume with nothing to repair is mounted without a write. When a writable
mount finds what one interrupted operation leaves, it repairs it:

| Found | Repair |
| --- | --- |
| an entry of the FIT whose write was cut, or two valid records of one id | as on the other layouts (W2, W4), and as the stock firmware does |
| one block whose header is erased or cleared, from a cut erase or format | formatted |
| a block being reclaimed | the reclaim is finished |
| records nothing leads to, of one new or deleted file or empty directory | deleted |
| whole parts nothing leads to, the first naming the last whole piece of a file as the one before it | linked to it again |
| two or more whole files or empty directories no directory lists | kept as they are, and the volume is writable |
| a link in a header or a part not all of whose bits were programmed | written whole, if exactly one part leads back to it |
| an active move without its entry | the entry of the current header is installed, and the slot closed |
| a write of the stock's (`55 05`) before its last step | the new pieces are deleted, then record 2, and the slot is closed |
| an entry whose hash is 0 and whose id is not, from a deletion without room for a new directory record | cleared, and the file's records deleted |
| a move prepared but not active, or a slot only partly programmed | its id is cleared (`FF 0B 00 00`), which no move has, then the slot is closed |

Everything is decided first, on two scans that must agree, with reads made
twice. Only then does the mount write. It checks the tree again at the end.
Each repair leaves a volume the next mount can repair, so a cut during the
mount costs nothing. `vol.mended` counts the repairs, and `vol.repairs` those
of the FIT.

Anything else leaves the volume read-only, or fails the mount, with nothing
written, and prevents format: a directory that lost its tail, a directory with
files nothing leads to, an entry without its header, a wrong name hash, a
missing piece in the middle of a file, two blocks without a header or a block
of another volume, or a journal operation of the stock's other than a move
or such a write.
If the flash refuses a repair, the volume is read-only until the next mount.

Two or more whole files no directory lists are kept because stock CX70 v56 does
the same: it starts and writes on such a volume and leaves them for ever. Parts
of a file whose header is gone are deleted: a new file could get the header's
id, and those parts with it.

The stock's write has the layout of SGOLD2's op 11 in 16-bit fields
([journal](stock-journal.md)). Slot `55 05 idLo idHi` names the file. Record 2,
12 bytes, has the first new part or the header's copy at +6, the flags at +10
and `FF` at +11 until all is written. A CX65's backup shows it with flags 20:
the file whole with 6 bytes, and a copy of its header with 23 pieces that no
directory lists. Stock deletes the copy at its boot.

A file of a whole number of pieces can end in a part without a data record.
Stock reads it as the whole pieces, and so does the driver. What is appended
goes into that part. A file that is not whole is listed with the size up to the
damage, and opening it fails.

### Edits

A move reserves the room of every record it writes, and its slot in the
destination, before anything changes. Without that room it fails with
`SIEFFS_ERR_NOSPC` and the volume stays as it was.
The writer prepares `FF 0B idLo idHi` in record 1, commits it by changing
the state to `55`, clears the old slot, replaces the header and installs
the new entry. On success it clears the state to zero or replaces the
journal with an erased record after the twentieth operation. Stock uses
the current header to recover the missing entry. Leaving the original
slot in place can instead give a stale hash or a duplicate in another
directory.

Stock firmware completes such a move at its boot, and so does a writable
mount here. On a read-only mount an active `55 0B` operation exposes the
missing entry in memory when the parent has a free slot and the resulting
tree passes validation.

A file has no size in its header, so a truncation cannot commit it there.
The chain is ended first, then the last piece kept is cut, or deleted when
nothing of it is kept, and the tail is deleted last. A mount that finds the
tail whole after a full piece links it again, which gives the old file.
Otherwise the file is the new one. Between the first two steps a read-only
mount and the stock firmware read the pieces up to the cut.

On a blank image an opted-in caller can use `sieffs_format` with 1024-
or 2048-byte pieces. The usual create, write, seek, truncate, flush, close,
mkdir, rename, unlink, rmdir, timestamp and attribute operations apply.
Metadata changes retain the original name bytes. New names use CP1252 when
all characters are representable, otherwise 1F-prefixed UTF-8. The encoded
name must fit 128 bytes before the NUL. Directory changes
replace the 128-byte record. Unlike ELKA, file size comes from the linked
pieces, so completed piece writes may be visible before close. Keep a
separate original.

The tests of all this are listed in [testing.md](testing.md).

## Checked against the stock firmware

Stock CX70 v56 and SL65 v49 TIM in pmb887x-emu, on disposable copies of their
fullflashes, passed in both directions. The driver wrote `test.txt`, `файл.txt`
and `Ärger.txt` (64 bytes each) and a renamed two-piece file of 1025 bytes, and
the phones served all of them byte for byte over OBEX. The phones then created,
replaced and deleted files, the driver read the result with nothing to repair,
and added another file. The `roundtrip` suite of
[tests/stock](../tests/stock/README.md) repeats this.

The name's encoding matters, because the hash is over the stored bytes: with
`Ärger.txt` written as prefixed UTF-8 instead of CP1252, the CX70 reported it
missing.

This covers the main FFS partition and short OBEX transfers on two emulated
models. It does not establish safety on physical NOR, long serial transfers or
compatibility with every SGOLD variant.

## Format and checks

The S66 firmware was examined in Ghidra as ARM little-endian v5T at
A0000000. These addresses identify the original observations on a Cingular
S66. No image bytes are needed to run the synthetic tests.

* A112D934–A112D950 selects a block address/length pair and counts 16-byte
  entries down from the end. Records use the SGOLD2 packed storage backend.
  Record 0 holds the piece size in its second little-endian halfword.
  A14A30B4–A14A30EC writes the XOR of the first seven halfwords into the
  eighth. Mount checks the checksum, version 0300, piece size 1024 or
  2048 and directory/part geometry before following any file chain.
* A096D518 opens root 6. A15ED8DC–A15ED8F4 checks for even IDs from 6
  through FFFC. A15ED940 checks length against 91 hex, A15ED9D4–A15ED9E8
  checks the ID and A15EDAF8–A15EDB1C takes the name after 16 bytes.
  Header offsets 0, 2, 4, 8, A, C, E hex hold ID, parent, FAT timestamp,
  data ID, attributes, previous link and next link. FFFF ends a chain.
  Data ID equals part ID plus one. For an empty file there may be no
  live data record. Multipart files require full-sized non-final pieces.
  Two S66 continuation records had a trailing NUL after the 16-byte
  structure. The writer preserves it when shortening a chain.
* A096D290–A096D3BC tests the directory attribute, reads a data record at
  ID + 1 and searches 32 slots of two halfwords each, ignoring IDs zero
  and FFFF. It compares hashes before names, then follows the next link.
  The driver scans by name directly. A15EDBB0–A15EDBCC reads 128 bytes.
* The independent node-sie-ffs SGOLD reader provided a second check for
  file chains, CP1252 names, 1F-prefixed UTF-8 names, ASCII case folding
  and the CX70 space estimate. This driver retains the public 126-unit
  UTF-16 limit. Prototype ID offsets and padded header variants are untested.

The CLI's file paths, byte counts and FNV-1a checksums matched the independent
reader on all 4,536 files in 30 volumes of ten phones' images (S66, S65, CX65,
CX70, C75, ME75, CX75, M75, SK65 and SK65 RU). No images are distributed.

## Create a fresh test image

```sh
make build/sgold-pack img
build/sgold-pack ./tree new.bin FFS_B 4
build/sieffsimg new.bin 0 131072 4 SGOLD FFS_B 1024 hash
make test-sgold-pack
```

Use an empty source directory to simulate formatting alone. The host-only
builder formats RAM with 128 KiB blocks and 1024-byte pieces, reserves a
spare block, adds regular files and directories, and exclusively creates
a new image. It accepts the names FFS, FFS_B or FFS_C and 2 through 1024 blocks.
Use a static source tree with ordinary filenames. Symlinks and duplicate
ASCII-folded names fail. Names use the same encoding as the writer. The time is
fixed to 1980-01-01. File permissions and timestamps are not imported.

The builder produces a final logical snapshot for testing readers. It does
not drive a device, patch a phone backup, issue NOR writes on mounted SGOLD
volumes, replay a journal or emulate power cuts. Do not flash the result.
The acceptance of rebuilt volumes on phones remains unverified. The independent
node-sie-ffs reader read all 45 files of an FFS_B snapshot the same.

On S66, Ghidra shows the order in A1545E94–A1545F80. Record 0 (16 bytes)
precedes the 80-byte reservation at ID 1, then the root and its directory
record. A0AA9A70–A0AA9AA8 initializes ID 6, parent 6, data 7 and attributes
8010 hex. The root name is a backslash. A116963C–A11696A0 hashes stored
bytes with the same 64-entry table as SGOLD2, uppercase ASCII folding
and a modulus of 64567. A zero remainder maps to one.
