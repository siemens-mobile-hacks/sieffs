# The stock firmware's file system: the facts the driver is written from

Facts about the Siemens FFS of the EL71 (SGOLD2 ELKA, firmware v45 in the Ghidra program
`EL71`, and v41 in pmb887x-emu), with where each came from. The driver's code refers to these by
their number. Everything here was read from decompilation and from the emulator's flash trace;
nothing was transcribed.

Addresses are in the v45 fullflash as Ghidra loads it (`0xA0000000` is the start of the flash).

## Sources

- **Ghidra**, `/workspace/ghidra-load/ghidra-projects/es89/EL71.rep`, functions:
  - the request state machine: `FFS_ProcessRequestStateMachine` (`a0573ffc`),
    `FFS_ScanAndMountPartition` (`a0573218`), `FFS_FormatBlockHeader` (`a0573094`),
    `FFS_FindBlockWithSpace` (`a05783fc`), `FFS_SelectGcBlock` (`a0578478`),
    `FFS_RecalculateBlockStatistics` (`a05789c8`), `FUN_a05727fc` (block rewrite, `a05727fc`),
    `FUN_a057257c` (one flash operation, `a057257c`), `FUN_a0573020` (flag rounding, `a0573020`);
  - memman, the layer under it: `memman_*` at `a07fd79c`–`a07fe02c`;
  - the files: `FFS_WriteDirectoryEntry` (`a056afa0`), `FFS_ClearDirectoryEntry`
    (`a056b070`), `FFS_HashFilename` (`a056b194`), `FFS_FindDirectoryEntrySlot`
    (`a056b98c`), `FFS_FindFreeDirectoryEntrySlot` (`a056ba4c`), `FUN_a056b214` (lookup by
    name), `FUN_a056b424` (path parsing), `FFS_HandleRenameRequest` (`a0569d5c`),
    `FFS_ContinueRename` (`a0569bf4`), `FUN_a0567700` (new id), `FUN_a056782c` (new file);
  - the flag words are a table at `a0820c3c`: `FFFFFFFC`, `FFFFFFF0`, `FFFFFFC0`, `FFFFFF00`.
- **The emulator**: the stock v41 fullflash booted with
  `tools/emu/emu.py start NAME --device siemens-el71 --flash … --trace 'FLASH*' --trace-time`
  (FW89), the trace condensed into operations by `tools/trace-ops.py` (this repository).

## Terms

The stock code calls a record an EEPROM block and its index a FIT entry an "EIT entry". This
document keeps the terms of node-sie-ffs: a **record** (data kept under an id), a **block** (one
erase block of 256 KiB), the **FIT** (the block's file index table, an entry per record), the
**data area** (from the block's start up), the **header** of a file or directory, a **part** (the
12-byte record that chains a file's or a directory's records), an **entry** of a directory.

## Layout (ELKA), as node-sie-ffs reads it and the stock firmware writes it

- **F1. Block.** The last 32 bytes are the block's header: the partition's name in 8 bytes
  (`FFS_0`), the erase counter as a 16-bit word at +8, two zero bytes, the state word at +12,
  then 16 bytes of `FF`. The state is `FFFFFFF0` once formatted. The FIT grows down from
  64 bytes before the block's end, in 32-byte slots. *(Emulator trace: block `03340000`
  rewritten at 21.13 s: `FFS_0`, counter 1, state `FFFFFFFC` then `FFFFFFF0`; node-sie-ffs
  `records.ts`; `FFS_FormatBlockHeader`.)*
- **F2. FIT entry.** 16 bytes in the first 16 bytes of a slot: the state word, the id, the size,
  the offset of the record in the block. The second 16 bytes of the slot are `FF`. States:
  `FFFFFFC0` valid, `FFFFFF00` deleted, `FFFFFFFF` free; `FFFFFFFC` and `FFFFFFF0` are the
  states an entry goes through while it is written. *(Trace; `FFS_ProcessRequestStateMachine`
  states 9 and 0x10; table `a0820c3c`.)*
- **F3. A record of up to 512 bytes is inline**: in the slots under its entry, 16 bytes in the
  first half of each, the end of the record at the end of the 16 bytes of the slot right under
  the entry. A record's byte `i` is at `entry - 32·(s+1) + 16 - (size - 16·s - i)` with
  `s = (size - 1 - i) / 16`. A larger record keeps its first whole 1 KiB units in the data area
  at its offset, and its end, if that is 1 to 512 bytes, inline in the same way. A record is at
  most 4096 bytes. *(node-sie-ffs `records.ts`, `ElkaRecords`; the trace's inline program of
  record 4, 100 bytes, from `033741CC` to `0337429F` under the entry at `033742A0` is what the
  formula gives.)*
- **F4. The data area** holds each record's whole 1 KiB units, each programmed once as a whole.
  *(Trace: record 0x29E1 of 2048 bytes, `PROG 033A2400 512 words`.)*
- **F5. Header record**: id, `FFFFFFFF`, next part (`FFFFFFFF` for none), parent id, size, FAT
  time, attributes (16 bits), the name's length in UTF-16 units (16 bits), the name; the
  record is `28 + 2·length` bytes, with no terminator. The stock's RAM copy is `0x134` bytes
  with a 129-unit name buffer, and a name is at most 126 units long. *(node-sie-ffs
  `newsgold.ts`; 321 headers of the EL71's and 518 of the S75's v40 dumps all of that size,
  0 and 1 of them terminated; `FUN_a056b424`.)*
- **F6. Part record**: id, the id of the record before it in the chain, the id of the next
  part. A file's first data record is under its header's id + 1, and every part's data record
  under its own id + 1. *(node-sie-ffs; `FFS_FindDirectoryEntrySlot`, which reads a directory
  from `id + 1` and follows `[2]`.)*
- **F7. Directory record**: 256 bytes of 32 entries of 8 bytes: the header's id, then
  `FFFF0000 | hash`. A free entry is `FFFFFFFF FFFFFFFF`, a deleted one has the id 0. A
  directory's records are a chain of parts. *(node-sie-ffs; `FFS_FindFreeDirectoryEntrySlot`
  tests `FFFFFFFF` then `0`; the trace's deleted entries: id 0 written, the hash word kept.)*
- **F8. Hash**: for each UTF-16 unit `c`, `v = fold(c)`, `sum += table[v & 0x3F] ^ (v << (p &
  7))` with `p` the previous unit's folded value; the result is `sum mod 64567`, or 1 when that
  is 0, and 0. *(node-sie-ffs `hash.ts`, which agrees with `FFS_HashFilename`.)*
- **F9. Ids** are even and come in pairs, the header's and its first data record's. A new one is
  the first free even id from the last one given out plus 2, on from the beginning when the
  table's end is reached. *(node-sie-ffs `allocatePair`; `FUN_a0567700` searches from
  `last + 2` in a bitmap.)*

## Writing a record

- **W1.** `FFS_ProcessRequestStateMachine`, states 9 (a new record) and 0x10 (a record
  replacing another: its bytes are composed from the old record and the new bytes), and the
  trace, give this order of flash operations:
  1. the entry's state word: `FFFFFFFC` (one 16-bit write to the low half of the word, in the
     trace, with `FFFF` to the high half);
  2. the entry's 16 bytes (`FFFFFFFC`, id, size, offset), with `FF` in the rest of the slot;
  3. the record: its whole 1 KiB units in the data area, one buffered program per unit; its
     inline bytes, from its first byte to the end of the slot under the entry, in one program
     with `FF` where nothing is written;
  4. the state word: `FFFFFFF0`;
  5. the state word: `FFFFFFC0`;
  6. the old record's state word, when there is one: `FFFFFF00`.
  *(Trace at 1.748–1.749 s and 2.218 s.)*
- **W2. Why the states:** `FUN_a0573020` rounds a state word down to an even number of cleared
  bits, which the mount applies to every state it reads: `FFFFFFFC` (2 bits) and `FFFFFFF0`
  (4) are "valid" and `3FFFFFF0` (3, rounding to 2)... so that a write of a state word that
  stops half way is read as the state before it. `FFS_ScanAndMountPartition` also takes
  `AAAAAA80` for the block header's state and `AAAAAA80` for an entry's as states a cut of power
  leaves, and repairs them.
- **W3. A file's records are cut in pieces** whose size is in the configuration record 0
  (2048 bytes on the EL71). *(node-sie-ffs `volume.ts`.)*

## Choosing and reclaiming blocks

- **B1.** The blocks of a partition are kept in a list ordered by their free space, the fullest
  first. A record goes to the first block of the list with room for it: the fullest block that
  fits, so that the emptier ones stay empty. *(node-sie-ffs `findBlock`; `FFS_FindBlockWithSpace`
  walks `next` from the first block until `memman_get_entry_storage_size(size)` fits in the
  free space; `FFS_RecalculateBlockStatistics` keeps the order, and sorts by the erase
  counter the blocks with no valid record.)*
- **B2.** When no block has room, `FFS_SelectGcBlock` picks the block to reclaim: among the
  blocks that are not the partition's spare, the one with the most free space, the lowest erase
  counter breaking a tie. The spare is the block with the most free space, which is not written
  to while another can be. If no block has room for the record even then, the block whose
  reclaim would make the most room is taken.
- **B3.** A reclaim moves every valid record of the block to the others, marks the rest deleted,
  erases the block, writes its header with the erase counter incremented, and frees the spare
  it used. *(node-sie-ffs `records.ts`, whose blocks the stock firmware reads in the emulator;
  `FFS_ScanAndMountPartition` and `FUN_a05727fc`; the trace of section "A reclaim".)*

## Files

- **D1. Rename** writes the header as a new record with the new parent and name, then the
  entry in the destination directory, then clears the entry in the source. *(node-sie-ffs
  `move()`; `FFS_HandleRenameRequest`, `FFS_ContinueRename`: state `0x46` writes the entry,
  state `0x52` clears the old one.)*
- **D2.** A path is at most 127 UTF-16 units long, `\` and `/` separate names, `X:` chooses a
  drive by its letter, `*` and `?` are refused. Names are found by their hash and then
  compared. *(node-sie-ffs `ffs.ts`; `FUN_a056b424`, `FUN_a056b214`.)*

## Not established

- The order of the operations of a reclaim on the flash (the trace of section "A reclaim" is
  cut where the emulator was stopped); whether the whole tail of a block is programmed at once.
- What the stock firmware does to a directory's deleted entries at boot (the trace shows entries
  cleared at 2.18 s: their id written as 0).
- Which record the firmware writes at 2.47 s (`0006FFFF 000029FA` at `033762C8`).

## A reclaim, in the emulator

*(To be completed from the longer trace.)*
