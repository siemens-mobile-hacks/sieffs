# sieffs code review (2026-12-10)

Scope: `src/*.c`, `src/sieffs_internal.h`, `include/sieffs.h`, `tools/sieffsimg.c`, the tests' helpers,
`tests/nor_sim.c`, the "perf" group, against `README.md`, `doc/stock-ffs.md`, `doc/differences.md` and
`doc/stock-journal.md` (§0–2). Working tree as of commit 477bc53 plus the uncommitted perf/WORK changes.

Every "confirmed" finding was reproduced on a copy of the sources in the scratchpad
(`/tmp/claude-1000/s/301934866137/scratchpad/review/`: `exp.c`, `gap2.c`, `mh.c`, `wa.c`, `mnt.c`,
`py/*.py`). These are built with the driver and `tests/nor_sim.c`, with ASan/UBSan unless noted.
Line numbers are the working tree's.

## Summary

| id | severity | finding | where | confirmed |
|---|---|---|---|---|
| H1 | high | `sieffs_truncate()` to a shorter size after a write whose last piece is still pending uses a stale header: the chain is cut off, data lost, EIO | sieffs_object.c:982–1011 | yes |
| H2 | high | A write that creates a record with a new id when the index is full writes the record first. From then on the volume does not mount (`SIEFFS_ERR_OVERFLOW`) | sieffs_store.c:1016–1075, sieffs_api.c:107 | yes |
| H3 | high | The mount's `obj_check` deletes every file under a directory whose record of entries (or a part of it) cannot be read | sieffs_object.c:1167, 1044, 203 | yes |
| M1 | medium | Case folding is broken for U+FF21–FF3A (a run stored in `int16_t`): hashes differ from the firmware's. The mount then rewrites firmware entries of such names with the wrong hash | sieffs_name.c:132, name_tables.c:21/132 | yes |
| M2 | medium | On stock S75 volumes (records packed byte by byte) the driver starts records, and patches entries, at odd addresses. A word-only port refuses them, and the block stays unwritable (M3) | sieffs_store.c:440–443, 1034, 1117 | yes (nor_sim); real port unconfirmed |
| M3 | medium | A failed program inside a record write, or a failed reclaim, leaves RAM out of step with the flash. Every later write to that block fails; a reclaim header stays C0 on a block the driver reuses | sieffs_store.c:1036–1062, 784–799 | yes |
| M4 | medium | A write that starts a whole piece or more past the file's last piece fails with EIO (documented as supported). The walk looks up `ID_NONE`, which the index "finds" in an empty slot | sieffs_object.c:885–896, sieffs_store.c:189 | yes |
| M5 | medium | Bytes past the header's size (left by a cut mid-write or mid-shrink) come back, instead of zeros, when the file is grown | sieffs_object.c:658–662 | yes |
| M6 | medium | Directories never reuse deleted entries: one 256-byte record and a part per 32 creates, for ever; lookups and ids grow with the history | sieffs_object.c:288–357 | yes |
| M7 | medium | Two write handles on one file: the second handle's flush or close writes its stale size and chain, and the first handle's data is lost | sieffs_object.c:936–948 | yes |
| P1 | perf | `dir_find` falls back to reading every header of the directory whenever a name is not found by hash: on every create (twice) and every miss | sieffs_object.c:280–284 | yes |
| P2 | perf | `format_block_as` probes all 65,536 ids on every erase, about half of the driver's CPU work on a busy volume | sieffs_store.c:676–680 | yes |
| P3 | perf | `sieffs_readdir` re-reads the whole 256-byte entry record for every entry | sieffs_api.c:493 | yes |
| P4 | perf | `obj_check` is about 65 % of the mount's flash reads on a clean volume: headers and directories read twice, parts read as failed headers | sieffs_object.c:1128–1174 | yes |
| P5 | perf | A new file's header is written twice (create, then close): three records for a small file where two would do | sieffs_object.c:456, 945 | yes |
| P6 | perf | `obj_new_id` checks ids with `st_locate` (2 flash reads per used id) and may scan 0x8000 tries | sieffs_object.c:75–87 | by trace |
| L1 | low | `sieffs_open()` for writing without `O_CREAT`/`O_TRUNC` accepts a NULL piece buffer, and the next write crashes | sieffs_api.c:239 | yes |
| L2 | low | Unchecked additions in `entry_in_block` let a corrupt entry with `data` near 2^32 pass as valid | sieffs_store.c:129–130 | by trace |
| L3 | low | `dir_next` follows a directory's part chain without a bound: a cyclic chain (corruption) hangs lookups and the mount | sieffs_object.c:200–213 | by trace |
| L4 | low | Replacing a record with a larger one skips the `capacity_usable` check | sieffs_store.c:1016 | by trace |
| L5 | low | `fw_counts` counts a block of another name in the run as an empty block of the volume, which voids the W6 check | sieffs_store.c:813–816 | by trace |
| L6 | low | UTF-8 lead bytes F5–F7 are accepted: code points above U+10FFFF become invalid surrogate units | sieffs_name.c:49–72 | by trace |

## Status (fixed after the review)

Every finding is fixed, each with a test group that fails on the code as the review found it
(built against commit 20a4dc6's sources) and passes now; where a group stops at an earlier
check, the later step was checked by undoing its fix alone.

| id | test group | fix |
|---|---|---|
| H1 | trunc | truncate flushes whatever the handle has first and reads the header again; shrink finds the chain's cut before it writes anything |
| H2 | ixfull | a record of a new id is refused (NOSPC) before anything is written when the index is at 3n/4; new ids keep room for their pair. A volume past it still does not mount (OVERFLOW), as `sieffs.h` says; `differences.md` corrected |
| H3 | checkio | an unreadable directory record, part, or chain on the way makes the check unsure: nothing is deleted |
| M1 | fold | the table's bounds are read as code units; every run of the table checked |
| M2 | odd | a block's data end is rounded up to a word; patches are widened to words. FW89's port widens programs itself, so only `nor_sim` was refusing; `sieffsimg` now refuses odd programs as `nor_sim` does |
| M3 | pfail | a refused program leaves its slot accounted as the next mount reads it; a failed reclaim keeps its block and is finished first; two valid records of an id make the volume read only until a mount. Every one of ~580 programs refused in turn |
| M4 | gap | a write past the end writes the pieces between as zeros first; `ID_NONE` is never found in the index |
| M5 | gap | a piece keeps only the bytes below the file's old size |
| M6 | reuse | the firmware's rule (D3, checked in `a06284d4`: freed entries become all `FF`); D3's text corrected |
| M7 | writers | one writer per file, 25 at most (record 4's count): `SIEFFS_ERR_BUSY` |
| P1 | perf | the by-name fallback only until the mount has mended entries (or after a failed rename) |
| P2 | perf | the index is walked once, and only for a block that still has valid records |
| P3 | perf | readdir reads one entry, not its record |
| P4 | perf | one walk from the root marks and checks: mount 7 → 3 reads per record |
| P5 | writers | a new file's data, header and entry are written at its first flush (the firmware writes its header twice: W3); 2 records for a small file, not 3 |
| P6 | perf | ids tested in the index, tries bounded by the id range |
| L1 | writers | a writing open needs its piece buffer; `sieffs_format(NULL)` |
| L2 | corrupt | the entry's bounds checked without wrapping |
| L3 | corrupt | a directory's chain is bounded (a loop ends with an error); undoing it hangs the test |
| L4 | corrupt | checked; not reachable through the API while the W6 room rule holds, which refuses first |
| L5 | foreign | another volume's block is not counted; undone, the firmware model stops with 0xb0 |
| L6 | fold | code points above U+10FFFF refused |

Found while fixing:
- **N1** (trunc): shrinking to one piece left the header's next pointing to a deleted part; growing the file again then failed at close.
- **N2** (trunc): a read through a writing handle walked the header on the flash, not the handle's chain: whole pieces written but not flushed read as zeros.
- **N3** (corrupt): a block's count of valid records was 8 bits; a block of more than 255 records wrapped it.
- **N5** (fill): a write that failed part way (NOSPC) left the handle's size at the end it aimed
  for: the close then wrote that size, and the file read with a hole. The tests left such
  handles open, which hid it; `put()` now closes them, and a failed write leaves the size at what
  it wrote.
- **N4** (pfail): a reclaim's walk of a FIT stopped at an entry whose write was refused (state FC, size erased) and erased the records under it with the block. It was reachable only after the M3 fix.

The perf group's bounds were tightened to about twice today's costs (the mount's to about 10 %
over); `order` uses 42 files, as one header fewer per new file had moved its blocks.

---

The test suite itself passes on the working tree (all groups, both layouts; fast build without
sanitizers).

---

## High

### H1. `sieffs_truncate()` after a pending write loses the file's tail (data loss)

`src/sieffs_object.c:982–1011`. `sieffs_truncate` reads the header (`file_hdr`, l.982), then
`obj_flush` (l.987) writes the pending piece. That may create the file's first part, patch the
header's `next` in place, and write a new header. Then `shrink(file, &hdr, size)` (l.1011) runs with
the header read before the flush. `shrink` writes a header with `next = hdr.next` (still `ID_NONE`)
and the new size, then walks `old_next`. That fails (`part > ID_MAX`, l.559) and returns
`SIEFFS_ERR_IO`.

Scenario (`exp.c truncp`): open a new file, write 3000 bytes (piece 1 is pending), `truncate(2500)`
returns -1. The header on the flash now says 2500 bytes with no chain. Bytes 2048–2499 read as
zeros, before and after a remount, and the parts left behind are deleted by the next mount. The
handle still says 3000. The same happens with a trunc-pending handle (`O_TRUNC`, writes, then a
truncate).

Fix: after `obj_flush`, read the header again (`file_hdr(file, &hdr, 1)`), or have `obj_flush` hand
back the header it wrote. `shrink` should also not write the header before it has checked that the
chain it is about to cut exists.

### H2. The index overflowing leaves a volume that no longer mounts

`src/sieffs_store.c:1016–1075`, `index_put` l.246, `sieffs_mount` l.107 (api). `st_write_record`
checks bytes (`capacity_usable`) but not the index. It programs the record (FC, entry, F0, data, C0),
and only then does `index_put` return `SIEFFS_ERR_OVERFLOW` (l.1075). The record is valid on the
flash. The next mount counts more valid records than `3n/4` and `sieffs_mount` returns
`SIEFFS_ERR_OVERFLOW`. That is not read-only, as `differences.md` ("What is refused") says.

Scenario (`exp.c ifull`): index of 128 slots (96 records). The 45th one-byte file fails with -12, and
the remount returns -12: the volume is gone for that configuration. The firmware model finds the
image clean, so only the driver loses it. On the phone, a port whose index is smaller than the
volume's id limit (EL71 `FFS_0`: 0xC400 ids need n = 65,536, 512 KiB of RAM) loses `/data` when a
user fills it with small files. Each file is 2 records of 64–128 bytes, so 18 MB of small files is
far over any affordable index.

Fix: refuse a new id before anything is written (`!have_old && vol->nrecords >= nslots / 4 * 3` →
`SIEFFS_ERR_NOSPC` in `st_write_record`, or in `obj_new_id`). Keep a margin for the records one
operation adds; a reclaim's moves never add any. And make the mount fall back to read-only on
`SIEFFS_ERR_OVERFLOW`, as documented, instead of failing.

### H3. `obj_check` deletes live files when a directory cannot be read at mount

`src/sieffs_object.c:1167` (`if (!is_dir(&hdr) || dir_start(vol, &hdr, &it)) continue;`), also
`mark_chain` l.1044 and `dir_next` l.203. In the marking pass, a directory whose record of entries
fails to load is skipped silently. The reason can be a read error, a record that is not 256 bytes,
or a later part that does not read. Its children are never marked, so the deletion pass (l.1182)
deletes every one of their records. `unsure` is set only when an entry leads to a record that is
neither a header nor a part (l.1162).

Scenario (`exp.c ioerr`): `/d` with 5 files. The port's read fails for the 16 inline slots of `/d`'s
record of entries during one mount. The mount returns 0 and deletes all five files (`/d/f0` →
`SIEFFS_ERR_NOENT` after a clean remount). The first, counting pass fails the same way without a
word (`check_entries` returns 0 on `dir_start` failure).

Fix: in the marking pass, any failure to load a reached directory's record or a part of its chain,
or a part of a reached file's chain in `mark_chain`, other than reaching `ID_NONE`, sets `unsure`.
`unsure` already stops the deletion. `dir_next` needs to tell "end of chain" apart from "failed to
read".

## Medium

### M1. U+FF21–FF3A are not case folded: wrong hashes, and the mount rewrites firmware entries

`src/name_tables.c:21` declares the folding table `int16_t`. Its run `{0xFF21, 0xFF3A, 1, 32}`
(l.132) becomes `{-223, -198, 1, 32}`. In `nm_fold` (`src/sieffs_name.c:132`), `c > run[1]` compares
`int` 0xFF21 with -198: always true, so fullwidth Ａ–Ｚ are returned unfolded. The binary search casts
`run[0]` to `uint16_t`, so it does land on this run. Only the bounds test is wrong.

Effects (`exp.c fold`):
- `nm_fold(0xFF21)` = 0xFF21, where 0xFF41 is expected. `nm_hash("Ａ")` = 0x5556, but the firmware's is
  0x632B (the folded name's).
- The driver creates both `/Ａ` and `/ａ`, which the firmware takes for one name.
- A file of such a name that the stock firmware wrote has an entry with the firmware's hash. The
  driver's mount (`check_entries`, l.1091) sees that hash differ from its own `want` and handles the
  entry as a cut rename. It adds an entry with the driver's wrong hash and clears the firmware's
  (entry 0 `FFFF632B` → `00000000 FFFF0000`, new entry 2 `FFFF5556`). The firmware, which finds
  names by hash (D2), can no longer open the file.
- A file of such a name that the driver created is listed by the firmware but cannot be opened by it.

Fix: make the table `uint16_t` (the deltas then as `uint16_t` arithmetic modulo 2^16), or cast in
`nm_fold`: `c > (uint16_t)run[1]`, `(c - (uint16_t)run[0]) % run[2]`. Add a test against a
firmware-computed hash for a name in the 0xFF21 range.

### M2. Odd program addresses on stock S75 volumes

`src/sieffs_store.c:440–443`. `scan_block` sets `data_end = e.data + data_size(e.size)`, where
`data_size` rounds the size, not the end, to even. The S75's firmware packs records byte after byte,
so an even-sized record at an odd offset leaves `data_end` odd. `st_write_record` (l.1034) then
puts the next record's data there. In-place patches of stock records at odd offsets
(`st_patch_record` l.1117: directory entries, a chain's `next`) are odd-addressed too.
`differences.md` says "the driver starts each at an even offset, as the flash programs words".

Evidence (`py/sg2scan.py`, `py/sg2odd.py`, `exp.c stock`):
- The S75 dump's volumes have odd `data_end` in 54/222 (`FFS_0`), 8/16 (`FFS_1`) and 9/46
  (`FFS_2`) blocks.
- 43, 32 and 19 directory records, and 156, 94 and 143 even-id records, lie at odd offsets.
- The S75 `FFS_1`, mounted on nor_sim (word programs only, as `README.md` states the chips take),
  fails its very first file: "program of 256 bytes at 0xfec73 is not made of words". Every later
  file fails too (M3).
- `tools/sieffsimg.c:73` does not check alignment, which is why the stock checks did not see it.

Whether FW89's S75 port accepts odd addresses (it may read-modify-write) is unconfirmed. The stock
suite passing in the emulator suggests it does.

Fix: round `data_end` up to even in `scan_block` (`end_pad` 1, the byte is erased), and keep
`fw_counts`' `end` exact. In `st_patch_record`, widen a patch to whole words, programming the bytes
that are there already. Make nor_sim's rules and `sieffsimg` agree with the port's.

### M3. A failed program or reclaim leaves RAM and flash disagreeing

`src/sieffs_store.c:1036–1062`. When a program fails after step 1 of W1, `st_write_record` returns
without advancing `fit_next`, `data_end` or `nentries`. Step 6 (the old record's delete) failing
also skips all the new record's accounting, though it is C0 on the flash. The next record placed in
that block programs the same slot again: FC over F0 or C0, which sets bits. `place` picks the same
fullest block every time, so every later write to it fails until a remount. On a port that does
not verify its programs, the second entry is ANDed over the first, a valid entry with a garbage
id, size or offset.

`reclaim` (l.784–799), when a move fails (I/O, or `SIEFFS_ERR_NOSPC`/`TOOBIG` from `place`), clears
`SIEFFS_BF_GC` and `in_gc` but leaves the header C0 on the flash. The driver then treats the block as
an ordinary one. A later reclaim of another block that is cut leaves two C0 blocks: the firmware
stops (`0xb0`, W5) and the driver mounts read only. A write into the C0 block cut at F0 is the
firmware's `0xb4`.

Evidence:
- `exp.c stock` (M2's odd program): the first failure is followed by "program sets a bit at 0xff320:
  f0 -> fc" on every later write.
- `exp.c rfail`: one refused program in `sieffs_gc` leaves block 1's header `FFFFFFC0` with flags 1
  (not GC), and an F0 entry in the spare that RAM does not know of. The next `sieffs_gc` makes no
  progress.

Fix: once step 1 has been programmed, account the slot whatever happens next (advance `fit_next`,
`data_end` and `nentries`, add the cost to `dead_bytes`), or set `vol->readonly` so that nothing is
written until a remount repairs it. When a reclaim fails, keep `SIEFFS_BF_GC` on the block and set
`vol->resume`, so that it is finished, not reused.

### M4. A write starting past the chain's end fails with EIO

`src/sieffs_object.c:885–896`. For a piece before `first` that has no part (the chain ended),
`part` stays `ID_NONE`, and l.892 calls `part_read(vol, ID_NONE, ...)`. That fails, and
`sieffs_write` returns `SIEFFS_ERR_IO`. `differences.md` ("A write past the end writes only the
pieces it reaches; the pieces in between are never written and read as zeros") describes a case
that cannot succeed.

Scenario (`exp.c gap`, both layouts): write 10 bytes, `seek(3*2048+5)`, write 3000. The write returns
-1 and the file stays 10 bytes. Nothing is programmed, and the volume is clean after it. Any
lseek-past-EOF write of a whole piece or more fails (sparse files, downloaders writing out of order).

Latent with it: `index_get` (`src/sieffs_store.c:189`) compares `keys[k] == id` before testing for
`ID_NONE`, so a lookup of `ID_NONE` "finds" the first empty slot and decodes its stale value. The
caller's `vals` are never cleared, and `index_remove` leaves the old values behind. Here
`part_read` rejects the result (`p.id != id`). Planting a removed part's value there (`gap2.c`)
still ends in -1, with no program. But any other path that reaches `st_locate(ID_NONE)` gets an
unrelated record.

Fix: make `index_get`, `st_mark` and `st_marked` return "absent" for `ID_NONE`. For a write past the
chain's end, write the pieces in between as zeros (as `sieffs_truncate` does), or as parts without
data records if the firmware accepts that (unverified).

### M5. Stale bytes past the file's size come back when it grows

`src/sieffs_object.c:658–662`. `put_piece` composes a piece from the old record's bytes,
`min(loc.size, plen)` of them, whatever the file's size. After a cut mid-write (W3: "a header whose
size is behind its data") or a cut in `shrink` after its header (l.542), the chain holds records
beyond `hdr.size`. Growing the file then reads them back.

Scenario (`exp.c stale`): write 5000 bytes, flush, write 3000 more (piece 2 complete on the flash),
then remount without close, as a cut would leave it. The size is 5000. `truncate(7000)` should add
2000 zeros, but 1144 of them are the unflushed `B` bytes. A write past EOF within a piece behaves
the same, and a truncation cut after its header brings back cut-away data.

Fix: in `put_piece`, copy the old record only up to the file's old size within the piece
(`old_size - piece * chunk`, clamped), and treat pieces wholly past the old size as zeros. The mount
could also cut chains to the header's size.

### M6. Directory entries are never reused: directories grow for ever

`src/sieffs_object.c:288–301` (`dir_free` takes only `FFFFFFFF` entries) and 352–357 (`dir_grow`
otherwise). A deleted entry (`00000000 FFFF0000`, D3) is never written again, and nothing compacts.
The firmware rewrites the record when it finds no free entry (D3).

Scenario (`exp.c churn`): 2000 times create and unlink a file in `/tmp`. `/tmp` then has 63 records of
entries (2016 slots, all deleted). That is 126 records and 63 id pairs, and a lookup of a missing name
costs 2,681 flash reads. A cache or temp directory grows without limit. On the S75's `FFS_1`, with
0xC00 ids (1530 pairs), about 48,000 creates exhaust the ids and every create fails with NOSPC.

Fix: when `dir_free` finds no free entry but a record holds deleted ones (id 0), rewrite that
record as a new record (`st_write_record`, power safe by W1) with the deleted entries made
`FFFFFFFF FFFFFFFF`, which the firmware's search takes as free. A record whose 32 entries are all
deleted, other than the first, could also be unlinked from the chain.

### M7. Two write handles on one file lose data

`src/sieffs_object.c:936–948`. Each handle keeps its own `size`, `next` and pending piece from its
open. `obj_flush` writes the header from the handle's own state, without looking at what another
handle flushed. Nothing stops a second writing open.

Scenario (`mh.c`): open `/f` twice for read/write. Handle a writes 5000 bytes and closes: the size is
5000. Handle b writes 10 bytes at 0 and closes: the size is 10, and pieces 1 and 2 are orphans,
deleted at the next mount. Handle b creating piece 1 instead fails its in-place link patch
(EIO), after writing its data and part records. NuttX allows two opens of one file.
"One writer at a time per volume is the caller's to see to" (README) is about reentrancy, not this.

Fix: refuse a second writing open of a file (`SIEFFS_ERR_*` busy, via a small per-volume table of
ids open for writing), or document it as unsupported.

## Performance

### P1. Every create and every miss reads every header of the directory

`src/sieffs_object.c:280–284`. `dir_find` falls back to `dir_find_in(..., by_hash = 0)`, which reads
the header of every taken entry, whenever the hash pass finds nothing. That happens for every new
name:
- `sieffs_open(O_CREAT)` misses in `lookup` (sieffs_api.c:244), then `create` calls `dir_find`
  again (sieffs_object.c:437).
- So does every failed `stat`/`open`, `rename`'s target check, and `mkdir`.

Measured (`exp.c create`), ELKA:

| operation | flash reads |
|---|---|
| create of the 10th file in one directory | 249 |
| create of the 100th | 1,644 |
| create of the 500th | 7,704 |
| create of the 1000th | 15,372 |
| `stat` of a missing name (1000 entries) | 7,366 |
| `stat` of a present name | 383 |

SGOLD2 is about 60 % of that. Filling a directory is quadratic. The perf group only measures found
names, so it misses this.

The fallback exists for a cut rename, which the mount's `obj_check` mends (`check_entries`
re-enters every entry whose hash is not its header's). Fix: fall back only when the mount could not
mend: read-only mount, damaged volume, or journal busy. Keep a flag in the volume for that. Also
pass the lookup's miss on to `create` instead of searching twice.

### P2. `format_block_as` probes every possible id on every erase

`src/sieffs_store.c:676–680` loops `id = 0..0xFFFE` with an `index_get` each, to drop the block's
records from the index. In `reclaim` the block has no valid record left by then: the moves
re-pointed them, and deletes removed them.

Measured: one reclaim is 66,874 index probes (`exp.c reclaim`); a format of 71 blocks is 4.65 M.
With an index at its ¾ load, a miss probes about 8 slots, so a reclaim would be about 0.5 M probes.
On a churned volume (`exp.c pwork`: 6000 files of 0.3–19 KiB, 222 blocks of 128 KiB), skipping the
loop when `b->valid == 0` cuts the average work per file from 99,800 to 38,728, and the worst from
1.09 M to 0.30 M. On 71 blocks of 256 KiB it goes from 78,347 to 22,719. `format_all` gains the
same: it clears the index afterwards anyway.

Fix: skip when `b->valid == 0`. Otherwise walk the index slots, or the block's FIT, once.

### P3. `sieffs_readdir` reads the whole record of entries for every entry

`src/sieffs_api.c:493`. Each call runs `dir_load`: `st_locate` plus 256 bytes, which on ELKA are 16
inline runs, so 18 reads. Then it returns one entry. Measured: 24,715 flash reads to list 1000
entries on ELKA (7,211 on SGOLD2), against about 1000 header reads necessary.

Fix: read only the 8-byte entry (`st_read_record` at `entry * 8`), or keep the record in
`sieffs_dir_t`.

### P4. The mount's check reads most of the volume twice

`src/sieffs_object.c:1128–1174`. On the S75's `FFS_0` (18,626 records, `mnt.c`, read-only mount),
the mount is 148,003 flash reads, and 51,742 without `obj_check`. The check costs 65 % of the
mount and finds nothing on a clean volume:
- The counting pass reads every even id's header, so parts too (2 reads each, failing the size test).
- The marking pass reads every reached header and directory again.
- Every part marked by `mark_chain` is then re-read as a failed header and once more as a part
  (l.1159–1163).

Fix: set `EXPANDED` on the parts and data ids `mark_chain` marks, and do the entry check during the
marking pass (one read of each directory and header).

### P5. A new file costs an extra header record

`create` writes the header with size 0 (sieffs_object.c:456), and `obj_flush` writes it again with the
size at close (l.945). Measured (`wa.c`): a new 10-byte file is 3 records (one dead at once) and 17
programs. A cut between them leaves an empty file, which is fine. For many small files this is
about 50 % more records, erases and wear than necessary. Whether the stock firmware's create costs
the same was not checked. Fix: write the header and entry of a file created by `open` at its first
flush, as the firmware writes data, then header, then entry.

### P6. `obj_new_id` reads the flash to test ids

`src/sieffs_object.c:81` tests each candidate with `st_locate`, which reads the entry's size and
offset: 2 flash reads per used id, 4 for a free one. `st_index_get` answers the same from RAM. After
the ids wrap (S75 `FFS_1`: 0xC00), each new id scans past used ones. When they are exhausted the
loop runs 0x8000 tries (about 65,000 flash reads) before NOSPC.

Fix: use the index only, and bound the tries by `(end - FIRST_ID) / 2`.

Not a finding: `place()`'s "checked" pass is O(n²) in the worst case. In the churn run it ran 927
times on 222 blocks with one candidate each, so it costs O(n) in practice.

## Low

- **L1** `src/sieffs_api.c:239`: the piece buffer is required only with `O_CREAT`/`O_TRUNC`.
  `sieffs_open(O_WRONLY, piece = NULL)` on an existing file succeeds. The next `sieffs_write`
  writes through `file->piece` (sieffs_object.c:857): ASan SEGV at 0x800 (`exp.c nopiece`). Fix:
  require `piece` for any writing open. (`sieffs_format` also dereferences `vol` before checking
  it, l.175.)
- **L2** `src/sieffs_store.c:129–130`: `e->data + e->size` (SGOLD2) and `e->data + data_size(...)`
  (ELKA) can wrap. A corrupt entry with `data` near 0xFFFFFFFF passes, and reads and reclaim moves go
  to `base + data` elsewhere in the volume. Fix: check `e->data <= fit` first.
- **L3** `src/sieffs_object.c:200–213`: `dir_next` has no bound, unlike `chain_last`,
  `obj_records_delete` and `mark_chain` (0x10000). A part chain that loops hangs `dir_find`,
  `dir_free`, `readdir` and the mount's check. Fix: count records, and stop at 0x10000.
- **L4** `src/sieffs_store.c:1016`: `capacity_usable` is checked only for new ids. A piece rewritten
  larger, or a header renamed longer, can take `total_bytes` past it. `place`'s W6 check still
  bounds the damage. Fix: check `total_bytes - old_cost + storage`.
- **L5** `src/sieffs_store.c:813–816`: `fw_counts` takes any unformatted block, a block of another
  name included, as an empty block with a whole block's room. One such block in the run makes
  `fw_room_kept` always true. Fix: only count blocks marked `SIEFFS_BF_FORMAT` that way, and skip
  the others.
- **L6** `src/sieffs_name.c:49–72`: lead bytes F5–F7 decode to code points up to 0x1FFFFF. These
  become units 0xD800 | (c-0x10000)>>10 outside a valid pair. Fix: refuse `c > 0x10FFFF`.

---

## Reviewed and sound

- **Write order (W1).** FC state, entry, F0, data (whole 1 KiB units on ELKA, then one inline image),
  C0, old entry 00. A cut leaves the old or the new record, and the mount's repairs (W2: FC filled
  with zeros, then 3C, 00; F0 → 30, 00; state rounding) match the decompiled rules. The duplicate
  rule (W4) keeps the first found, in scan order with the C0 block last.
- **State rounding** (`state_round`): checked by hand for FE/FC/F8/F0/E0/C0/80/3C/30/00/0.
- **Block header write and format** (F1, M1 order: records 0, 3, 1, 4, root header, root entries).
  Mount formatting of erased/cut blocks with the firmware's erase counter.
- **Reclaim when it succeeds**: C0 first, moves (each W1), erase, header. A cut anywhere resumes
  at the mount (B4). The reclaim's own records are not staged into `SCRATCH_IN`. The scratch areas
  (record 0–4 KiB, image 4–8 KiB, staged input 8–12 KiB) do not overlap in any path traced: an odd
  4095-byte SGOLD2 head writes `image[4095]` at most.
- **Index**: linear probing, backward-shift deletion (the condition at l.279 is correct), load ≤ ¾ so
  probes end, marks in bits 30–31 do not collide with either layout's encoding (ELKA block<<16 |
  fit>>5, SGOLD2 block<<20 | fit, ≤1024 blocks), and `index_put` on an existing key clears marks only
  outside `obj_check`'s marking phase.
- **ELKA inline geometry** (`run_of`, F3/F4) and `st_read_record`/`program_data`. Region rules hold
  under nor_sim (`SIM_REGION_RULES`) in all experiments. `st_patch_record` straddling head and inline
  is unreachable: only ≤512-byte records are patched.
- **M2 slot and fit arithmetic** (`fits`): equivalent to "firmware free room ≥ record cost", and
  guarded against wrap. **F14** id limit in `obj_new_id`.
- **W6 room rule in `place`**: the chosen block is checked, and the others only when it fails.
  In the churn runs the firmware model found no fatal condition.
- **Entry clear order (D3)**, rename order and its mount repair (same and cross directory), the
  ancestor check of a directory move, the case-only rename, rmdir emptiness, the root guarded
  against rmdir and rename.
- **`obj_check` on a readable volume**: the repairs (half-cleared entries, renames, entries to
  missing headers, unreached records), the journal-busy guard, ids < 12 never deleted, and
  `unsure` for entries to non-headers. Its only hole found is H3.
- **Pending piece logic in `sieffs_write`** (continuation, `pend_off`, flush on seek, read and
  truncate, piece-1 part promotion), the chain cursor `walk_piece`/`walk_part` in one handle
  (reset by `shrink`, revalidated by `part_read`), and `O_TRUNC` deferral.
- **UTF-8 ↔ UTF-16** bounds (126 units, `nm_to_utf8` cap, surrogate pairs), path parsing depth
  limit, name validation, header name length checks in `obj_hdr_read`.
- **Overflow in sizes and offsets**: `sieffs_write` caps at 2^31-1 via 64-bit arithmetic, seek uses
  int64, `st_read_record` clamps length, `st_patch_record` checks `off/len` against the record. The
  statvfs arithmetic fits in 32 bits for ≤1024 blocks of ≤2 MiB.
- **Read-only and damaged paths**: every writing entry point checks `st_writable`. A damaged mount
  skips repairs and `obj_check`.
- **No records > 4096 bytes** in the EL71 or S75 dumps, so `reclaim`'s `SIEFFS_ERR_TOOBIG` path is not
  reached by stock data.

## Not reviewed

- `tests/fw_model.c` against the firmware's decompilation (used as given, as the oracle).
- `tools/trace-ops.py`, `tests/stock/` (emulator suite), and the FW89 flash port (so M2's effect on
  the real S75 port is unconfirmed).
- `doc/stock-journal.md` beyond §0–2: the driver writes no journal.
- The content of the folding and hash tables against the firmware, beyond the `int16_t` defect.
- `sieffs_statvfs`'s F13 reckoning, beyond overflow.
- The ASan/UBSan `make test` run. The suite was run in a fast build without sanitizers. The
  experiments were run with ASan/UBSan.
