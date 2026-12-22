# The stock firmware's file system: the facts the driver is written from

Facts about the Siemens FFS of the EL71 (SGOLD2 ELKA; firmware v45 in the Ghidra program
`EL71`, v41 in pmb887x-emu) and of the S75 (SGOLD2), with where each came from. The driver's
code refers to these by their number. Everything here was read from decompilation, from flash
dumps and from the emulator's flash trace; nothing was transcribed.

Addresses are in the fullflash as Ghidra loads it (`0xA0000000` is the start of the flash).

## Sources

- **Ghidra**, `/workspace/ghidra-load/ghidra-projects/es89/EL71.rep`, functions:
  - the request state machine: `FFS_ProcessRequestStateMachine` (`a0573ffc`),
    `FFS_ScanAndMountPartition` (`a0573218`), `FFS_FormatBlockHeader` (`a0573094`),
    `FFS_FindBlockWithSpace` (`a05783fc`), `FFS_SelectGcBlock` (`a0578478`),
    `FFS_RecalculateBlockStatistics` (`a05789c8`), FUN_a05727fc (block rewrite, `a05727fc`),
    FUN_a057257c (one flash operation, `a057257c`), FUN_a0573020 (flag rounding, `a0573020`);
  - memman, the layer under it: `memman_*` at `a07fd79c`–`a07fe02c`;
  - the files: `FFS_WriteDirectoryEntry` (`a056afa0`), `FFS_ClearDirectoryEntry`
    (`a056b070`), `FFS_HashFilename` (`a056b194`), `FFS_FindDirectoryEntrySlot`
    (`a056b98c`), `FFS_FindFreeDirectoryEntrySlot` (`a056ba4c`), FUN_a056b214 (lookup by
    name), FUN_a056b424 (path parsing), `FFS_HandleRenameRequest` (`a0569d5c`),
    `FFS_ContinueRename` (`a0569bf4`), FUN_a0567700 (new id), FUN_a056782c (new file);
  - the flag words are a table at `a0820c3c`: `FFFFFFFC`, `FFFFFFF0`, `FFFFFFC0`, `FFFFFF00`.
- **The emulator**: the stock v41 firmware booted in pmb887x-emu over a flash trace
  (`--trace 'FLASH*' --trace-time`), the trace condensed into operations by
  `tools/trace-ops.py` (this repository). Its `rules` mode replays the EL71's program regions
  over the operations: the stock firmware's are without exception.
- **Flash dumps**: the EL71's and the S75's, read with `tools/sieffsimg` and compared entry for
  entry with what node-sie-ffs reads.

## Terms

The stock code calls a record an EEPROM block and its index a FIT entry an "EIT entry". This
document keeps the terms of node-sie-ffs: a **record** (data kept under an id), a **block** (one
erase block; 256 KiB on the EL71, 128 KiB on the S75), the **FIT** (the block's file index
table, an entry per record), the **data area** (the rest of the block), the **header** of a file
or directory, a **part** (the 12-byte record that chains a file's or a directory's records), an
**entry** of a directory.

## Volumes

- **V1.** The phones keep three volumes, each with its own name in its block headers and its own
  piece size, which is in the configuration record 0 (F11):

  | Phone | Volume | Blocks | Block size | Start | Piece |
  |---|---|---|---|---|---|
  | EL71 | `FFS_0` | 71 | 256 KiB | `0xA2840000` | 2048 |
  | EL71 | `FFS_1` | 20 | 256 KiB | `0xA3A00000` | 2048 |
  | EL71 | `FFS_2` | 32 | 256 KiB | `0xA2040000` | 4096 |
  | S75 | `FFS_0` | 222 | 128 KiB | `0xA2000000` (190) and `0xA1C00000` (32) | 2048 |
  | S75 | `FFS_1` | 16 | 128 KiB | `0xA37C0000` | 2048 |
  | S75 | `FFS_2` | 46 | 128 KiB | `0xA39C0000` | 4096 |

  The S75's `FFS_0` is in two runs that are not one behind the other. The driver takes one run
  of blocks; `sieffsimg` reads such a volume through a block map (`SIEFFSIMG_MAP`). *(Flash
  dumps; node-sie-ffs `volume.ts`.)*

## Layout (ELKA)

- **F1. Block.** The last 32 bytes are the block's header: the volume's name in 8 bytes, NUL
  padded (`FFS_0`), the erase counter as a 16-bit word at +8, two zero bytes, the state word at
  +12, then 16 bytes that stay erased. The state is `FFFFFFF0` once formatted, `FFFFFFC0` while
  the block is being reclaimed. A block is of a volume when the 8 bytes are its name and the
  state has its top 6 bits cleared (`state & 0xFFFFFFC0 == 0xFFFFFFC0`). *(Emulator trace: the
  header's programs, state FC then F0; a stock-formatted image; `FFS_FormatBlockHeader`.)*
- **F2. FIT.** The FIT grows down the block in 32-byte slots; the first entry is at
  `block_size - 64` (**the top**), the next right under the previous record's inline slots. An
  entry is 16 bytes at the top of its record's slots: the state word, the id, the size, the
  offset of the record's data area part. The 16 bytes under an entry in its own slot are the
  last 16 bytes of the record when it has inline bytes, and erased otherwise. States:
  `FFFFFFC0` valid, `FFFFFF00` deleted, `FFFFFFFF` free; `FFFFFFFC` and `FFFFFFF0` are the states
  an entry goes through while it is written. *(Trace; a stock image: the entry of record 4 at
  `033742A0` is the top one, its inline bytes under it.)*
- **F3. How much of a record is inline.** A record of up to 512 bytes is all inline. A larger
  one keeps a **head** in the data area and its end inline when its size is not a multiple of
  1 KiB and the remainder is at most 512: the head is then the whole 1 KiB units. Otherwise the
  whole record is in the data area. *(node-sie-ffs `records.ts`; stock images: every record's
  entry and data offsets agree with it.)*
- **F4. Inline bytes** are 16-byte runs in the first 16 bytes of the slots under the entry, cut
  from the record's **end**: each run ends where its slot's first 16 bytes end, so only the
  lowest run is short, right-justified in its slot. With `n` inline bytes and `m = (n + 15) / 16`
  slots, run `s` from the lowest holds the bytes up to `n - 16 (m - s - 1)`; it is at
  `entry - 32 (m - s) + (16 - length)` for the lowest run and at `entry - 32 (m - s)` for the
  others. The second 16 bytes of every slot stay erased. A record of `size` bytes with an
  inline part of `n` bytes takes `(m + 1) * 32` bytes of the FIT. *(Stock images, the trace's
  inline program; `tools/trace-ops.py rules`.)*
- **F5. The data area** holds each record's head, as whole 1 KiB units: a record occupies
  `1024 * ceil(head / 1024)` bytes from its offset, and offsets grow by that. On the EL71 the
  flash programs 1 KiB regions: a region that gets only the first 16 bytes of each 32 is in the
  chip's control mode and may be programmed again; any other program puts a region into its
  object mode, once, from its first byte. The firmware programs each 1 KiB unit whole and at
  once. *(Trace: `PROG 033A2400` of 512 words; FW89 `doc/hw/nor-flash.md`, fact 16.)*
- **F6. Header record**: id, `FFFFFFFF`, next part (`FFFFFFFF` for none), parent id, size, FAT
  time, attributes (16 bits), the name's length in UTF-16 units (16 bits), the name; the record
  is `28 + 2·length` bytes, with no terminator. The stock's RAM copy is `0x134` bytes with a
  129-unit name buffer, and a name is at most 126 units long. *(node-sie-ffs `newsgold.ts`; the
  dumps' headers; FUN_a056b424.)*
- **F7. Part record**: id, the id of the record before it in the chain, the id of the next
  part. A file's first data record is under its header's id + 1, and every part's data record
  under its own id + 1. *(node-sie-ffs; `FFS_FindDirectoryEntrySlot`, which reads a directory
  from `id + 1` and follows `[2]`.)*
- **F8. Directory record**: 256 bytes of 32 entries of 8 bytes: the header's id, then
  `FFFF0000 | hash`. A free entry is `FFFFFFFF FFFFFFFF`, a deleted one has the id 0. A
  directory's records are a chain of parts. *(node-sie-ffs; `FFS_FindFreeDirectoryEntrySlot`
  tests `FFFFFFFF` then `0`.)*
- **F9. Hash**: for each UTF-16 unit `c`, `v = fold(c)`, `sum += table[v & 0x3F] ^ (v << (p &
  7))` with `p` the previous unit's folded value; the result is `sum mod 64567`, or 1 when that
  is 0, and 0. *(node-sie-ffs `hash.ts`, which agrees with `FFS_HashFilename`.)*
- **F10. Ids.** Ids are even and come in pairs, the header's and its first data record's. A
  new one is the first free even id from the last one given out plus 2, on from the beginning
  when the table's end is reached. *(node-sie-ffs `allocatePair`; FUN_a0567700 searches from
  `last + 2` in a bitmap.)*
- **F11. Record 0**, the configuration, is 20 bytes: `0x00000400`, the piece size,
  `0x001A0100`, `0x00A0000C`, `0x0D360080`, the last word `0x80003615` on the volumes of 4096
  byte pieces. *(Every stock dump's six volumes; the stock firmware writes the same after its
  format. A volume whose record 0 differs is taken by the firmware for not initialised.)*
- **F12. The root** is the header of id 10, attributes `0x8010`, name `\`; its directory record
  has id 11. *(Stock images.)*
- **F13. The capacity and the free space** the firmware tells over OBEX. Of the blocks but one,
  each less 32 bytes, a reserve is taken: 4 % of it, or a piece for every block and two more,
  whichever is more but no more than a block; and a file of the largest record (`0x1FFFC`): its
  pieces, each with a part of 12 bytes, and two more, and `0x134` bytes. What is left less the
  parts, 44 bytes (a part and two index entries) per piece and one more, is the capacity. The
  free space is the room the blocks but one leave for records (a block less the 64 bytes of its
  two last index entries on the EL71, less its 32-byte header on the S75), less what the valid
  records take up with their index entries, the reserve and the parts. *(The stock EL71 on its
  dump, in pmb887x-emu: 17,573,880 and 6,435,064; the stock S75: 27,085,295 and 8,747,819. Both
  of 2048 byte pieces; the reckoning is node-sie-ffs's, which gives the same.)*
- **F14. A volume's ids end where its drive's index does.** `FFS_RegisterDrive` sizes each
  drive's id index from the drive table (`FUN_a058c1cc`; ACount × ASize, both 1 × ASize here):
  `0xC400`, `0x3000` and `0x2000` ids for `FFS_0`, `FFS_1` and `FFS_2` on the EL71 v41 and v45,
  `0xFFFA`, `0xC00` and `0x1800` on the S75 v40 (the same table found in its dump: drive letter,
  name, then ACount, ASize and the piece size). The mount looks every valid entry's id up in that
  index (W4), and an id at or past its end stops the phone (`FUN_a0628b48`: exit code 5 in
  `ffs_inst_cbf`, "D:0, A:0, I:1, re:<id>"), at every boot. F10's table is that index: the
  firmware's ids wrap to its beginning. *(Decompilation; in the emulator, the stock EL71 on its
  `FFS_0` with a record of id `0xC4AC`: `ExitCode: 0x0005 FILE: ffs_inst_cbf`. The stock volumes'
  highest ids: `0x2AB8`, `0x35F`, `0x7A5` on the EL71, `0x6CA3`, `0x297`, `0x5E1` on the S75.)*

## Writing a record

- **W1.** `FFS_ProcessRequestStateMachine`, states 9 (a new record) and 0x10 (a record replacing
  another: its bytes are composed from the old record and the new bytes), and the trace, give
  this order of flash operations:
  1. the entry's state word: `FFFFFFFC` (one 16-bit write to the low half of the word, in the
     trace, with `FFFF` to the high half);
  2. the entry's 16 bytes (`FFFFFFFC`, id, size, offset), with `FF` in the rest of the slot;
  3. the state word: `FFFFFFF0`;
  4. the record: its whole 1 KiB units in the data area, one buffered program per unit; then
     its inline bytes, from its first byte to the end of the slot under the entry, in one
     program with `FF` where nothing is written;
  5. the state word: `FFFFFFC0`;
  6. the old record's state word, when there is one: `FFFFFF00`.

  *(The trace of a format followed by file writes, replayed with `tools/trace-ops.py rules`: 0
  programs the chip would refuse.)*
- **W2. How a state word is read.** FUN_a0573020 rounds a state word to the state of the pair
  its highest cleared bit is in (`FFFFFFFE` and `FFFFFFF8` read as `FFFFFFFC` and `FFFFFFF0`,
  `FFFFFFE0` as `FFFFFFC0`, `FFFFFF80` and `FFFFFF30` as `FFFFFF00`); the mount applies it to
  every block header's and entry's state, masks it with `AAAAAAAA`, and writes the rounded word
  back where it differs. So a program of a state that a cut of power stopped half way reads as
  the state it was going to. The mount then repairs, before the volume is used:
  - a block header that is not a formatted header of the volume (erased, `FFFFFFFC`, `0`, or
    another name) is formatted (`FFS_FormatBlockHeader`: erase, state `FFFFFFFC`, the 16 bytes,
    `FFFFFFF0`) with the erase counter half way between the lowest and the highest of the
    volume's formatted blocks;
  - an entry at `FFFFFFFC` is filled with zeros (16 bytes: `FFFFFFFC`, id 0, size 0, offset 0),
    then gets `FFFFFF3C` and `FFFFFF00`: a deleted entry of one slot; an entry at `FFFFFFF0` gets
    `FFFFFF30` and `FFFFFF00`, and keeps what it took of the block. Only the last such entry the
    scan finds is repaired, and only when no block is being reclaimed (then it is the
    reclaim's interrupted move, B4);
  - of two valid records of one id the second found is deleted (W4).
  *(Decompilation of `FFS_ScanAndMountPartition`, `a0573218`, and of FUN_a0573020, `a0573020`.)*
- **W5. What stops the boot.** `eefull_error` restarts the phone unless bit 15 of its second
  argument is set, and the mount passes it clear for these: an entry at `FC` or `F0` with any
  entry under it in its block (`0xb1`), a second id found twice in one mount (`0xb2`), an id
  found twice while a block is being reclaimed (`0xb3`), an entry at `FC` or `F0` in the block
  being reclaimed (`0xb4`), two blocks being reclaimed (`0xb0`), an entry in no known state
  (`0x86`, `0x87` in the block being reclaimed), and an interrupted move whose two records differ
  in size (`0xa4`). A block header in no known state is `0x208` with bit 15 set: it is formatted.
  The phone restarts into the same mount, so each of these is a phone that does not boot.
  *(Decompilation of `eefull_error`, `a05712c0`, and of its calls in `a0573218`. In the emulator,
  the stock EL71 v41 on its dump with a write cut after its entry's F0 and one more file written
  under it: `ExitCode: 0x00B1 FILE: fmexecc ExitString: FFS_0` within 6 s, at every boot; the
  same image with the entry deleted first boots and lists the file. The model of the mount in
  the driver's tests finds nothing to repair on any of the six stock volumes of the EL71's and
  S75's dumps.)*
- **W3. The header is not rewritten for every write.** A file of 3,000,000 bytes pushed over
  OBEX, 1,465 records of data, has its header record written 89 times, about once per 16 pieces,
  and its record beside the header (id + 2) as often; a file of 153,616 bytes twice; a file of
  300 bytes replaced once per replacement (202 for 200). A piece is one record whatever the
  size of the writes that fill it: five operations for one of 2048 bytes in the data area, six
  for one of 12 bytes under its entry. *(The stock EL71's trace in pmb887x-emu.)*

- **W4. Two valid records of one id, at mount: the first found is kept, the other is deleted
  on the flash.** `FFS_ScanAndMountPartition` walks the blocks in the order of the volume's
  block table, the block being reclaimed (header `FFFFFFC0`) last, and each block's FIT from its
  top entry down (`memman_get_previous_eit_entry` starts at the block's end less 0x20), so the
  oldest entry of a block first. For each valid entry it asks the id index (the partition's
  ops `+4`: `memman_index_get_block`, `a0577200`, or `FUN_a0628b48`; both return 0 when the id
  is already there). When the id is new, the entry is put in the index (ops `+0`,
  `memman_index_set_block`, `a05770d0`). When it is already there, the entry being looked at
  gets `FFFFFF00` written to its state word, at once. A second such entry in one mount is
  `eefull_error(0xb2)`. So a cut between W1 steps 5 and 6 is undone at the next boot: the new
  record is deleted and the old one stays. (The plate comment on `memman_index_set_block` in
  the Ghidra program, "a later valid entry replaces an earlier duplicate", is wrong for this
  caller: it is called only after the lookup has failed.) *(Decompilation of `a0573218`:
  the lookup at `a05736e8`, the branch for an id already there at `a05737a4`; the emulator's
  cut images: the firmware read the old record on all four.)*
- **W6. The mount's last check: a block must be able to take another's live records.** When no
  block is being reclaimed, `FFS_ScanAndMountPartition` ends with
  `FFS_RecalculateBlockStatistics` (`a05789c8`), and stops with `eefull_error(0x97)` when it
  returns 1 (FFS partitions: `FLASH_PARTS[].field1_0x4` is 0). For each block the mount has summed
  (`memman_account_eit_entry`): the next free FIT slot, under the lowest entry; the end of the
  data area, the highest record's offset plus its data size (on the S75 its exact size: records
  are packed byte after byte); and what the valid records take
  (`memman_get_entry_storage_size`: FIT slots and data units on the EL71, size + 16 on the
  S75). A block's free room is the next slot's offset less the data's end. The check takes the
  block with the most free room (the first in table order of equal ones), and the block it would
  reclaim next: of the blocks with dead space (used room, the block less its header and the slot
  M2 keeps, differs from what its valid records take), the one whose valid records take least,
  else the least full of the others; the block with the most room is left out unless it holds
  nothing valid. It returns 1 when the first's free room is less than what the second's valid
  records take. The write path makes the same check after accounting a record to the block it
  chose (`FFS_ProcessRequestStateMachine`), and a delete after its accounting (`0x92`).
  *(Decompilation. In the emulator, the stock EL71 on its `FFS_0` filled by the driver before the
  check was kept, then files rewritten and deleted: `ExitCode: 0x0097 FILE: fmexecc ExitString:
  FFS_0` at every boot. The model finds the six stock volumes within it, a whole block free on
  the EL71's.)*

## Choosing and reclaiming blocks

- **B1.** The blocks of a volume are kept in a list ordered by their free space, the fullest
  first. A record goes to the first block of the list with room for it: the fullest block that
  fits, so that the emptier ones stay empty. *(node-sie-ffs `findBlock`;
  `FFS_FindBlockWithSpace` walks `next` from the first block until
  `memman_get_entry_storage_size(size)` fits in the free space; `FFS_RecalculateBlockStatistics`
  keeps the order, and sorts by the erase counter the blocks with no valid record.)*
- **B2.** When no block has room, `FFS_SelectGcBlock` picks the block to reclaim: among the
  blocks that are not the volume's spare, the one with the most free space, the lowest erase
  counter breaking a tie. The spare is the block with the most free space, which is not written
  to while another can be. If no block has room for the record even then, the block whose
  reclaim would make the most room is taken.
- **B3.** A reclaim marks the block's header `FFFFFFC0`, moves every valid record of the block
  to the others, erases the block, writes its header with the erase counter incremented, and
  frees the spare it used. *(node-sie-ffs `records.ts`, whose blocks the stock firmware reads in
  the emulator; `FFS_ScanAndMountPartition` and FUN_a05727fc; a stock image's headers.)*

- **B4. A reclaim a cut of power stopped** is finished after the mount. The mount walks the block
  whose header is `FFFFFFC0` last: its valid records are in the index only where no copy was found
  before (the copies are deleted), and when an entry elsewhere was left at `FC` or `F0`, the
  first valid record of the block is taken to be the one whose move was cut: the mount writes the
  entry whole, copies the record's bytes into it, then `C0` on it and `00` on the old one. The
  reclaim then goes on in the background. *(`a0573218`, `a0573b48`–`a0573f8c`.)*

## Files

- **D1. Rename**, journalled as op 4 (J1): clears the entry in the source directory, writes the
  header as a new record with the new parent and name, then writes the entry in the destination.
  When neither entry exists during a same-directory rename, EL71 v45 restores
  the name in the surviving header on the next boot (J1). This requires an intact
  header and room in the parent. A rename onto a name that is taken is refused. *(`FFS_HandleRenameRequest` `a0569d5c`,
  `FFS_ContinueRename` `a0569bf4`: state `0x52` clears the source entry and writes the header,
  `0x46` writes the destination entry. node-sie-ffs `move()` has another order, and is wrong.)*
- **D2.** A path is at most 127 UTF-16 units long, `\` and `/` separate names, `X:` chooses a
  drive by its letter, `*` and `?` are refused. Names are found by their hash and then
  compared. *(node-sie-ffs `ffs.ts`; FUN_a056b424, FUN_a056b214.)*

- **D3. A directory entry is cleared as `FFS_ClearDirectoryEntry` (`a056b070`) clears it**: the
  hash word's low half (the hash; the high half is `FFFF`) written 0, then the id: the entry is
  `00000000 FFFF0000`. The firmware's free-slot search (`FFS_FindFreeDirectoryEntrySlot`) takes
  the first entry of id `FFFFFFFF` along the directory's chain; else, finding one of id 0, it
  rewrites that directory record with every entry whose hash half is 0 made erased (its id
  `FFFFFFFF`, its hash half `FFFF`: all 8 bytes `FF`) and takes the lowest of them, or slot 0
  when there is none. An entry of id 0 under a live hash
  is not freed, and a new entry then goes over slot 0, which may be taken: an in-place write that
  would set bits, which stops the phone. The driver clears in the same two programs: before,
  it wrote the 8 bytes in one program, the id first, and a cut could leave the second kind.
  *(Decompilation: `a056b070`, `a056ba4c`, `a06284d4`.)* Both clears are programs into the
  directory record where it is: `FUN_a0565974` with 2 bytes at `slot × 8 + 4`, then
  `FUN_a05659d8` at `slot × 8`, each a request to the flash task (`FUN_a04f2e18`) that it
  waits for; no record is written, so clearing the entry needs no free room. *(Ghidra
  /EL71: the calls at `a056b0e8` and `a056b100`; callers of `a056b070` at `a0568f34`,
  `a05698f4`, `a0569cb4`, `a056c7cc`.)*

## The operation journal

- **J1.** Record 1 is the firmware's journal of operations that write more than one record:
  twenty entries of 8 bytes, a 16-bit state, a 16-bit op and a 32-bit id. An operation programs
  its op and id into entry J in place, then the state `3333`; after its last write it programs
  the state 0 and moves to the next entry, or, after entry 19, writes record 1 anew as 160 bytes
  of `FF` and starts again at 0. The ops: 2 a part linked to a directory, 3 mkdir, 4 rename,
  5 create, 6 an open that truncates, 7 rmdir, 8 a file grown over a piece, 9 a file cut short
  over a piece, 10 unlink, 11 a write over a piece's end. Ops 8, 9 and 11 keep their state in
  record 2 (4 or 24 bytes) while they run; record 4 lists, in 25 words, the files open for
  writing (an id written in place at open, zeroed at close). At boot the first entry whose state
  is not 0 is J: at `3333` the operation is rolled back or completed from what is on the flash
  (a create without its entry deletes the header; an unlink whose entry is cleared is finished;
  an interrupted rename as in D1 restores the entry from the current header). Then,
  at every boot, the files of record 4 get the size their data records add up to, record 4 is
  written anew as `FF`, and entry J is ended. Every in-place program here may only clear bits: a
  begin over an entry still at `3333` stops the phone. *(Decompilation: `a0567cb8` begin,
  `a0567d64` end, `a0567848` the boot's scan, `a05693a4` the replay, `a05683fc` the sizes. Stock
  dumps hold record 1 with entries of ops 3, 5, 6, 7, 10 and 11 ended, and ids in record 4.)*
  See `stock-journal.md` for each operation and its replay. The driver does
  not journal its own operations. It can end an existing ELKA op 4 in record 1
  after verifying the recovered file entry, and undo an op 11 not committed yet. Other pending operations
  stay read-only for stock recovery (`differences.md`).

## Formatting

- **M1.** The firmware formats a volume block by block (on an erased region it erases blocks
  0 to 27 first), then writes the records 0, 3, 1 and 4, then the root's header (id 10) and its
  directory record (id 11), in that order: the trace of a format. Record 3 is 8 bytes, a time and
  a 1; records 1 and 4 are written as new records with no data, 160 and 100 bytes of `FF`
  (J1). An earlier reading took a dump of record 1 during a create (twenty entries of op 5, the
  last in progress) for the format's: a volume formatted so made the firmware's first boot replay
  a create of id 188, deleting header 188 when no entry led to it. Without
  records 1, 3 and 4 the firmware builds its root anew over a volume and what was in it is no
  longer listed.
- **M2. A block is never filled to its last slot.** Every block of the stock dumps keeps at least
  one slot between its data area and its lowest entry (0x20 bytes on the EL71, 0x10 on the S75).
  A block the driver filled to its last slot stalls the stock firmware at boot, on both phones:
  it clears a directory entry outside any record and then writes nothing more. *(Emulator runs of
  the stock firmware on volumes the driver had written into.)*

## Not established

- The order of the operations of a reclaim on the flash, operation by operation (the trace of a
  reclaim in the emulator ends where the emulator crashed; see FW89's `doc/emu-gaps/`).
- What the stock firmware does to a directory's deleted entries at boot (the trace shows entries
  cleared at 2.18 s: their id written as 0).
- Whether the stock firmware reclaims a block at boot or only when a write needs room; the
  driver does only the latter. (node-sie-ffs's notes: the ELKA firmware reclaims every block with
  deleted records before it starts; the EL71 erased 7 blocks at boot on a volume the driver had
  written.)
- What the firmware keeps in records 1, 3 and 4, and whether it needs them current: the driver
  writes them once, at a format, and leaves them alone.
