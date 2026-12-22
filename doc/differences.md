# Where the driver is not the stock firmware

The driver writes what the stock firmware would write, record for record (`stock-ffs.md`).
These are the places where it does something else. None changes what a record looks like, so
the stock firmware and node-sie-ffs read a volume the driver wrote.

- **Formatting writes what the firmware writes** (M1): its six records, with records 1, 3 and 4
  as the firmware's format leaves them, records 1 and 4 all `FF`. The firmware changes the three
  afterwards; the driver does not, so after the stock firmware has run on a volume they are the
  firmware's. The order is the firmware's but for the root's two records: its record of entries
  goes before its header, so that a cut of power between them leaves no root without entries. A
  format closes every open handle, and is refused on a `cfg.readonly` mount.
- **A block that reads all `FF` is formatted without an erase, when the caller asks**
  (`cfg.trust_blank`), by the format and the mount's repair alike; the firmware erases every
  block it formats (`FFS_FormatBlockHeader`, M1), and so does the driver by default. The caller
  sets it only when it has erased every block of the volume to completion itself since power on,
  just before the mount that formats: FW89's Erase drives (157 blocks of 256 KiB on the EL71,
  about a second each), so the region is not erased twice. Its own erase finished, so no block
  can read blank over weak cells as one left by an erase cut late by power can; that is why the
  default, a format after a boot that may follow such a cut, erases. The header written is the
  same, erase counter included, and a header program the flash refuses has its format tried
  again with an erase, as always.
- **A block that reads all `FF` is also formatted without an erase when the chip says it is
  completely erased** (`flash.blank`, the blank check of the Intel and ST chips of the performance
  command set: 0xBC, 0xD0, SR5; the EL71's M58PR512LE). The datasheet describes the check as
  telling "whether a main array block has been completely erased" and asks for an erase after
  an erase that power stopped (M58PR256LE/512LE/001LE datasheet, Rev 2, September 2007, sections
  4.17 and 4.6), which is the case the default erase covers: an erase cut late reads as `FF` but
  fails the check, and is erased. A block with any byte not `FF` is erased without a check. A
  chip without the check (`blank` NULL) has every block erased, unless `cfg.trust_blank`. The
  header written is the same as after an erase.
- **Stock partitions, where the phone keeps them.** The driver takes one run of blocks: a
  volume that lies in two runs (the S75's `FFS_0`) is a run that covers both. In FW89,
  `tools/fw89.py --data-fs sieffs --data-stock` mounts the phone's three partitions unformatted,
  `/data` from `FFS_0` and `/cache` and `/config` from the others.
- **The mount repairs what the firmware's mount repairs** (W2, W4, W5, B4), and what its
  journal would (below).
  After a cut of power it writes what the stock firmware's mount would: state words rounded,
  an entry whose write was cut deleted (filled with zeros first when only its state was
  written), of two valid records of one id the one found second in the firmware's order deleted,
  a block whose format was cut or that is erased formatted with the firmware's erase counter,
  and a reclaim that was cut finished. So the stock firmware and the driver take the same
  record for every id, before and after either has mounted the volume, and a volume the driver
  wrote on after a cut never holds what stops the firmware's boot (W5). Where the firmware's
  repair differs it is simpler and leaves a volume the firmware reads the same: every entry cut
  at `FC` or `F0` is deleted, not only the last, and a reclaim's cut move is not completed in
  place, its entry is deleted and the record moved again. An entry at `F0` with nothing else of
  it written, which the firmware's order never leaves, is deleted as one at `FC` is (zeros, then
  `30`, then `00`), where the firmware would stop its walk of the block there. Without a cut the mount reads and
  writes nothing; `cfg.readonly` mounts without repairing. The order of the scan is the phone's
  block table's: `cfg.scan_first` is the block it lists first (32 for the S75's `FFS_0` mapped
  from `0xA1C00000`). A block of another name in the run is left alone, where the firmware would
  format it: the run given to the driver may be wrong, the firmware's table is not. A run with no
  block of the volume's name mounts as not formatted, and `sieffs_format()` does not format over
  the other volume's blocks (`SIEFFS_ERR_EXIST` when fewer than two are left). A volume whose
  root cannot be read is not taken for unformatted unless every block read cleanly and no
  file or directory was found. Otherwise it mounts read only, so a port that formats an
  unformatted volume does not wipe a damaged one. A block whose
  header is not at `F0` or `C0` and whose name is part way to the volume's, as a cut in the
  header's program or in an erase leaves it, is the volume's format in progress and is
  formatted; before, it was taken for another volume's and lost to the volume for good. A
  repair the flash or the space refuses does not fail the mount, which would then fail at every
  boot with nothing to delete to make room: a block that does not format stays out of the volume,
  and entries the check could not mend are found by their headers' names until a mount mends
  them. A repair the flash refuses leaves the volume read only, as it was before the repair;
  the next mount tries again. A reclaim a cut left that does not finish also leaves the
  volume read only.
- **A reclaim is run only when a write needs room.** The firmware reclaims at boot too (the ELKA
  firmware every block with deleted records, by node-sie-ffs's notes; the EL71 erased 7 blocks of
  a volume the driver had written), which costs erases at every boot; the driver does not, and
  the firmware takes the driver's blocks either way. The driver reclaims when no block has room for a record.
  It takes the block with the most dead bytes, the one with fewer valid records first of equals,
  the least erased first of those (B2 picks the most free space, which for the driver's blocks
  comes to the same, as a block's free space is its dead records and its unused room).
- **One block is kept empty** (B2), as the firmware keeps its spare. The driver writes at most
  the volume's capacity less one block (`vol->capacity_usable`), and the empty block of a volume
  is not written to while another block has dead records to reclaim. A reclaim moves what it
  takes out of its block into the fullest blocks that have room, and into the empty block last.
  The room it frees then collects in one block rather than being spread a little over each. A
  write that no reclaim could make room for is refused before anything is erased. A block whose
  next free FIT slot reads written (a fault's leftover) takes no more records until it is
  reclaimed, because the firmware's scan of the block would stop there. Without this, a volume that is full to the last slot
  everywhere, as a used disk of the stock firmware's is, took no more writes: nothing could be
  moved out of a block to reclaim it. The spare is whichever block is empty, not a block the
  headers name; of two, a reclaim moves records into the more erased, and a write takes the less
  erased of equally free blocks (as the firmware's list sorts its empty blocks by the counter, B1).
- **Static wear levelling.** The firmware levels only by choosing blocks: blocks of files that are
  never rewritten are never erased, and the others take every erase. After a reclaim, the driver
  moves the records of the least erased block holding any into the empty block when its erase
  counter lags the highest by more than `cfg.wear_spread` (64 by default; 0xFFFF turns it off),
  and that block takes writes from then on. It is a reclaim like any other (B3, B4), so a cut of
  power in it is finished at the mount by either the driver or the firmware. In the tests (8
  blocks, a third of the volume cold, a spread of 8) every counter ends within 4 of the highest,
  for 4 % more erases; without it the cold blocks stay at 0 while the others reach 56.
- **A block always has room for another's live records, more surely than the firmware asks**
  (W6). The firmware's mount stops (`0x97`, at every boot) unless its block with the most free
  room can take the live records of the block it would reclaim next. A write goes only to a block
  that leaves, once written, the block with the most free room (as the firmware counts it, ties
  broken either way) able to take the live records of every other block; when none does, a
  reclaim runs, and with nothing dead to reclaim the write is refused. The firmware asks it of
  one block, whose choice a deletion can change: its own deletes can fail it (`0x92`). Asking it
  of every block holds through any deletion, the driver's, a mount's repairs or the firmware's.
  The capacity is the same: the write limit already keeps a block's worth free. Before, a volume
  worked at its full point spread that room over many blocks, and the firmware stopped on it
  after a few hundred writes (the `fill` test; the stock EL71 on its dump in the emulator).
- **Ids stay within the firmware's index** (F14), when the port gives the volume's
  `id_limit`: new files and pieces take ids below it, wrapping as the firmware's do. Without it
  the driver gives ids up to `0xFFFE`, and the stock EL71 stopped at every boot on a record of id
  `0xC4AC` in its `FFS_0` (limit `0xC400`); the S75's `FFS_1` takes only `0xC00`.
- **A block's last slot stays free** (M2), on both layouts, as the firmware leaves it.
- **On SGOLD2 a record's data starts on a word.** The S75's firmware packs records byte after
  byte (a record of one byte at an odd offset in its dump); the driver starts each at an even
  offset, as the flash programs words, and loses a byte per record of odd size. Both read
  either. After a record the firmware left ending at an odd offset (54 of the S75's 222 `FFS_0`
  blocks end so) the driver's next record starts a byte later, and an entry of a record at an
  odd offset is patched in whole words, the byte beside it programmed as it is.
- **Capacity and free space.** `sieffs_statvfs` and `sieffsimg info` estimate file data bytes
  using the same limit as writes. They leave one block for reclaims and room for two headers,
  four parts and a directory record on ELKA and SGOLD2. They account for each piece and
  its part using the volume's record layout. Many small files,
  fragmentation or a shortage of record ids or index slots can leave less room for data.
  `sieffs_obex_space` and `sieffsimg obex-info` reproduce the stock firmware's OBEX figures
  (F13), including its larger reserve. The EL71 dump gives 17,573,880 bytes total and
  6,435,064 free, and the S75 gives 27,085,295 and 8,747,819.
- **A file is rewritten piece by piece.** A changed piece gets a new record (W1, state
  0x10). The driver can keep an identical record. For a full replacement it compares
  up to 16 bytes first and checks the rest only on a match. For a patch it can compare
  just the requested range before reading the surrounding bytes. A changed timestamp still updates the header.
  A write past the end writes the pieces in between as zeros first, a record and a part each, as a file's chain has a part
  for every piece: a byte written 200 KiB into an empty file writes 200 KiB of zeros. A
  `truncate` that grows a file writes the added bytes as zeros. A write or a growing `truncate`
  refused part way (`SIEFFS_ERR_NOSPC`, `SIEFFS_ERR_IO`) leaves the whole pieces it wrote: the
  file may be longer than before, the position does not move, and the same call made again
  writes the same bytes.
- **A piece that is not complete waits (W3).** The firmware writes whole records; the driver did
  too, but for every `write()` call, so that a file written in small calls cost a record a call.
  A piece the write leaves short of its end now waits in the buffer for the rest of it, and the
  header is written once, by `sieffs_close()`, `sieffs_flush()` or `sieffs_truncate()`, not after
  every call: what a
  file costs does not depend on how many calls write it (`tests`, "cost"). Until then the header
  on the flash is the file's as it was opened: another handle, and `stat()`, see that one; the
  writer's own reads take the waiting bytes from the buffer and write nothing. A file
  opened with `SIEFFS_O_TRUNC` is cut when its first piece is written, or at its close when
  nothing is written to it; one rewritten to the same length in a single piece keeps its header,
  including when the write exactly fills the piece. Only a change to the header, such as
  a new timestamp, requires a header record. When one write supplies an entire multi-piece
  replacement of the same size, the driver can retain the old chain after checking every
  byte. A difference or a split replacement takes the usual truncation path. A power cut
  can leave the old file, an empty file or committed new data. Each writer buffers one
  piece. Bytes waiting for a later write stay at their final offsets in that buffer.
- **Lost data is an error.** Reading a piece whose record is gone, or shorter than the file's
  size says, gives `SIEFFS_ERR_IO`. The firmware refuses such a file. The driver used to
  read zeros, which made a damaged file look whole in a copy. Reading goes on after a seek past
  the piece, and writing the whole piece again mends the file.
- **Control characters in names.** The driver gives nothing a name with one, but a phone's own
  files can have them (a CX70 has a `7F`): these are listed, opened, renamed and deleted.
- **Names with a NUL unit.** A name is stored without a terminator (F6), so it can hold a NUL
  unit. Three reference images store `/System/Dex/inbox.lst` with ten UTF-16 units,
  including a NUL at index nine. Active header IDs are 12904 on EL71 v45, 1816
  on S75 v40 and 130 on SL75 v52. The driver lists the nine visible units,
  but this C path cannot open the ten-unit name. A separate nine-unit name
  could also exist, so the driver leaves the original alone. The stock-image
  tests identify these three cases by image digest and exact path.
- **Paths.** The firmware takes `\` and `/` as separators and `X:` for a drive (D2); the driver
  takes `/` only, one volume at a time, with paths of up to 511 UTF-8 bytes (a longer one is
  `SIEFFS_ERR_NAMETOOLONG`). `.` and `..` are
  ordinary names, as they are to the firmware. On ELKA and SGOLD2 the
  driver refuses a journaled rename to or from either name before writing
  because it defers replay of these names to stock.
- **Sizes.** A record is at most 4096 bytes, so a piece size of at most 4096, and a name at most
  126 UTF-16 units, as the firmware's. A file is at most 2 GiB less one byte, and its chain
  needs two ids per piece it has, of the 65536 ids a volume has. The driver's scratch is
  `sieffs_scratch_size()` bytes (8 KiB). One 4 KiB record holds pending data while
  the second holds a record being reclaimed or a program image. Mount refuses a smaller
  buffer (`SIEFFS_ERR_OVERFLOW`).
- **A file's data stops a little before the volume's limit.** A data record is refused
  (`SIEFFS_ERR_NOSPC`) when it would leave less than the room of two headers and four parts
  below `vol->capacity_usable`. ELKA and SGOLD2 also reserve the cost of one directory
  record so cleanup of a failed upload can replace the whole record atomically.
- **A full volume can always delete.** The firmware deletes by clearing the entry in place
  (D3), which takes no room. The driver's deletion writes its directory's record anew (256
  bytes, 128 on SGOLD) so that a cut never leaves a listed file it cannot read, and that
  record needs a gap of its own: on ELKA 576 bytes of a block, on SGOLD2 288. Counting bytes
  is not enough, as the bytes a full volume has left can lie in gaps too small for it. So
  every other write goes only where, once written, one of these remains: another block with
  records and a gap that takes the record, the written block's own gap, or an empty block
  besides the one kept for reclaims (B2). When none does, a reclaim runs if it can make room
  for both, else the write is refused (`SIEFFS_ERR_NOSPC`). Unlink and rmdir take that room;
  the empty block kept for reclaims is never taken for it. The format on the flash is the
  firmware's: only where records go changes. Writes are refused a little earlier, and only
  on a volume whose free room is spread over small gaps: what stays unused is less than the
  room of the refused record and of a directory record (2,688 bytes on ELKA for a piece of
  2048, 2,368 on SGOLD2). Before, an upload refused on a full volume could be listed by its
  close with no gap left for the record its deletion writes, and nothing to reclaim either:
  the file stayed and could not be deleted (`tests`, "delete_room"). A reclaim can still use
  the gap up with the records it moves, and a volume the firmware filled never had one. The
  deletion then clears its entry in place, the hash before the id, as the firmware does, and a
  cut between the two is the next mount's to end (`tests/test_found.c`).
- **A rename finds the room of all its records before it writes one.** It writes up to five:
  the journal, the old entry's record, the header, and one or two of the new directory. Each is
  placed on a copy of the blocks' fill first (`st_reserve`), reclaiming before the first write
  if that helps. Without room for all the rename is refused (`SIEFFS_ERR_NOSPC`), with nothing
  changed. Before, a rename refused after its journal record left the volume read-only, and at
  the next mount the replay lacked the same room. The replay may now take the room kept for a
  deletion, so volumes left like that recover. An SGOLD truncation reserves the same way.
- **A rename writes what the file's writer holds first.** The rename replaces the header, and
  a header at its old size with new pieces behind it left the volume read-only after a cut.
  When that write fails, its error is the rename's and the file keeps its name.
- **A reclaim cut in a copy goes on with that copy** (B4), as the firmware's does. The mount's
  scan deleted the cut entry (W2), and the space it had taken of the block could be what the
  reclaim lacked on a full volume: it then never finished. The copy is completed only if the
  entry and the data can still become those of the first record left in the block.
- **Time.** The driver stamps what it writes with the time the caller last gave
  (`sieffs_set_clock`); it has no clock. The FAT time word is the firmware's.
- **Stock operation journal** (J1). The driver checks the first nonzero state in
  record 1 before repairing the FIT or the tree. On ELKA and SGOLD2 it
  checks the index, the surviving header, the current parent and the tree
  including the proposed entry. A read-only mount can show that entry
  without writing. A writable mount restores a missing link by replacing
  one directory record, verifies the result and then completes op 4.
  A retry with the entry present skips insertion. Objects nothing reaches,
  such as a create that a cut stopped before its entry or the pieces of a
  new file another writer had not linked yet, take no part in the link
  and don't block it: the journal ends and `obj_check` mends them. At slot
  19 the driver
  replaces the journal with an erased record. Op 11, a write of a file, is undone like at the
  firmware's boot while record 2 does not say `33CC`: the new pieces nothing leads to yet are
  deleted, record 4 no longer lists them, the file gets the size of the pieces it has, record 2
  goes and the slot is closed. A power cut in the WAP inbox's writes leaves this: 5 of 39 S75 and
  SL75 backups had it. With `33CC` it is left to the firmware. Other pending operations,
  conflicting names, missing space for a link, record 2 and inconsistent
  data leave the volume read-only. A writer in record 4 blocks replay if
  it owns the target or if its file chain disagrees with its stored size.
  Unrelated complete files stay in record 4 for stock to process.
- **The mount mends what a cut left in an operation, where the firmware's journal would**
  (`obj_check`). It walks the tree from the root: an entry whose hash a cut cleared without its
  id is cleared, the file deleted; a file renamed without its new entry gets it, and its old one
  is cleared; an entry of a header that is not there, or one a cut left with half its id, is
  cleared. A torn chain link can be completed when one matching successor points
  back to it. Unexplained short chains, multiple disconnected headers or inconsistent
  reads make the volume read-only. With a consistent tree the driver can reclaim
  unreachable records and trim a chain beyond its file size. A file the firmware's record 4 lists as open for
  writing is not cut: the firmware writes its header only every few pieces while it writes it,
  and its next boot gives it the size its data records add up to (op 1 of the journal), so the
  mount does the same and both keep the same data. Record 4 is not written: the firmware empties
  it at its next boot. The firmware leaves such records for ever: an EL71's dump of an old firmware
  holds three chains of a deleted file's pieces, 2.6 MiB, which the driver's mount frees. Nothing
  is deleted when an entry leads to a record the driver does not read as a header, or when a
  directory's entries or a file's chain on the way do not read to their end, and nothing
  is reclaimed while a stock journal operation remains pending. A volume has at most 1024 blocks. The top bit of each index value
  marks a visited record. During the read-only walk, the first 4 KiB of scratch holds
  one pending bit per even record ID so deep directories need no recursive calls or
  repeated sweeps of the whole index.
- **SGOLD has repairs of its own**, for its 16-bit records and its journal operation 0x0b
  ([list](sgold.md#after-a-cut-of-power)). They accept less than `obj_check` does: what one
  interrupted operation cannot explain leaves the volume read-only. The exception is two or
  more whole files no directory lists, in a tree that is otherwise consistent. Stock CX70 v56
  starts and writes on such a volume and leaves them for ever. So does the driver: it neither
  lists nor deletes them. Parts of a file whose header is gone are deleted, as after one cut:
  a new file could get the header's id, and those parts with it.
- **Interrupted moves on ELKA and SGOLD2.** For a cross-directory move
  the driver first reserves a destination slot. It publishes the active
  op 4 in a replacement journal record, clears the source entry, rewrites
  the header, installs the destination and finishes the operation. The
  surviving header determines which name and parent replay restores
  ([stock tests](stock-journal.md)). A same-directory rename with an
  unchanged hash needs only a header update. Clearing a directory entry,
  including during unlink, replaces the whole record so a power cut cannot
  leave a live ID with its hash cleared. Unlink still removes the records
  separately. An interruption can leave unreachable records for a later
  writable mount to reclaim.
- **A file cut short ends its last record where the file ends**, as the firmware's shrink
  does. The driver kept the last piece's record at its old length (reads stopped at the
  header's size): the firmware grows a file only from a last record shorter than the size it
  grows to, and its boot's size check (op 1 of the journal) sums the records.
- **What is refused.** A volume with a record that lies outside its block, an entry in a state
  the firmware does not know, or two blocks being reclaimed mounts read only and is not
  repaired: the firmware's boot stops on these (W5). So does one with an entry at `F0` of a size
  no record has, or, on ELKA, a record whose data does not start on a 1 KiB region. A volume
  whose record 0 gives larger pieces than `cfg.chunk_size` does not mount
  (`SIEFFS_ERR_OVERFLOW`): the caller's piece buffers are sized for `cfg.chunk_size`, and the
  driver would write past them. A volume with more valid records than the
  index takes does not mount (`SIEFFS_ERR_OVERFLOW`); the driver refuses a record of a new id
  that would take its own index past that (`SIEFFS_ERR_NOSPC`), before writing anything.
- **A new file is written as the firmware writes one, data, header, entry, at its first flush,
  truncate or close.** The firmware writes a new file's header at its create and again with its size (W3: a
  file of 153,616 bytes has its header written twice); the driver writes it once, so a small
  file costs two records, not three. Until the flush no path leads to the file: `stat` does not
  find it and `readdir` does not list it, its name is taken (another create of it is
  `SIEFFS_ERR_BUSY`, `mkdir` `SIEFFS_ERR_EXIST`, `rmdir` of its directory
  `SIEFFS_ERR_NOTEMPTY`), and a cut of power leaves no file, its records deleted by the next
  mount. A new file its close cannot list is deleted again.
- **Handles end with their mount.** `sieffs_unmount()` writes what its writers hold, then closes
  every handle, and `sieffs_format()` closes them all: a call on such a handle is
  `SIEFFS_ERR_INVAL`, never a write into the volume mounted or formatted since. An unmount of a
  volume that went read only, with a writer holding what the flash does not have, returns
  `SIEFFS_ERR_ROFS`: that is lost. A call on a volume that is not mounted is
  `SIEFFS_ERR_INVAL`. A handle open for writing that is opened again without a close is closed
  first, as `sieffs_close()` closes it. A handle open for reading takes its file's size and chain
  from the header at every read: it sees what another handle flushed or cut, and a file deleted
  under it no longer reads.
- **A file has one writer at a time; at most 25 files are open for writing**, as many as the
  firmware's record 4 lists. Another writing open of a file, or a 26th, is `SIEFFS_ERR_BUSY`:
  two writers' handles each keep their own size and chain, and the second to flush would cut
  the first's data away. A handle open for writing stays where it is until it is closed.
- **A directory's cleared entries are taken again as the firmware takes them** (D3): with no
  erased entry left, the first record of entries with an entry of id 0 is written anew with its
  cleared entries erased. Before, a directory grew a record of entries for every 32 creates for
  ever, and a temporary directory used through enough creates and deletes ran the volume out
  of ids.
- **A program the flash refuses** is tried once more, as is a format's erase. Refused again, it
  leaves the slot it was in as the next mount will read it: the driver takes the slot as used,
  so that nothing is programmed over it; an entry it left at `FC` or `F0` is deleted at once. A reclaim that fails
  keeps its block out of use, and the next reclaim finishes it before any other: a second block
  marked as being reclaimed stops the firmware (W5). A failure that leaves two valid records of
  one id makes the volume read only until the next mount keeps one (W4). The records a call
  refused that way had written already, or had still to delete (an unlink's, after its entry),
  stay with nothing leading to them until the next mount deletes them, as after a call refused
  with `SIEFFS_ERR_NOSPC`: deleting them then would mean more programs on a flash that has just
  refused one. An erase refused twice takes its block out of the volume, and out of its capacity:
  its header's state is programmed to 0, so that no mount takes what the erase left of its
  records, and each mount tries to format it again. A format leaves such a block out, as long as
  two blocks are left.
- **A read the flash refuses fails the call** (`SIEFFS_ERR_IO`): a record, an entry or a piece
  that could not be read is never taken for one that is not there, which would have the driver
  create a second file of a name, link a second part for a piece, or read zeros. In a mount it
  leaves the volume read only, with nothing repaired, mended or deleted after it. The records a
  call it stopped had still to delete, such as the rest of a chain a truncation cuts, stay until
  the next mount deletes them, as after a refused program.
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
  `sieffs_obex_space`'s to the byte, before and after its own writes (the S75 not re-read after
  them). The EL71 firmware reclaimed blocks the driver had reclaimed (7 erased).
- A cut of power after each of the first flash operations of a new file, a replace, a rename,
  a delete and a new directory (49 images): the firmware boots on all of them and lists what the
  driver lists, with two exceptions, both since dealt with. Where both an old and a new complete
  record of one id were on the flash (a cut between W1 steps 5 and 6), the firmware read the old
  one and the driver the new one: the driver now takes the firmware's (W4). The old rename sequence could
  leave a file listed under its new name with the old hash after six operations.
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
- The stock suite (`tests/stock`), on the EL71 and the S75 from their dumps, up to 14 emulators
  at once:
  - **Driver cuts before journalled moves:** a new file, a rewrite, a delete, a rename and a move across directories,
    and a reclaim, each cut at its first, second, third, middle and last flash operations.
    Each image went to the phone first, and the driver first then a write. The firmware booted
    on every image. Booted first, it listed and read what the driver read, but for three cuts
    on both phones: a delete after its first program, a rename after its sixth, a move after
    its eighth. There it listed a file it could not open until the next driver mount repaired it
    (`obj_check`). Mounted first, the driver mended them, and the firmware then read what the
    driver read.
  - **Phone cuts:** the phone's own new file, rewrite, delete and rename, cut at tenths of
    their time. The driver read what the firmware's next boot read.
  - **Roundtrip:** the driver's 2 MiB file and a directory of 80 files were read by the phone.
    A file over 64 KiB was checked by its listed size, as the emulated serial link drops
    longer transfers. The phone's quarter MiB of writes was read by the driver before and after
    the phone's next boot. Its free space matched `sieffs_obex_space`. The phone read the
    driver's changes in its directory.
  - **Order:** of one id in two blocks, the S75 keeps the copy in the block its table lists
    first (block 36 before block 31, `first=32`), and the EL71 in the lower block.
