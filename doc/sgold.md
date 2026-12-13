# SGOLD volumes

The SGOLD layout covers the 16-bit object format on S66 and related phones.
Select `SIEFFS_LAYOUT_SGOLD` explicitly. It has its own object, name, link
and directory handling. Sharing a block format with SGOLD2 does not make
the two object formats interchangeable.

## Read a volume

Supply one volume per mount, with blocks in the order of its firmware's
address/length table. The read callback translates logical offsets to
physical blocks. Program and erase callbacks may be NULL. Mount always forces
read-only mode, even if the caller forgot to set `cfg.readonly`. It needs
a readable configuration record, root header, root directory data and no
pending record repairs. It refuses format, writes and metadata changes.
Open files with `SIEFFS_O_RDONLY`. Regular stat, directory traversal, file
reads and seek use the existing public API. The reported capacity and free
space estimate the stock volume's contents, not permission to write.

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
* A096D290–A096D3BC tests the directory attribute, reads a data record at
  ID + 1 and searches 32 slots of two halfwords each, ignoring IDs zero
  and FFFF. It compares hashes before names, then follows the next link.
  The driver scans by name directly. A15EDBB0–A15EDBCC reads 128 bytes.
* The independent node-sie-ffs SGOLD reader provided a second check for
  file chains, CP1252 names, 1F-prefixed UTF-8 names, ASCII case folding
  and the CX70 space estimate. This driver retains the public 126-unit
  UTF-16 limit. Prototype ID offsets and padded header variants are untested.

Run `make test-sgold` for a synthetic NOR fixture with two directory pieces,
a multipart file, empty files, invalid links and write rejection. Separately,
the CLI's file paths, byte counts and FNV-1a checksums matched the independent
reader on all 4,536 files in 30 volumes across ten private copies (S66, S65,
CX65, CX70, C75, ME75, CX75, M75, SK65 and SK65 RU). No backups are distributed.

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
a new image. It accepts FFS, FFS_B or FFS_C and 2 through 1024 blocks.
Use a static source tree with ordinary filenames. Symlinks and duplicate
ASCII-folded names fail. Non-ASCII names use prefixed UTF-8. The time is
fixed to 1980-01-01. File permissions and timestamps are not imported.

The builder produces a final logical snapshot for testing readers. It does
not drive a device, patch a phone backup, issue NOR writes on mounted SGOLD
volumes, replay a journal or emulate power cuts. Do not flash the result.
The stock writer's interruption behavior and acceptance of rebuilt volumes
on phones remain unverified. A separate in-memory test of an FFS_B snapshot
matched 45 files through the independent node-sie-ffs reader.

On S66, Ghidra shows the order in A1545E94–A1545F80. Record 0 (16 bytes)
precedes the 80-byte reservation at ID 1, then the root and its directory
record. A0AA9A70–A0AA9AA8 initializes ID 6, parent 6, data 7 and attributes
8010 hex. The root name is a backslash. A116963C–A11696A0 hashes stored
bytes with the existing SieFFS 64-entry table, uppercase ASCII folding
and a modulus of 64567. A zero remainder maps to one.
