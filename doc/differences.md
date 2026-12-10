# Where the driver is not the stock firmware

The driver writes what the stock firmware would write, record for record (`stock-ffs.md`).
These are the places where it does something else. None changes what a record looks like, so
the stock firmware and node-sie-ffs read a volume the driver wrote.

- **Formatting writes what the firmware writes** (M1): its six records in its order, with
  records 1, 3 and 4 as the firmware's format leaves them. The firmware changes the three
  afterwards; the driver does not, so after the stock firmware has run on a volume they are the
  firmware's.
- **Stock partitions, where the phone keeps them.** The driver takes one run of blocks: a
  volume that lies in two runs (the S75's `FFS_0`) is a run that covers both. In FW89,
  `tools/fw89.py --data-fs sieffs --data-stock` mounts the phone's three partitions unformatted,
  `/data` from `FFS_0` and `/cache` and `/config` from the others.
- **The mount repairs what the firmware's boot repairs, and nothing else** (W2, W4, W5, B4).
  After a cut of power it writes what the stock firmware's mount would: state words rounded,
  an entry whose write was cut deleted (filled with zeros first when only its state was
  written), of two valid records of one id the one found second in the firmware's order deleted,
  a block whose format was cut or that is erased formatted with the firmware's erase counter,
  and a reclaim that was cut finished. So the stock firmware and the driver take the same
  record for every id, before and after either has mounted the volume, and a volume the driver
  wrote on after a cut never holds what stops the firmware's boot (W5). Where the firmware's
  repair differs it is simpler and leaves a volume the firmware reads the same: every entry cut
  at `FC` or `F0` is deleted, not only the last, and a reclaim's cut move is not completed in
  place, its entry is deleted and the record moved again. Without a cut the mount reads and
  writes nothing; `cfg.readonly` mounts without repairing. The order of the scan is the phone's
  block table's: `cfg.scan_first` is the block it lists first (32 for the S75's `FFS_0` mapped
  from `0xA1C00000`). A block of another name in the run is left alone, where the firmware would
  format it: the run given to the driver may be wrong, the firmware's table is not.
- **A reclaim is run only when a write needs room.** The firmware reclaims at boot too (the ELKA
  firmware every block with deleted records, by node-sie-ffs's notes; the EL71 erased 7 blocks of
  a volume the driver had written), which costs erases at every boot; the driver does not, and
  the firmware takes the driver's blocks either way. The driver reclaims when no block has room for a record.
  It takes the block with the most dead bytes, the one with fewer valid records first of equals,
  the least erased first of those (B2 picks the most free space, which for the driver's blocks
  comes to the same, as a block's free space is its dead records and its unused room).
- **One block is kept empty** (B2), as the firmware keeps its spare. The driver writes at most
  the volume's capacity less one block (`vol->capacity_usable`), and the empty block of a volume
  is not written to while another block has dead records to reclaim; a reclaim moves what it
  takes out of its block into it. Without this, a volume that is full to the last slot
  everywhere, as a used disk of the stock firmware's is, took no more writes: nothing could be
  moved out of a block to reclaim it. The spare is whichever block is empty, not a block the
  headers name.
- **A block's last slot stays free** (M2), on both layouts, as the firmware leaves it.
- **On SGOLD2 a record's data starts on a word.** The S75's firmware packs records byte after
  byte (a record of one byte at an odd offset in its dump); the driver starts each at an even
  offset, as the flash programs words, and loses a byte per record of odd size. Both read
  either.
- **The capacity and the free space are told as the firmware tells them** (F13): `sieffs_statvfs`
  gives what the stock firmware answers over OBEX, for the same volume to the byte (the EL71's
  dump: 17,573,880 and 6,435,064; the S75's: 27,085,295 and 8,747,819). That is less than the
  driver would write, by the firmware's reserve and the parts of the pieces; the driver's own
  limit stays where it is.
- **A file is rewritten piece by piece.** A write into the middle of a file rewrites every piece
  it touches as new records, as the firmware does (W1, state 0x10). A write past the end writes
  only the pieces it reaches; the pieces in between are never written and read as zeros. A
  `truncate` that grows a file writes the added bytes as zeros.
- **A piece that is not complete waits (W3).** The firmware writes whole records; the driver did
  too, but for every `write()` call, so that a file written in small calls cost a record a call.
  A piece the write leaves short of its end now waits in the buffer for the rest of it, and the
  header is written once, by `sieffs_close()` or `sieffs_flush()`, not after every call: what a
  file costs does not depend on how many calls write it (`tests`, "cost"). Until then the header
  on the flash is the file's as it was opened: another handle, and `stat()`, see that one. A file
  opened with `SIEFFS_O_TRUNC` is cut when its first piece is written, or at its close when
  nothing is written to it; one rewritten to the same length in a single piece keeps its header,
  as the firmware replaces a small file, and costs the piece's record and the header. A cut of
  power still leaves the old file, an empty one, or the new one. The piece buffer is two pieces
  (`sieffs_piece_size()`).
- **Names with a NUL unit.** A name is stored without a terminator (F6), so it can hold a NUL
  unit; the firmware has no API to make one, but one such file is in a stock S75 dump. The
  driver lists such a name cut at the NUL and cannot open it by path. It is left alone.
- **Paths.** The firmware takes `\` and `/` as separators and `X:` for a drive (D2); the driver
  takes `/` only, one volume at a time, with paths of up to 511 UTF-8 bytes. `.` and `..` are
  ordinary names, as they are to the firmware.
- **Sizes.** A record is at most 4096 bytes, so a piece size of at most 4096, and a name at most
  126 UTF-16 units, as the firmware's. A file is at most 2 GiB less one byte, and its chain
  needs two ids per piece it has, of the 65536 ids a volume has. The driver's scratch is
  `sieffs_scratch_size()` bytes, 12,352: a record being composed or moved, a header or image,
  and the bytes a write was given, kept apart so that a reclaim the write's own placing runs
  does not overwrite them. A fixed buffer of 8 KiB is too small.
- **Time.** The driver stamps what it writes with the time the caller last gave
  (`sieffs_set_clock`); it has no clock. The FAT time word is the firmware's.
- **A rename the power failed in.** The driver renames as the firmware does (D1): new header,
  new entry, old entry cleared. A cut between the first two leaves the file with its new name
  and only its old entry, whose hash is the old name's. The driver then finds the entry by the
  header's name, so the file is openable under its new name. The stock firmware lists it under
  the new name but cannot open it, as it finds a file by its name's hash (the emulator, a cut after
  the rename's sixth operation): the flash is the same, the driver reads more of it. A cut
  between the last two leaves the old entry in place beside the new one; it is not listed and
  stays until the block is reclaimed.
- **A directory entry is cleared in one program.** The firmware clears an entry's hash word,
  then its id (`FFS_ClearDirectoryEntry`, `a056b070`): two operations, and a cut between them
  leaves the entry with its id and no hash, listed and not found by name. The driver programs
  the 8 bytes at once, the id first in address order: a cut leaves the entry whole or with id
  0, which every reader takes for a removed entry.
- **What is refused.** A volume with a record that lies outside its block, an entry in a state
  the firmware does not know, two blocks being reclaimed, or more valid records than the index
  takes, mounts read only and is not repaired: the firmware's boot stops on the first three
  (W5).
- **In FW89 without `--data-stock`**, the volume is not where the phones keep `FFS_0`
  (`A2840000` on the EL71), with their other two volumes beside it, but over FW89's whole data
  region from `A1800000`: one volume, in the phone's layout, named `FFS_0`. A phone that is to
  boot the stock firmware again takes `--data-stock`.

## Checked against the stock firmware

In the emulator (pmb887x-emu), the stock EL71 and S75 firmware was booted over volumes the
driver had written, each from the fullflash the volume came from:

- A file the driver adds to the phone's own volume is still listed with the same bytes
  afterwards, and the firmware's boot is the untouched dump's (operation for operation on the
  EL71).
- A volume the driver formats and fills is taken as it is: the firmware builds its `System` tree
  into it and keeps the driver's files.
- With FW89 on the stock partitions (`--data-stock`): FW89 mounted all three on both phones,
  read the stock files, wrote a file into each and deleted a stock file; the stock firmware then
  booted normally and the three files were there with the same bytes, the deleted one gone.
- Each phone from its own dump, with the driver's test tree of 70 files (empty files, 100 B,
  the 1 KiB boundaries, a 100-unit name, nested directories, 40 files in one directory) put on
  `FFS_0`: the firmware listed and handed out all 70 unchanged; then it pushed, replaced and
  deleted files in the driver's directories, and the driver read all three volumes the same as
  the firmware (EL71 710 files of 710, S75 772 of 772). The free space the firmware tells is
  `sieffs_statvfs`'s to the byte, before and after its own writes (the S75 not re-read after
  them). The EL71 firmware reclaimed blocks the driver had reclaimed (7 erased).
- A cut of power after each of the first flash operations of a new file, a replace, a rename,
  a delete and a new directory (49 images): the firmware boots on all of them and lists what the
  driver lists, with two exceptions, both since dealt with. Where both an old and a new complete
  record of one id were on the flash (a cut between W1 steps 5 and 6), the firmware read the old
  one and the driver the new one: the driver now takes the firmware's (W4). A rename cut after
  its sixth operation is listed under its new name by both, but the firmware cannot read it
  (above).
- In the tests, a model of the firmware's mount written from its decompilation
  (`tests/fw_model.c`) is run over every volume the tests leave, after every cut of power of the
  power test and a second cut after every operation the driver does next, and over cuts that
  leave one id in two blocks (`order`): the firmware's boot would not stop (W5) and would change
  nothing, and the driver takes the record the firmware takes for every id, whichever block the
  phone's table lists first. Before the mount repaired, a cut in a record's data followed by any
  write of the driver left an entry under the cut one: the stock firmware would restart at every
  boot (`0xb1`).
- Before the three fixes above (record 0, records 1, 3 and 4, the free slot) the firmware
  dropped the driver's files or stalled at boot; each fix was found by booting it on what the
  driver had written.
