# sieffs code review

Scope: `src/`, `include/sieffs.h`, checked against `doc/stock-ffs.md`, `doc/stock-journal.md` and
`doc/differences.md`. Both suites pass on the reviewed tree (`make test`: 180,265 checks;
`make bbtest`: 190,436 checks). Every finding marked "reproduced" was run as a small program
against the library sources with ASan/UBSan, over `tests/nor_sim.c` with a thin fault wrapper (a
program that fails on its n-th call, a block whose erase always fails). The programs are in
`/tmp/claude-1000/s/301934866137/scratchpad/` (`r1_chunk.c` … `r10_gap.c`, `p1_place.c`,
`p2_byname.c`, harness `common.h`, `build.sh NAME` to build one); that directory is scratch
space and may be gone later.

Summary: 2 high, 5 medium and 8 low correctness findings; 3 low performance findings.

## Status (fixed after the review)

Every finding is fixed or documented, each with a check that fails on the code as the review
found it (the tests built against the reviewed commit's sources) and passes now; where a test
stops at an earlier check, the later ones were run with checks that do not stop.

| id | test | fix |
|---|---|---|
| C1 | empty | a volume whose record 0 gives larger pieces than `cfg.chunk_size` does not mount (`SIEFFS_ERR_OVERFLOW`); `cfg.chunk_size` is documented as the buffers' size, and what a format of a never formatted volume writes |
| C2 | rename_full, bad_block | a repair that fails does not fail the mount: a block that does not format stays out, entries not mended are found by the headers' names. A resumed reclaim that does not finish leaves the volume read only (found by t20: a fuzzed block whose free room is not erased) |
| C3 | rename_full | a refused destination entry writes the old header back |
| C4 | bad_block, t23 | a block whose erase fails leaves `nformatted` and the capacity; its header's state goes to 0, so that no mount takes its records and each tries to format it; a format leaves it out while two blocks are left. t23's oracle (a format fails on such a block) changed with it |
| C5 | torn_header | a block not at `F0`/`C0` whose name has every bit of the volume's is formatted |
| C6 | rec4 | the mount gives each file record 4 lists the size its data records add up to (op 1) and does not cut its chain |
| C7 | handles2 | a reader takes size and chain from the header at every read and at `SEEK_END` |
| C8 | edges | `st_writable` and `statvfs` check for a mounted volume |
| C9 | handles2 | opening a writer again without a close closes it first |
| C10 | edges | an `F0` entry of a size no record has makes the volume read only |
| C11 | handles2 | unmount returns `SIEFFS_ERR_ROFS` when a read-only volume's writer held unwritten data |
| C12 | - | documented (`sieffs.h`, `differences.md`): the pieces written stay, the position does not move, the same call again writes the same bytes. The black-box model takes a write as all or nothing, which a short count would break |
| C13 | edges | the ancestor walk is bounded by the path depth: `SIEFFS_ERR_IO`; undone, the test hangs |
| C14 | edges | ELKA: the data offset is checked without a wrap and for 1 KiB alignment; a patch that reaches a record's data area is refused, as the EL71's data regions take one program |
| C15 | edges | each field is held to its range |
| P1 | review2_cost | a read-only mount with nothing to mend turns the fallback off |
| P2 | - | `differences.md` corrected: the pieces in between are written as zeros |
| P3 | review2_cost | a truncation that cuts the waiting piece away drops it unwritten |

Found while fixing:
- **N1** (t3 seed 3004): a truncation whose read of a part to delete was refused returned OK and
  left the rest of the chain with nothing leading to it. It now returns `SIEFFS_ERR_IO`; the
  records stay until the next mount, as after a refused program (documented, and the black-box
  model takes it after a refused read too).

---

## Correctness

### C1. [High] Piece buffer overflow when the volume's piece size is larger than `cfg.chunk_size`

- **Where:** `src/sieffs_api.c:24-26` (`sieffs_piece_size()` sizes the buffer from the caller's
  value), `src/sieffs_api.c:132-138` (the mount replaces `vol->chunk_size` with record 0's piece
  size). The buffer is then indexed with `vol->chunk_size`: `src/sieffs_object.c:1102`
  (`file->piece[vol->chunk_size + ...]`), `:802-820` (`put_piece`), `:818`, `:967`.
- **What's wrong:** the README and the header tell the caller to allocate
  `sieffs_piece_size(cfg.chunk_size)` bytes, and `cfg.chunk_size` is only "the volume's piece size
  when there is no record 0". A volume whose record 0 says 4096 (EL71 `FFS_2`, S75 `FFS_2`)
  mounted with the usual 2048 makes the driver use 2 × 4096 bytes of a 2 × 2048 buffer. The
  caller has no API to learn the real piece size before the mount (only the internal
  `vol->chunk_size` field). `sieffs_format()` also keeps record 0's old piece size, not
  `cfg.chunk_size`, so reformatting does not change it.
- **Failure scenario:** a port mounts all three partitions with `chunk_size = 2048` and buffers
  from `sieffs_piece_size(2048)`. The first write to `FFS_2` writes pending bytes from offset
  4096 of a 4096-byte buffer: a heap or stack overrun on the phone.
- **Confirmed:** reproduced (`r1_chunk.c`): ASan `heap-buffer-overflow ... WRITE of size 1 ... 0
  bytes after 4096-byte region` at `sieffs_object.c:1102`.
- **Fix:** either refuse at the mount when record 0's piece size exceeds `cfg.chunk_size`
  (`SIEFFS_ERR_OVERFLOW`), or add `sieffs_open()` with a buffer-size argument, or export
  `sieffs_volume_piece_size(vol)` and check the buffer against it. Make `sieffs_format()` write
  `cfg.chunk_size`, or document that it keeps the old value. The black-box env does not catch
  this because `ENV_PIECE` is always `2*4096+64`; add a test with an exact-size buffer.

### C2. [High] A mount whose repair or mend write fails returns an error: the volume no longer mounts read-write

- **Where:** `src/sieffs_api.c:161-173`. Errors from `st_repair_blocks()` (block formats, the
  resumed reclaim) and from `obj_check()` (`src/sieffs_object.c:1502-1509` `check_entries`,
  `:1622-1633`) are returned from `sieffs_mount()` as they are.
- **What's wrong:** the mount's writes are best-effort repairs, but any failure among them, even
  `SIEFFS_ERR_NOSPC`, fails the whole mount, at every boot. A `cfg.readonly` mount still works,
  but nothing can then be deleted to make room, so the only way back is `sieffs_format()`.
- **Failure scenario 1 (full volume, reproduced):** the volume is full and `/Y`'s record of
  entries has no free slot. `sieffs_rename("/X/f", "/Y/g")` writes the new header, then
  `dir_add` → `dir_grow` is refused (`NOSPC`), and the rename returns `-8`. At the next boot
  `obj_check` tries to add the missing entry to `/Y`, gets `NOSPC` again, and `sieffs_mount()`
  returns `-8`. It does so on every boot. A power cut at the same point of the rename gives the
  same result.
- **Failure scenario 2 (worn block, reproduced):** one block's erase starts failing. The next
  reclaim of it fails: the block keeps its header at C0 ("being reclaimed"), and
  `format_block_as` gives up. From then on every mount runs `st_repair_blocks` → `reclaim` →
  erase → `SIEFFS_ERR_IO`, and `sieffs_mount()` returns `-1`. One bad block makes the volume
  unmountable read-write.
- **Confirmed:** reproduced (`r2_rename.c`: `rename -8`, `mount again: -8`, `mount read only:
  0`; `r3_erase.c`: `gc: -1`, `mount with the bad block: -1`, `mount read only: 0`).
- **Fix:** a failed repair or mend should leave the volume mounted, either read-only (with
  `vol->readonly = 1` and an error recorded for the caller to inspect) or writable with the
  item left for later. Only `SIEFFS_ERR_IO` from reads should be fatal to the mount. For the
  rename case also see C3. For bad blocks also see C4.

### C3. [Medium] A rename that fails is not rolled back: the file shows up under a path nobody asked for

- **Where:** `src/sieffs_api.c:493-507`.
- **What's wrong:** the header is rewritten with the new parent and name before the destination
  entry. When `dir_add` then fails (no room for a record of entries, index full, I/O), the
  function returns the error with the new header in place, and only sets `by_name`.
  differences.md describes this state for a power cut, where nothing else can be done. After an
  error the driver still has power and could undo it.
- **Failure scenario:** `rename("/X/f", "/Y/g")` returns `NOSPC`. Afterwards `/X/f` is NOENT,
  `/Y/g` is NOENT, and `/X/g` exists: `readdir("/X")` lists `g`. The caller was told the rename
  failed, but neither the old nor the new path works. The next mount moves the entry to `/Y`, or
  fails (C2).
- **Confirmed:** reproduced (`r2_rename.c`: `stat /X/f -3, /Y/g -3, /X/g 0`).
- **Fix:** on a `dir_add` failure, write the header back with the old parent and name. The
  write reserve already keeps room for two headers. Or check for room for the new entry (a free
  slot, a cleared one, or room for 256 + 12 bytes and two ids) before the first write.

### C4. [Medium] A block whose erase fails is dropped but still counted; a format stops at the first one

- **Where:** `src/sieffs_store.c:718-760` (`format_block_as`: `b->flags = 0` on failure, but
  `vol->nformatted`, `vol->capacity` and `vol->capacity_usable` stay as they were);
  `src/sieffs_store.c:919-925`; `src/sieffs_store.c:1403-1406` (`st_format_all` stops at the first
  failure and sets `nformatted = 0`).
- **What's wrong:** after a failed erase the block takes no writes, but the space limits still
  count it, so the driver plans with one block of capacity it no longer has. The block also keeps
  its C0 header on the flash, which leads to C2 at the next mount. `sieffs_format()` cannot get
  past one bad block, so a volume with one worn block cannot be formatted either.
- **Failure scenario:** in `r3_erase.c`, after the failed reclaim, block 0 has `flags 0` while
  `nformatted 8` and `capacity_usable 458240` are unchanged. Writes are then admitted against
  room that only exists if the bad block takes records.
- **Confirmed:** reproduced (`r3_erase.c`). The format case is from reading the code.
- **Fix:** when a block leaves use, subtract it from `nformatted`, `capacity` and
  `capacity_usable`. Keep a "bad" flag so that neither the mount nor `st_gc` tries it again in this
  session. At the mount, take a C0 block whose erase fails as lost and mount without it. Let
  `st_format_all` skip a block it cannot erase, as long as enough blocks remain.

### C5. [Medium] A power cut inside a block header's program loses the block for good

- **Where:** `src/sieffs_store.c:561-571` (`st_scan`), `src/sieffs_store.c:686-703`
  (`header_write`: state FC, then the 16 bytes, then F0).
- **What's wrong:** a block whose header state is not F0 or C0 is formatted at the mount only
  when its name is exactly the volume's or all `FF`. A cut in the 16-byte program (the name
  programmed word by word) leaves a name such as `"FFS_" FF FF FF FF` under state FC. That block
  is taken for "another volume's block" and left alone at every mount. The same happens after a
  partial erase that sets some of the name's 0 bits. The stock firmware formats it (W2: "another
  name ... is formatted"). differences.md documents leaving other names alone, because the run
  given to the driver may be wrong. That choice is wrong for this case: a header at state FC
  is a format in progress, not another volume's live block (a live one is at F0 or C0), so it
  can be formatted without touching any data.
- **Failure scenario:** each power cut that lands in a reclaim's or the mount's
  `format_block_as` header program removes one block from the volume permanently. The lost
  capacity adds up over the phone's life, and it can cost the volume its only empty block.
- **Confirmed:** reproduced (`r4_hdr.c`: `block 3 flags 0, nformatted 7` on every mount, no
  erase).
- **Fix:** in `st_scan`, mark `SIEFFS_BF_FORMAT` a block whose state rounds to FC (or is free)
  and whose name bytes each satisfy `(b & want[i]) == want[i]` (on their way to the volume's
  name, or partly erased from it). Blocks at F0 or C0 with another name stay untouched.

### C6. [Medium] The driver's mount cuts files the stock firmware's next boot would keep (record 4 is ignored)

- **Where:** `src/sieffs_object.c:1331-1343` (`journal_busy` looks at record 1 only),
  `src/sieffs_object.c:1621-1626` (`end_chain` cuts every chain that runs past its header's size).
- **What's wrong:** the firmware writes a file's header only every ~16 pieces (W3) and lists the
  file in record 4 while it is open for writing. At every boot its op 1 gives each file in record
  4 the size that its data records add up to (`stock-journal.md` §4, op 1). The driver's
  `obj_check` does the opposite: the chain is cut back to the header's size and the pieces after
  it are deleted. The journal is idle between writes, so `journal_busy` does not stop it.
  differences.md promises that the mount repairs "as the stock firmware's boot does, so that
  both take the same records". Here they keep different data.
- **Failure scenario:** the phone (stock firmware) is recording to a file and the battery dies.
  FW89 boots first and mounts with sieffs: the last up to ~15 pieces (about 30 KiB) of the
  recording are deleted. The stock firmware would have kept them.
- **Confirmed:** reproduced (`r6_rec4.c`: on an image with record 4 listing the file, the header
  says 6144 bytes and the chain holds 14336. The firmware's op 1 would give 14336; the driver's
  mount mends it to 6144.)
- **Fix:** read record 4 in `obj_check`. For each listed id, set the header's size to the sum of
  its chain's data records (as op 1 does) instead of calling `end_chain`, or leave those files
  alone. Do not rewrite record 4 (the firmware resets it itself).

### C7. [Medium] Read handles keep the chain head and size from open: after another handle truncates, reads return zeros or another file's data

- **Where:** `src/sieffs_object.c:931-934` (`hdr.next = file->next`; `file->size` from open),
  `:895-918`.
- **What's wrong:** a reader's `next` and `size` are never refreshed from the header. If a writer
  truncates the file or rewrites it with `O_TRUNC`, the reader goes on with the old size. The
  freed part ids read as missing (zeros, no error). Once ids wrap (`id_limit`: 0xC00 ids on the
  S75's `FFS_1`), they can belong to another file, and the reader returns that file's bytes as
  this file's.
- **Failure scenario:** a viewer has `/a` open. Settings rewrite `/a` with `O_TRUNC`, and later
  files reuse the freed ids. The viewer's next read of `/a` returns `/b`'s bytes with a success
  code.
- **Confirmed:** reproduced (`r7_reader.c`, `id_limit = 40`: the reader of `/a` read piece 1 as
  `'B'`, `/b`'s byte).
- **Fix:** for readers, take `next` and `size` from the header that `file_hdr()` reads on every
  call. Clamp reads to the header's size, and drop the walk when `vol->cuts` changed (already done
  for the walk, not for `next`). Or keep a per-file "truncated" generation that open handles
  check.

### C8. [Low] Path calls on an unmounted volume dereference NULL

- **Where:** `src/sieffs_api.c:194` (`unmount` sets `vol->flash = NULL` but leaves `nformatted`
  and `readonly`). `src/sieffs_store.c:1066-1068` (`st_writable`) does not check `flash`, and
  neither do `sieffs_unlink`, `mkdir`, `rmdir`, `rename`, `set_time`, `set_attr`, `gc` and
  `statvfs` (`:656-658`).
- **Failure scenario:** a port calls `sieffs_mkdir()` after `sieffs_unmount()` (for example, on a
  shutdown race): SIGSEGV. `sieffs_stat`, `open` and `opendir` check `vol->flash` and return
  `INVAL`.
- **Confirmed:** reproduced (`r5_unmounted.c`: mkdir, unlink, rename, gc, statvfs and set_time
  crash with signal 11; stat returns -2).
- **Fix:** make `st_writable()` (and `statvfs`/`gc`) return `SIEFFS_ERR_INVAL` when
  `!vol || !vol->flash`, or clear `nformatted` at unmount.

### C9. [Low] Reopening a writer handle for reading leaves it in the writer table

- **Where:** `src/sieffs_api.c:343` (`writer_add` runs only for writing opens, and it is the
  only place that removes a handle reopened without a close); `:382-385` (`close` removes only
  writers).
- **What's wrong:** a writing handle reopened read-only on another file stays in `writers[]` and
  now names the new file's id. Its waiting bytes are dropped without a word. The new file cannot
  be opened for writing (`BUSY`) until unmount, even after the handle is closed. `unmount` then
  calls `obj_close` on a reader and returns `SIEFFS_ERR_INVAL`. The writing-reopen case is
  handled on purpose, so this looks like an oversight.
- **Confirmed:** reproduced (`r8_reopen.c`: `/a` lost its 6 waiting bytes; `/b` stays `-14`
  after the reader's close; `unmount: -2`).
- **Fix:** in `sieffs_open`, if `file` is in `writers[]`, flush or drop it and remove it
  whatever the new mode. Or refuse `sieffs_open` on a handle with `open == 1`.

### C10. [Low] An entry at F0 with an out-of-range size is neither repaired nor taken as damage; the next record is programmed over it

- **Where:** `src/sieffs_store.c:460-464` (`scan_block`: `if (!size_ok(...)) break;`);
  `src/sieffs_store.c:892-896` (`reclaim` stops at it the same way and then erases the block).
- **What's wrong:** the walk of the block stops without setting `damaged`, so `fit_next` points
  at the F0 entry and the volume mounts writable. The next `st_write_record` programs FC over F0
  (setting bits: refused by the simulator, an AND on real NOR that leaves a corrupt entry). A
  reclaim of the block stops at the same entry and erases any valid records below it. This needs
  corrupt flash.
- **Confirmed:** reproduced (`r9_f0.c`: `repairs 0`, `readonly 0`, the first put fails with the
  simulator's "program sets a bit at 0xfa40: f0 -> fc").
- **Fix:** treat it like `!entry_in_block`: `damaged = 1` (the volume read-only), as the
  firmware's 0x86 would.

### C11. [Low] `sieffs_unmount()` on a volume that went read-only drops the writers' waiting bytes and returns OK

- **Where:** `src/sieffs_api.c:187-191`.
- **What's wrong:** when an I/O error has set `vol->readonly` during the session, unmount skips
  `obj_close` for every writer and returns `SIEFFS_OK`. Bytes that `sieffs_write()` accepted (they
  wait in the buffer, W3) are lost without an error. `sieffs_close()` would have returned
  `SIEFFS_ERR_ROFS`.
- **Confirmed:** reasoning only.
- **Fix:** return `SIEFFS_ERR_ROFS` (or `IO`) from unmount when a writer had `pend_len`, `dirty`
  or `unlisted` set and was not flushed.

### C12. [Low] A write that fails after some pieces leaves them on the flash but reports none of them

- **Where:** `src/sieffs_object.c:1124-1131`.
- **What's wrong:** when `put_piece` fails on a later piece, the earlier pieces are written and
  `file->size` covers them, but `file->pos` is not advanced and the call returns only the error.
  The caller cannot tell how much went in, and a retry from its own position rewrites it.
  `truncate` growth has the same shape (t15 already notes "truncate to 2 GiB - 1 returns NOSPC,
  /f is 294912 bytes").
- **Confirmed:** reasoning only, plus the t15 output.
- **Fix:** return the byte count written when `written > 0` (a short write) and advance `pos` by
  it, or document that the position is unspecified after an error.

### C13. [Low] `sieffs_rename`'s ancestor walk has no bound

- **Where:** `src/sieffs_api.c:461-468`.
- **What's wrong:** the walk up from the destination stops only at the root, at a header that
  does not read, or at a self-parent. Two directories that name each other as parent (corrupt
  flash, or another implementation's bug) make `sieffs_rename` loop forever. `resolve()` bounds
  depth at 64, but this loop does not.
- **Confirmed:** reasoning only.
- **Fix:** bound the walk (64, as `resolve`, or the index size) and return `SIEFFS_ERR_IO`.

### C14. [Low] Two unsigned wraps in record bounds

- **Where:** `src/sieffs_store.c:149` (`entry_in_block`, ELKA): `fit - st_fit_size + ELKA_UNIT -
  e->data` wraps when `e->data` lies between the record's lowest slot and `fit`, and the check
  then passes. A corrupt entry with data overlapping its own FIT is accepted (the data offset is
  not checked for 1 KiB alignment either, so later object-mode programs can be misaligned).
  `src/sieffs_store.c:1375-1377` (`st_patch_record`): `o = off - head` wraps for a patch that
  starts in the data area and ends inline. No caller does this today (patches only touch records
  of at most 280 bytes), but `st_read_record` handles the straddle and this function does not.
- **Confirmed:** reasoning only.
- **Fix:** check `e->data + data_size <= fit - st_fit_size + ELKA_UNIT` without subtracting, and
  `e->data % ELKA_REGION == 0` when the head is not 0. In `st_patch_record`, split a straddling
  patch as `st_read_record` does, or refuse it.

### C15. [Low] `sieffs_fat_time()` does not range-check its fields

- **Where:** `src/sieffs_api.c:28-35`.
- **What's wrong:** only the year is clamped. A month above 15, a day above 31, an hour above 31
  or a minute above 63 spills into the field above it (t15 prints `0020c79e` for one such call).
  Such a time is stamped into headers that the firmware then shows.
- **Confirmed:** reasoning plus the t15 output.
- **Fix:** clamp or reject each field (`month` 1-12, `day` 1-31, `hour` < 24, `min` < 60,
  `sec` < 60).

---

## Performance

### P1. [Low] The by-name fallback stays on for whole sessions: every lookup miss reads every header of the directory

- **Where:** `src/sieffs_object.c:306-312` (`dir_find`), `:1602-1604` (`obj_check` sets
  `by_name = 1` and returns early while the firmware's journal is busy). `src/sieffs_api.c:505-506`
  (any failed rename). Read-only mounts never clear it.
- **What's wrong:** while `by_name` is set, every name not found by its hash is searched again
  by reading the header of every entry. Every create and `O_CREAT` open is such a miss
  (`name_free`). The flag is meant to cover a cut rename until the mount mends it, but it stays on
  until the next mount even when nothing needs it. On a `cfg.readonly` mount, or one whose
  journal was busy, that is the whole session.
- **Measured:** `p2_byname.c`, a directory of 300 files: `stat` of a missing name takes 221 flash
  reads with `by_name` off and 1,909 with it on. A present name costs 136 either way.
- **Fix:** keep a count of what still needs the fallback (set by a failed rename, cleared once
  the entries are mended). Or limit the fallback to the one directory and name involved: keep the
  failed rename's header id and look only for it.

### P2. [Low] A write past the end writes every piece in between; differences.md says it does not

- **Where:** `src/sieffs_object.c:1014-1025` (`grow` writes zero pieces); `doc/differences.md`
  ("A write past the end writes only the pieces it reaches; the pieces in between are never
  written and read as zeros").
- **What's wrong:** the code writes each gap piece as a full zero record, plus its part. That is
  needed if the chain must have a part per piece, but the document says otherwise, and the cost
  is large.
- **Measured:** `r10_gap.c`: one byte written at 200 KiB into an empty file writes 202 records
  (1,210 programs, 216,000 bytes of records).
- **Fix:** correct the document. If wear matters, write the gap's parts with no data records:
  the driver already reads a missing data record as zeros, and the firmware's op 1 counts a
  missing record as 0. The firmware's read of such a chain would have to be checked in the
  emulator first.

### P3. [Low] `sieffs_truncate` writes the waiting piece before cutting it away

- **Where:** `src/sieffs_object.c:1308-1314`.
- **What's wrong:** truncating below the waiting bytes first flushes them as a full piece record
  (5 programs on ELKA plus a header), then `shrink` rewrites or deletes that same record.
- **Confirmed:** reasoning only.
- **Fix:** when `size <= pend_piece * chunk_size + pend_off`, drop the waiting bytes
  (`pend_len = 0`) before the flush; when the cut falls inside them, shorten `pend_len`.

---

## Checked and found sound

- **Record write order (W1)** and its failure handling in `st_write_record`: the state, entry, F0,
  data, C0 and old-delete order; the retire of a slot left at FC or F0 by a refused program; the
  case where C0 reads complete after a torn program; a refused step 6 deleting the new record
  instead. Torn state words round as W2 says (`state_round`, checked against every
  partial-program pattern from FC, F0, C0 and 00).
- **The index:** open addressing with backward-shift deletion (`index_remove`), including the
  walk in `format_block_as` that removes while it iterates (entries only move into holes at or
  after the cursor). The ELKA/SGOLD2 encodings fit under the REACHED/EXPANDED bits for up to
  1024 blocks of the allowed sizes. `slot_of` is defined for every `n >= 2` that `check_config`
  admits.
- **Scratch staging:** a record composed in the scratch is copied to `SCRATCH_IN` before a
  placement that may reclaim. The reclaim's own records use `SCRATCH_REC` and the inline/odd-tail
  image uses `SCRATCH_IMAGE`, without overlap. The odd-tail image fits for SGOLD2 records up to
  `REC_MAX`.
- **ELKA region rules:** `fits()` keeps the next FIT slot free (M2), and data ends on a 1 KiB
  boundary, so a data program never lands in a region holding FIT slots. Patches only touch
  inline records (dir records, parts, headers).
- **Torn chain links and entries:** `fix_link`'s `(next & id) == id` is the right test for a link
  programmed from `FFFFFFFF` part way. Directory clears go hash first, then id (D3). A torn new
  entry cannot read as a valid id (`<= 0xFFFE` needs both halves programmed).
- **W6 reasoning:** `fits()` on ELKA is exactly "firmware free room >= record cost". On SGOLD2 it
  is stricter by the even-start padding (1 byte per odd record), which `capacity_usable`'s
  block of margin covers.
- **The pending-piece (W3) bookkeeping** in `sieffs_write`, `flush_piece` and `sieffs_read`
  (`pend_off`/`pend_len` stay within the second half of the buffer; `pend_old` masks old bytes
  past the old size), and `O_TRUNC` with same-size single-piece rewrites.
- **Integer limits:** the 2 GiB checks in `write`/`seek`; `capacity`/`statvfs` products stay
  under 2^32 for the largest admitted geometry; name conversion bounds in `nm_from_utf8_n` and
  `nm_to_utf8`; path length and depth in `resolve`.
- **CPU cost of placement** (`place`/`fw_room_kept`, O(n) per record and O(n^2) only when the
  fullest block fails the W6 check). Measured with `SIEFFS_COUNT_WORK` (`p1_place.c`, 222 blocks
  of 128 KiB, 97 % full, 3,000 file rewrites): 27k counted steps per whole-file rewrite on
  average, 90k at worst, against ~500 flash programs per rewrite. Not a bottleneck.
- **Write amplification at high fill** is what greedy reclaim gives at that fill (32 blocks at
  97 %: about one erase per 10 KB rewrite). It is inherent in letting the driver fill to
  `capacity_usable`, not a defect. `statvfs` reports less free space than the driver will
  accept, which keeps OBEX clients further from that point.
