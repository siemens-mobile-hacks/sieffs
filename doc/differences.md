# Where the driver is not the stock firmware

The driver writes what the stock firmware would write, record for record
([stock-ffs.md](stock-ffs.md), whose fact labels are used here). This document lists where it does
something else, and why. None of it changes what a record looks like, so the stock firmware and
node-sie-ffs read a volume the driver wrote. SGOLD's own differences are in [sgold.md](sgold.md).

## Format

- **Formatting writes what the firmware writes** (M1): its six records, with records 1, 3 and 4 as
  the firmware's format leaves them, records 1 and 4 all `FF`. The order is the firmware's but for
  the root's two records: its record of entries goes before its header, so that a cut of power
  between them leaves no root without entries. A format closes every open handle, and is refused on
  a `cfg.readonly` mount.
- **When a block is erased before its header is written**, by the format and by the mount's repair
  alike. The firmware erases every block it formats (`FFS_FormatBlockHeader`, M1), and so does the
  driver, with two exceptions for a block that reads all `FF`. The header written is the same,
  erase counter included, and a header program the flash refuses is tried again with an erase.
  - *The chip says the block is completely erased* (`flash.blank`: the blank check, 0xBC, 0xD0,
    SR5, of the Intel and ST chips of the performance command set, such as the EL71's M58PR512LE).
    An erase that power stopped late can read as `FF` over weak cells. The datasheet describes the
    check as telling "whether a main array block has been completely erased" and asks for an erase
    after an erase that power stopped (M58PR256LE/512LE/001LE datasheet, Rev 2, September 2007,
    sections 4.17 and 4.6); such a block fails the check and is erased. Without the check (`blank`
    NULL) every block is erased.
  - *The caller asks* (`cfg.trust_blank`). Set it only when the caller has itself erased every
    block of the volume to completion since power on, just before the mount that formats: no block
    can then read blank over weak cells. It saves the second erase of the region, about a second a
    block of 256 KiB.

## Mount and repair

- **The mount repairs what the firmware's mount repairs** (W2, W4, W5, B4). After a cut of power it
  writes what the stock firmware's mount would: state words rounded; an entry whose write was cut
  deleted (filled with zeros first when only its state was written); of two valid records of one id
  the one found second in the firmware's order deleted; a block whose format was cut or that is
  erased formatted with the firmware's erase counter; a reclaim that was cut finished. So the
  stock firmware and the driver take the same record for every id, before and after either has
  mounted the volume, and a volume the driver wrote on after a cut never holds what stops the
  firmware's boot (W5). Without a cut the mount writes nothing, and a `cfg.readonly` mount never
  does. Where the driver's repair differs, it leaves a volume the firmware reads the same:
  - every entry cut at `FC` or `F0` is deleted, not only the last;
  - an entry at `F0` with nothing else of it written, which the firmware's order never leaves, is
    deleted as one at `FC` is (zeros, then `30`, then `00`), where the firmware would stop its walk
    of the block there.
- **A reclaim cut in a copy goes on with that copy** (B4), as the firmware's does, when the entry
  and the data can still become those of the first record left in the block. Otherwise the cut entry
  is deleted (W2) and the record moved again. Completing the copy matters on a full volume, where
  the space a deleted copy took could be what the reclaim lacks.
- **An erase cut while the chip still clears cells is finished.** A NOR chip clears a block before it
  sets it, and a cut there can leave the block's header at `C0` over an entry of zeros. The firmware
  stops at it (W5, `0x87`): a phone that does not boot. The driver takes 16 zero bytes in the FIT of
  the block being reclaimed, with no valid record above them, for an erase that had begun, and erases
  the block again. The same zeros in any other block are damage.
- **The header's state is cleared to 0 right before a reclaim's erase**, one program more than the
  firmware's order. A cut in the erase then leaves a header in no known state, which the firmware's
  mount formats too, and never what stops its boot.
- **The order of the scan is the phone's block table's** (W4): `cfg.scan_first` is the block it
  lists first (32 for the S75's `FFS_0` mapped from `0xA1C00000`). The driver takes one run of
  blocks: a volume that lies in two runs, as the S75's `FFS_0`, is given as a run that covers both.
- **A block of another name in the run is left alone**, where the firmware would format it: the run
  given to the driver may be wrong, the firmware's table is not. A run with no block of the
  volume's name mounts as not formatted, and `sieffs_format()` does not format over the other
  volume's blocks (`SIEFFS_ERR_EXIST` when fewer than two are left). A block whose header is not at
  `F0` or `C0` and whose name is part way to the volume's, as a cut in the header's program or in
  an erase leaves it, or partly or wholly cleared with the state 0, is the volume's own format in progress and is formatted.
- **A damaged volume is not taken for an unformatted one.** A volume whose root cannot be read
  mounts as unformatted only when every block read cleanly and no file or directory was found.
  Otherwise it mounts read only and formatted, so that a port that formats an unformatted volume
  does not wipe a damaged one.
- **A repair the flash or the space refuses does not fail the mount**, which would then fail at
  every boot with nothing to delete to make room. A block that does not format stays out of the
  volume, and entries the check could not mend are found by their headers' names until a mount
  mends them. A repair of the scan the flash refuses, or a reclaim that does not finish, leaves the
  volume read only; the next mount tries again.
- **The mount mends what a cut left in an operation** (`obj_check`), where the firmware's journal
  would. It walks the tree from the root:
  - an entry whose hash a cut cleared without its id is cleared and its file deleted;
  - a file renamed without its new entry gets it, and its old entry is cleared;
  - an entry of a header that is not there, or one a cut left with half its id, is cleared;
  - a torn chain link is completed when exactly one matching successor points back to it;
  - with a consistent tree, unreachable records are deleted, and a chain beyond its file's size is
    trimmed. The firmware leaves such records for ever: an EL71's dump holds three chains of a
    deleted file's pieces, 2.6 MiB, which the driver's mount frees.

  Unexplained short chains, several disconnected headers or reads that disagree make the volume
  read only. Nothing is deleted when an entry leads to a record the driver does not read as a
  header, when a directory's entries or a file's chain on the way do not read to their end, or
  while a stock journal operation is pending.
- **A file the firmware's record 4 lists as open for writing is not cut to its header's size.** The
  firmware writes the header only every few pieces while it writes a file (W3), and its next boot
  gives the file the size its data records add up to (op 1 of the
  [journal](stock-journal.md)). The mount does the same, so both keep the same data. The firmware
  empties record 4 at its next boot; the driver writes it only at a format, and to take out the id
  of a write it undoes (next section).
- **What is refused.** A volume with a record that lies outside its block, an entry in a state the
  firmware does not know, or two blocks being reclaimed mounts read only and is not repaired: the
  firmware's boot stops on these (W5). So does one with an entry at `F0` of a size no record has,
  or, on ELKA, a record whose data does not start on a 1 KiB region. Two volumes do not mount at
  all (`SIEFFS_ERR_OVERFLOW`): one whose record 0 gives larger pieces than `cfg.chunk_size`, as the
  caller's piece buffers are sized for that, and one with more valid records than the index takes
  (3/4 of its slots). The driver refuses a record of a new id that would take its own index past
  that (`SIEFFS_ERR_NOSPC`) before writing anything.

The walk needs no recursion: the top bit of each index value marks a visited record, which limits a
volume to 1024 blocks, and the first 4 KiB of scratch holds one pending bit per even record id.

## The stock operation journal

ELKA and SGOLD2 volumes hold the firmware's journal in record 1 (J1). SGOLD's is in
[sgold.md](sgold.md#after-a-cut-of-power).

- **The driver journals only renames and moves**, as the firmware's op 4. A new file, a deletion or
  a cut write is mended by `obj_check` instead. A rename within a directory whose hash does not
  change writes the header alone.
- **How a move is written.** The driver reserves room for every record and a destination slot,
  writes a replacement journal record with the active op 4, clears the source entry, rewrites the
  header, installs the destination entry and ends the operation. The surviving header says which
  name and parent a replay restores ([stock tests](stock-journal.md)).
- **A pending op 4 is completed**, the driver's or the firmware's. The driver looks at the first
  nonzero state in record 1 before it repairs anything, and checks the index, the surviving
  header, its parent, and the tree as it would be with the entry. A read-only mount shows that
  entry without writing. A writable mount restores a missing entry by replacing one directory
  record, checks the result and ends the operation; with the entry present it only ends it. At slot
  19 it replaces the journal with an erased record. Objects nothing reaches, such as a create a cut
  stopped before its entry, don't block it: `obj_check` mends them afterwards.
- **A pending op 11, a write of a file, is undone** as at the firmware's boot, while record 2 does
  not say `33CC`: the new pieces nothing leads to yet are deleted, record 4 no longer lists them,
  the file gets the size of the pieces it has, record 2 goes and the slot is closed. A power cut in
  the WAP inbox's writes leaves this: 5 of 39 S75 and SL75 backups had it. With `33CC` it is left
  to the firmware.
- **Anything else pending leaves the volume read only**, format included, for the firmware to
  recover: another operation, conflicting names, no space for the entry, a record 2 beside an op 4,
  inconsistent data, or a record 4 that lists the file being moved or a file whose chain disagrees
  with its size. Complete files in record 4 stay there for the firmware.

## Blocks and room

- **A reclaim runs only when a write needs room**, or when the caller asks (`sieffs_gc`,
  `sieffs_gc_ahead`). The firmware reclaims at boot too (the ELKA firmware every block with deleted
  records, by node-sie-ffs's notes; the EL71 erased 7 blocks of a volume the driver had written),
  which costs erases at every boot; it takes the driver's blocks either way. The driver takes the
  block with the most dead bytes, then the one with fewer valid records, then the least erased (B2
  picks the most free space, which for the driver's blocks comes to the same).
- **An idle caller can reclaim ahead.** On a full volume every few saves otherwise wait for an
  erase. `sieffs_gc_ahead(vol, room)` reclaims one block when less than `room` bytes are left before
  a write would have to, and a block has enough dead records to be worth it. In the tests, with half
  a block of room, no save waits, for at most twice the erases.
- **One block is kept empty** (B2), as the firmware keeps its spare. The driver writes at most the
  volume's capacity less one block (`vol->capacity_usable`), and does not write to the empty block
  while another block has dead records to reclaim. Without it, a volume full to the last slot
  everywhere, as a used disk of the firmware's is, would take no more writes: nothing could be
  moved out of a block to reclaim it. The spare is whichever block is empty; of two, a reclaim moves
  records into the more erased, and a write takes the less erased (as the firmware's list sorts its
  empty blocks by the counter, B1).
- **A reclaim moves records into the fullest blocks that have room**, and into the empty block last,
  so that the room it frees collects in one block. A write no reclaim could make room for is
  refused before anything is erased.
- **A block whose next free FIT slot reads written** (a fault's leftover) takes no more records
  until it is reclaimed, because the firmware's scan of the block would stop there.
- **Static wear levelling.** The firmware levels only by choosing blocks: blocks of files that are
  never rewritten are never erased, and the others take every erase. After a reclaim, the driver
  moves the records of the least erased block holding any into the empty block when its erase
  counter lags the highest by more than `cfg.wear_spread` (64 by default; 0xFFFF turns it off). It
  is a reclaim like any other (B3, B4), so either the driver or the firmware finishes one a cut
  stopped. In the tests (8 blocks, a third of the volume cold, a spread of 8) all counters end
  within 4 of each other for 4 % more erases; without it the cold blocks stay at 0 while the others
  reach 56 on ELKA and 40 on SGOLD2.
- **A block always has room for another's live records, more surely than the firmware asks** (W6).
  The firmware's mount stops (`0x97`, at every boot) unless its block with the most free room can
  take the live records of the block it would reclaim next. A write goes only to a block that
  leaves, once written, the block with the most free room (as the firmware counts it, ties broken
  either way) able to take the live records of *every* other block; when none does, a reclaim runs,
  and with nothing dead to reclaim the write is refused. The firmware asks it of one block, whose
  choice a deletion can change: its own deletes can fail it (`0x92`). Asking it of every block holds
  through any deletion, and costs no capacity, as the write limit already keeps a block's worth
  free.
- **A full volume can always delete.** The firmware deletes by clearing the entry in place (D3),
  which takes no room. The driver's deletion writes its directory's record anew (256 bytes, 128 on
  SGOLD) so that a cut never leaves a listed file it cannot read, and that record needs a gap of its
  own: 576 bytes of a block on ELKA, 288 on SGOLD2. Counting bytes is not enough, as the bytes a
  full volume has left can lie in gaps too small for it. So every other write goes only where, once
  written, one of these remains: another block with records and a gap that takes the record, the
  written block's own gap, or an empty block besides the one kept for reclaims. When none does, a
  reclaim runs if it can make room for both, else the write is refused (`SIEFFS_ERR_NOSPC`). Unlink
  and rmdir take that room, never the empty block. What a refusal leaves unused is less than the
  room of the refused record and of a directory record (2,688 bytes on ELKA for a piece of 2048,
  2,368 on SGOLD2). A reclaim can still use the gap up with the records it moves, and a volume the
  firmware filled never had one. The deletion then clears its entry in place, the hash before the
  id, as the firmware does, and a cut between the two is the next mount's to end.
- **A file's data stops a little before the volume's limit.** A data record is refused
  (`SIEFFS_ERR_NOSPC`) when it would leave less than the room of two headers and four parts, and on
  ELKA and SGOLD2 one directory record, below `vol->capacity_usable`. A failed upload can then
  still be closed and removed.
- **Ids stay within the firmware's index** (F14) when the port gives the volume's `cfg.id_limit`:
  new files and pieces take ids below it, wrapping as the firmware's do. Without it the driver gives
  header and part ids up to `0xFFFC`, and the stock firmware stops at every boot on an id past its
  index.
- **A block's last slot stays free** (M2) on every layout, as the firmware leaves it.
- **On SGOLD2 a record's data starts on a word.** The S75's firmware packs records byte after byte;
  the driver starts each at an even offset, as the flash programs words, and loses a byte per record
  of odd size. Both read either. After a record the firmware left ending at an odd offset (54 of the
  S75's 222 `FFS_0` blocks end so) the driver's next record starts a byte later, and an entry of a
  record at an odd offset is patched in whole words, the byte beside it programmed as it is.
- **Capacity and free space.** `sieffs_statvfs` estimates file data bytes with the limits writes
  have: one block for reclaims, the reserve above, and each piece with its part in the volume's
  record layout. Many small files, fragmentation or a shortage of ids or index slots leave less room
  for data. `sieffs_obex_space` gives the stock firmware's OBEX figures (F13), with its larger
  reserve. On SGOLD both give the stock's figures.

## Files

- **A file is rewritten piece by piece.** A changed piece gets a new record (W1, state 0x10); an
  identical one is kept. For a full replacement of a piece the driver compares up to 16 bytes first
  and the rest only on a match; for a patch it can compare just the range. A changed timestamp still
  writes the header.
- **Pieces commit on their own.** The format has no place for two versions of a file, and keeping
  the old chain until a switch would cost the file's size in free space. A cut in an overwrite can
  leave new pieces beside old ones. A caller that needs the old or the new file whole writes a new
  file, deletes the old one and renames the new one: one of the two is complete at every moment.
- **Zeros are written, not implied.** A write past the end writes the pieces in between as zeros, a
  record and a part each, as a chain has a part for every piece: a byte written 200 KiB into an
  empty file writes 200 KiB of zeros. So does a `truncate` that grows a file. A write or a growing
  `truncate` refused part way (`SIEFFS_ERR_NOSPC`, `SIEFFS_ERR_IO`) leaves the whole pieces it
  wrote: the file may be longer than before, the position does not move, and the same call made
  again writes the same bytes.
- **A piece that is not complete waits** (W3). A piece a write leaves short of its end waits in the
  writer's buffer for the rest, and the header is written by `sieffs_close()`, `sieffs_flush()` or
  `sieffs_truncate()`, not after every call, so what a file costs does not depend on how many calls
  write it. Until then the header on the flash is the file's as it was opened: another handle, and
  `sieffs_stat()`, see that one; the writer's own reads take the waiting bytes from the buffer.
- **`SIEFFS_O_TRUNC` cuts late.** The file is cut when its first piece is written, or at its close
  when nothing is written to it. One rewritten to the same length in a single piece keeps its
  header. When one write supplies a whole multi-piece replacement of the same size, the driver first
  compares every byte and keeps the old chain when nothing differs. A power cut can leave the old
  file, an empty file or committed new data.
- **A new file is written once: data, header, entry, at its first flush, truncate or close.** The
  firmware writes a new file's header at its create and again with its size (W3); the driver writes
  it once, so a small file costs two records, not three. Until the flush no path leads to the file:
  `stat` does not find it and `readdir` does not list it, but its name is taken (another create of
  it is `SIEFFS_ERR_BUSY`, `mkdir` `SIEFFS_ERR_EXIST`, `rmdir` of its directory
  `SIEFFS_ERR_NOTEMPTY`), and a cut of power leaves no file, its records deleted by the next mount.
  A new file its close cannot list is deleted again.
- **A file cut short ends its last record where the file ends**, as the firmware's shrink does: the
  firmware grows a file only from a last record shorter than the size it grows to, and its boot's
  size check (op 1 of the journal) sums the records.
- **Lost data is an error.** Reading a piece whose record is gone, or shorter than the file's size
  says, gives `SIEFFS_ERR_IO`; the firmware refuses such a file. Reading goes on after a seek past
  the piece, and writing the whole piece again mends the file.
- **Sizes.** A record is at most 4096 bytes, so a piece size at most 4096, and a name at most 126
  UTF-16 units, as the firmware's ([optional limits](build-limits.md)). A file is at most 2 GiB
  less one byte, and its chain needs two ids per piece of the 65,536 a volume has.
- **Time.** The driver stamps what it writes with the time the caller last gave
  (`sieffs_set_clock`); it has no clock. The FAT time word is the firmware's.

## Directories, names and paths

- **A rename finds the room of all its records before it writes one**: the journal, the old entry's
  record, the header, and up to four for the new directory. Each is placed on a copy of the blocks'
  fill first (`st_reserve`), reclaiming before the first write if that helps. Without room for all
  the rename is refused (`SIEFFS_ERR_NOSPC`) with nothing changed; a refusal after the journal began
  would leave the volume read only. A replay at the mount may take the room kept for a deletion. An
  SGOLD truncation reserves the same way.
- **A rename writes what the file's writer holds first.** It replaces the header, and a header at
  its old size with new pieces behind it would leave the volume read only after a cut. When that
  write fails, its error is the rename's and the file keeps its name.
- **A directory's cleared entries are taken again as the firmware takes them** (D3): with no erased
  entry left, the first record of entries with an entry of id 0 is written anew with its cleared
  entries erased. A directory then does not grow with every create and delete.
- **Clearing an entry replaces the whole directory record**, so that a cut cannot leave a live id
  with its hash cleared. Unlink removes the file's records after that; an interruption leaves
  unreachable records for the next writable mount to delete.
- **Paths.** The firmware takes `\` and `/` as separators and `X:` for a drive (D2); the driver
  takes `/` only, one volume at a time, with paths of up to 511 UTF-8 bytes (a longer one is
  `SIEFFS_ERR_NAMETOOLONG`).
- **Names the driver does not give.** A new name with a control character or one of
  `\ / : * ? " < > |` is `SIEFFS_ERR_INVAL`. `.` and `..` are ordinary names, as they are to the
  firmware, but on ELKA and SGOLD2 a journaled rename to or from either is refused, because the
  driver leaves a replay of these names to the firmware.
- **Control characters in the phone's own names** (a CX70 has a `7F`). Such files are listed, opened
  and deleted, and on SGOLD renamed. On ELKA and SGOLD2 a journaled rename of one is
  `SIEFFS_ERR_INVAL`, for the same reason as `.` and `..`.
- **Names with a NUL unit.** A name is stored without a terminator (F6), so it can hold a NUL unit.
  Three reference images store `/System/Dex/inbox.lst` with ten UTF-16 units, a NUL at index nine
  (header ids 12904 on EL71 v45, 1816 on S75 v40, 130 on SL75 v52). The driver lists the nine
  visible units, but a C path cannot open the ten-unit name. A separate nine-unit name could also
  exist, so the driver leaves the original alone.

## Handles

- **Handles end with their mount.** `sieffs_unmount()` writes what its writers hold, then closes
  every handle, and `sieffs_format()` closes them all: a call on such a handle is
  `SIEFFS_ERR_INVAL`, never a write into the volume mounted or formatted since. An unmount of a
  volume that went read only, with a writer holding what the flash does not have, returns
  `SIEFFS_ERR_ROFS`: that is lost. A call on a volume that is not mounted is `SIEFFS_ERR_INVAL`.
- **A reader follows the file.** A handle open for reading takes its file's size and chain from the
  header again whenever the volume has changed since it last did: it sees what another handle
  flushed or cut, and a file deleted under it no longer reads (`SIEFFS_ERR_NOENT`).
- **A file has one writer at a time; at most 25 files are open for writing**, as many as the
  firmware's record 4 lists. Another writing open of a file, or a 26th, is `SIEFFS_ERR_BUSY`: two
  writers would each keep their own size and chain, and the second to flush would cut the first's
  data away. A handle open for writing stays where it is until it is closed; opened again without a
  close, it is closed first.

## When the flash refuses

- **A program the flash refuses.** An in-place program (a state word, a journal state) and a block's
  format are tried once more. A new record's program is not: the slot is given up as the next mount
  will read it, so that nothing is programmed over it, an entry left at `FC` or `F0` is deleted at
  once, and the call fails. The records such a call had written already, or had still to delete,
  stay with nothing leading to them until the next mount deletes them, as after a call refused with
  `SIEFFS_ERR_NOSPC`: deleting them then would mean more programs on a flash that has just refused
  one.
- **A failure that leaves two valid records of one id** makes the volume read only until the next
  mount keeps one (W4).
- **A reclaim that fails keeps its block out of use**, and the next reclaim finishes it before any
  other: a second block marked as being reclaimed stops the firmware (W5).
- **An erase refused twice takes its block out of the volume** and out of its capacity: its header's
  state is programmed to 0, so that no mount takes what the erase left of its records, and each
  mount tries to format it again. A format leaves such a block out as long as two blocks are left.
  When the block can be neither erased nor invalidated, the format fails with `SIEFFS_ERR_IO` and
  writes are disabled.
- **A read the flash refuses fails the call** (`SIEFFS_ERR_IO`): a record, an entry or a piece that
  could not be read is never taken for one that is not there, which would have the driver create a
  second file of a name, link a second part for a piece, or read zeros. In a mount it leaves the
  volume read only, with nothing repaired, mended or deleted after it.

## Checked against the stock firmware

All of this ran in the emulator (pmb887x-emu), not on a phone. The stock EL71 and S75 firmware was
booted over volumes the driver had written, each from the fullflash the volume came from:

- **Added files.** A file the driver adds to the phone's own volume is still listed with the same
  bytes afterwards, and the firmware's boot is the untouched dump's (operation for operation on the
  EL71).
- **A volume the driver formats and fills** is taken as it is: the firmware builds its `System` tree
  into it and keeps the driver's files.
- **A tree of 70 files** (empty files, 100 bytes, the 1 KiB boundaries, a 100-unit name, nested
  directories, 40 files in one directory) on `FFS_0`: the firmware listed and handed out all 70
  unchanged; then it pushed, replaced and deleted files in the driver's directories, and the driver
  read all three volumes the same as the firmware (710 files on the EL71, 772 on the S75). The free
  space the firmware tells is `sieffs_obex_space`'s to the byte, before and after its own writes
  (the S75 not read again after them).
- **All three stock volumes in use.** FW89, a firmware built on this driver, mounted the phone's
  volumes on both phones, read the stock files, wrote a file into each and deleted a stock file; the
  stock firmware then booted normally with the three files in place and the deleted one gone.
- **Cuts in the driver's operations, cuts in the phone's own, large trees and the scan order**: the
  suites of [tests/stock](../tests/stock/README.md). The S75 keeps the copy in the block its table
  lists first (block 36 before block 31, `first=32`), the EL71 the one in the lower block.

The host tests run a model of the firmware's mount, written from its decompilation
(`tests/fw_model.c`), over the volumes they leave ([testing.md](testing.md)).
