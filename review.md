# sieffs code review (third)

Scope: `src/`, `include/sieffs.h` and `tools/sieffsimg.c` at `455ba90`, read in full and checked
against `doc/stock-ffs.md` and `doc/differences.md`; FW89's port
(`os/nuttx/patches/0005-sieffs.patch`, `boards/pmb887x/src/fw89_data.c`) was read to see how the
API is called. Both suites pass on the reviewed tree: `make test`, 180,769 checks, 0 failures;
`make bbtest`, 190,660 checks, 0 failures.

The two earlier reviews' findings are fixed and are not repeated here; the labels below (R for
correctness, E for efficiency) are this review's own. Every finding marked "reproduced" was run
as a small program against the library's sources with ASan/UBSan over `tests/nor_sim.c`, behind
a wrapper that counts reads and can refuse the n-th read or every program from the n-th. The
programs are in `/tmp/claude-1000/s/401698247891/scratchpad/rev/` (`common.h`, `build.sh NAME`);
that directory is scratch space and may be gone later, so each finding says what its program
does.

Summary: 1 high, 1 medium and 5 low correctness findings, 4 nits; 3 efficiency findings.

| id | severity | finding | confirmed |
|---|---|---|---|
| R1 | High | The mount reports a damaged volume as never formatted, and FW89 then formats it | reproduced |
| R2 | Medium | Nearly full: a write is refused with room left, and each refusal costs three erases | reproduced |
| R3 | Low | A mount that returns an error leaves the volume looking mounted and writable | reproduced |
| R4 | Low | A scan repair the flash refuses fails the mount, at every boot | reproduced |
| R5 | Low | A rename's leftover entry is listed, and opens under a path that never existed | reproduced |
| R6 | Low | A refused read hides a file from `readdir`, and lets `rmdir` remove a directory with files in it | reproduced |
| R7 | Low | `sieffsimg` crashes on a short command line | reproduced |
| E1 | Low | Every `sieffs_read` call costs about nine flash reads before its data | measured |
| E2 | Low | A read behind the last one walks the file's chain from its start | measured |
| E3 | Low | A create scans its directory three times, an unlink twice | measured |

## Status

Every finding is fixed. Each has a check in `tests/test_sieffs.c` (groups `review3_mount`,
`review3_dirs`, `review3_full`, `review3_cost`) that fails on the reviewed sources and passes
now, on both layouts. `make test`: 197,074 checks, 0 failures. `make bbtest`: 189,266 checks,
0 failures (fewer than at review: tests that write until the volume is full stop at a different
point now).

| id | fix | check |
|---|---|---|
| R1 | A volume without a readable root is "not formatted" only when the scan read every block cleanly and no record of a file or directory was found. Otherwise it is formatted, and mounted read only. `sieffs_format()` leaves alone the blocks of another volume's name when no block of the run is this volume's, and returns `SIEFFS_ERR_EXIST` when fewer than two blocks remain. | a damaged entry above the root; each mount read refused in turn (none mounts as not formatted); a cut format on erased flash; a run of `FFS_0` mounted as `FFS_1` |
| R2 | A reclaim spreads the records it moves into the fullest blocks with room, and uses the spare last, so freed room collects in one block. Before each reclaim, `place()` checks that the reclaim could make room, and refuses the write first if it could not. | a 1,500-byte write on a thinned full volume (was refused): it succeeds with at most one erase, and after `sieffs_gc()` the free room is in one block; a refused write costs no erase |
| R3 | Every mount error leaves the volume unmounted: calls on it return `SIEFFS_ERR_INVAL`. | `cfg.index.n` too small |
| R4 | A repair the flash refuses at mount, without a refused read, gives a read-only mount over a fresh scan. The next mount repairs. | a write cut at ops 1–4, then a mount with every program refused |
| R5 | `readdir` skips an entry whose header names another parent or another name, when the right entry exists. | a rename cut at each operation, in one directory and across two; the old entry's clear refused |
| R6 | `readdir` returns a read error and does not skip it. `dir_empty()` reports a read error, and `rmdir` refuses. | each read of a listing, and of an rmdir, refused in turn |
| R7 | `sieffsimg` checks for all eight arguments before using them, and checks `fopen` and `malloc`. The `\\n` typo is fixed. | run by hand: a short command line exits 2 |
| nits | `patch_link()` goes through `put32()`. A de Bruijn `top_bit()` replaces `__builtin_clz` (it gives the same result for every bit position and for 5 million random values). The generation is per volume and survives a remount, so an old handle stays closed. The volume keeps its own copy of the name. | a handle from an earlier mount; the caller's name buffer changed after the mount |
| E1 | A read handle keeps the header and its piece's location while the volume has not changed (`vol->changes`). Reading 64 KiB in 16-byte calls costs 1.0 flash reads a call (was 9.0). | ≤ 1.5 reads a call; a reader still sees another handle's write |
| E2 | A read behind the last one walks back along the chain's `prev` links. A backward read costs 4 flash reads (was 80). | a piece-by-piece read from the end back to the start |
| E3 | One directory walk finds the name and the slot for a new entry; the unlink and rmdir clear the entry their lookup found. An ELKA directory of 1,000 files: create 336 reads (was 1,861), unlink 184 (was 1,269). ELKA inline reads read up to 256 bytes in one call. | a create, unlink and mkdir in a directory of 100 files |

Fixing R2 exposed a separate problem: a record written into a used block's free FIT could land right above a slot that a fault had left written. The firmware's scan of that block then stops at the slot (the T20 fuzz test caught this). `st_write_record()` now reads the slot below a new record first. If the slot is not erased, the block takes no more records until it is reclaimed. This also fixes an older case: the reviewed sources hit it with the spare too (T20 failed on 7 of seeds 10–40 there, and on none now).

---

## Correctness

### R1. [High] The mount reports a damaged volume as never formatted, and FW89 then formats it

- **Where:** `src/sieffs_api.c:158-162`: when `obj_hdr_read(vol, ROOT_ID, &root)` fails for any
  reason, the mount sets `nformatted = 0` and returns `SIEFFS_OK`. `src/sieffs_api.c:133-137`
  does the same when no block carries the volume's name. FW89:
  `0005-sieffs.patch` (`fresh = ret == OK && !sieffs_formatted(&fs->vol)`, then
  `sieffs_format()` when the `format` option is given), and `fw89_data.c:407-412`, which mounts
  `/data` with `"layout=elka,format"`.
- **What's wrong:** `sieffs_formatted()` false is documented as "blocks were never formatted",
  and a port is told to format then. But the mount gives that same answer for a volume full of
  files whose root header it could not reach:
  - an entry the scan stops at (`scan_block` breaks at the first entry in no known state or
    outside its block, `src/sieffs_store.c:478-494`) lies above the root's header in the same
    block, so the header is never indexed. `damaged` is already 1 at that point and is ignored;
  - the read of the root's header is refused (`SIEFFS_ERR_IO`). `vol->read_errors` is already
    counted and is ignored;
  - the root's record is there but does not parse as a header (`SIEFFS_ERR_INVAL`).

  The header's own text for a damaged volume is "mounts read only". For these three it mounts
  as blank instead, and the caller cannot tell the difference.
- **Failure scenario:** a volume with a directory of 12 files (248 records). One entry of block
  0, above the root's header, has its size word cleared to 0. `sieffs_mount()` returns 0 with
  `sieffs_formatted()` 0 (168 records indexed). FW89's mount sees a fresh volume and formats:
  6 records afterwards, everything gone, with only `sieffs: formatting N blocks` in the log.
  The stock firmware would refuse to boot on that volume (W5), but the driver's documented
  answer is a read-only mount from which the other blocks' files can still be copied.
- **Confirmed:** reproduced (`x_root.c`): `garbled entry: mount 0, formatted 0, readonly 1,
  records indexed 168`, then `the port formats: 0; records now 6`. With one read refused, 4 of
  the mount's 624 reads give `mount 0, formatted 0`.
- **Related, same cause:** blocks that are formatted under another name also count as "never
  formatted" (`m_misc.c`: a volume written as `FFS_0` and mounted as `FFS_1` gives `formatted
  0`, and `sieffs_format()` then erases all 8 blocks). The mount takes care to leave such blocks
  alone ("the run given to the driver may be wrong", `src/sieffs_store.c:569-583`), and
  `st_format_all` (`src/sieffs_store.c:1426-1427`) erases every block of the run whatever its
  name. With FW89's `format` option a wrong `name=` or `base=` erases another volume.
- **Fix:** take a volume for unformatted only when nothing can be lost: no block of the volume,
  or blocks with no damage, no read error, the root's record absent (`SIEFFS_ERR_NOENT`) and no
  record of an id from `FIRST_ID` up (a cut format leaves at most records 0, 3, 1, 4 and 11).
  Otherwise return an error (`SIEFFS_ERR_IO`), or mount read only with `nformatted` kept, so
  that no port formats on it. For the other name: count the blocks at `F0`/`C0` under another
  name in the volume structure, and have `sieffs_format()` refuse (or skip them) unless the
  caller forces it. A test: T20's fuzzed images should never mount as `formatted 0` when the
  image held a root before the mutation.

### R2. [Medium] Nearly full: a write is refused with room left, and each refusal costs three erases

- **Where:** `src/sieffs_store.c:1012-1078` (`place`: three passes, a reclaim after each that
  finds no block), `:1035-1038` (a reclaim's records go to the empty block first), `:800-834`
  (`st_gc` takes the block with the most dead bytes).
- **What's wrong:** a reclaim copies its block's live records into the one empty block, so the
  room it makes in that block is exactly what the reclaimed block had dead and unused. Room is
  never brought together across blocks. When no single block has as much dead and unused room
  as the record needs:
  1. the write is refused (`SIEFFS_ERR_NOSPC`) although the driver's own limit
     (`capacity_usable - total_bytes`) says there is room for it many times over;
  2. `place` still runs its three reclaims first, none of which can help: three erases and
     three blocks' worth of copying for a write that fails;
  3. the caller's retry does it again, until no block has anything dead.

  Once everything is reclaimed the free room lies in lumps smaller than a piece, and the write
  cannot succeed until enough is deleted from one block. The lone empty block does not help:
  the W6 rule keeps it empty while the other blocks are full. `st_gc` also ranks blocks by dead
  bytes alone, so a block whose dead plus unused room would fit the record can lose to one that
  has more dead bytes and no room.
- **Failure scenario:** 16 blocks of 64 KiB, filled with 200-byte files until `NOSPC` (1,630
  files on ELKA), then every 40th file deleted (41 files, 23,584 bytes, at most 1,728 in any
  one block). The driver's own room is 24,864 bytes. Writing one file of 2,048 bytes returns
  `-8`; so does a second, third and fourth attempt, each after 3 erases and about 86 KiB
  programmed. After `sieffs_gc(vol, 0)` there are 24,672 unused bytes in lumps of at most 1,824,
  and the write still returns `-8`. A file of 4,096 bytes, and the SGOLD2 layout (3,497 files,
  24,452 bytes of room), behave the same.
- **Confirmed:** reproduced (`c_fragment.c`): `put of one file of 2048 bytes: -8 (3 erases,
  3993 programs, 86939 bytes programmed)`, four times; 12 erases for nothing written.
  `sieffs_statvfs` tells 0 free throughout (the firmware's reserve), so an OBEX client stays
  away from this state; FW89's own writers do not ask it.
- **Fix:** two parts.
  - Before reclaiming for a record, check that a reclaim can make its room: some block's dead
    plus unused bytes must cover the record's cost (and pick that block, not the one with the
    most dead bytes; B2 says "the block whose reclaim would make the most room"). With none,
    return `NOSPC` at once: no erase.
  - Let a reclaim's records go to the fullest block that fits before the empty one (B1, as the
    firmware's own moves go through `FFS_FindBlockWithSpace`). Small records then fill the
    lumps in other blocks and the room collects in one block. The firmware does not run its W6
    check while a block is being reclaimed, and the reclaimed block is empty at the end, so the
    check holds afterwards; `fw_model` in the tests would say if not.

### R3. [Low] A mount that returns an error leaves the volume looking mounted and writable

- **Where:** `src/sieffs_api.c:122-123` (`scan_first` out of range), `:129-130` (the scan's
  `SIEFFS_ERR_IO` or `SIEFFS_ERR_OVERFLOW`). `vol->flash` was set at `:105` and stays;
  `vol->readonly` is 0. Only the piece-size refusal at `:144-147` clears `vol->flash`.
- **What's wrong:** after a failed mount every API call takes the volume for mounted, with an
  index that holds the records up to where the scan stopped. Calls that need room fail by
  accident (`capacity_usable` is still 0), but calls that only clear bits go through.
- **Failure scenario:** FW89's mount gets `SIEFFS_ERR_OVERFLOW` and mounts again with a larger
  index, which is fine. A port that logs the error and carries on is not: with an index of 64
  slots on a volume of 441 records, `sieffs_mount()` returns `-12`, and `sieffs_unlink(vol,
  "/d/f0")` then returns 0. It clears the entry and deletes the header, and leaves the parts
  the index did not hold.
- **Confirmed:** reproduced (`v_failed_mount.c`): `index of 64: mount -12; flash set, readonly
  0, nformatted 8, records indexed 48`, `unlink /d/f0 on it: 0`.
- **Fix:** set `vol->flash = NULL` (and `nformatted = 0`) on every error return of
  `sieffs_mount()`, as the piece-size case does.

### R4. [Low] A scan repair the flash refuses fails the mount, at every boot

- **Where:** `src/sieffs_store.c:425-476`, `:511-512`, `:527-528` (`scan_block` returns the
  program's error), `:586-587` (`st_scan`, the header's state), `src/sieffs_api.c:126-130`.
- **What's wrong:** `sieffs.h` and `differences.md` say "a repair the flash or the space refuses
  does not fail the mount", and the second review's C2 made that true for the block formats,
  the resumed reclaim and `obj_check`. The scan's own repairs (a state word rounded, an entry
  cut at `FC` or `F0` deleted, the second of two records of one id deleted) still return
  `SIEFFS_ERR_IO` from the mount. A cell that no longer programs then keeps the volume from
  mounting at all, although nothing is wrong with what can be read.
- **Failure scenario:** a write is cut after any of its first four operations. At the next
  mount the repair's programs are refused: `sieffs_mount()` returns `-1`, at every boot. The
  same image mounts with `cfg.readonly` and `/a` reads.
- **Confirmed:** reproduced (`s_scanfix.c`): `mount with programs refused: -1 (repairs 1)`;
  `cfg.readonly mount: 0, stat /a 0`, for a cut after each of operations 1 to 4.
- **Fix:** when the scan with `fix` returns `SIEFFS_ERR_IO` from a program (not from a read),
  scan again without `fix` and mount read only, as a damaged volume is.

### R5. [Low] A rename's leftover entry is listed, and opens under a path that never existed

- **Where:** `src/sieffs_api.c:656` (`sieffs_readdir` lists any entry whose header reads),
  `src/sieffs_object.c:271-298` (`dir_find_in` compares the header's name, not its parent);
  `doc/differences.md`, "A rename the power failed in".
- **What's wrong:** between a rename's new entry and the clear of its old one, two entries lead
  to one header. `differences.md` says of the old one "it is not listed". Nothing checks the
  header's parent or the entry's hash against the header, so it is listed, under the new name.
  A writable mount mends it at once (`obj_check`). It stays for a `cfg.readonly` mount, a mount
  left read only by damage or a read error, a volume whose firmware journal is busy, and for
  the rest of a session in which the clear was refused.
- **Failure scenario:** `rename("/a/old", "/b/new")`, nine flash operations, cut after the
  seventh (the new entry written, the old one not cleared) and mounted with `cfg.readonly`:
  `/a` lists `new`, `/b` lists `new`, and `stat("/a/new")` returns 0, a path no one ever made.
  Within one directory, `/a` lists `new` twice. The cut one operation earlier (header written,
  no new entry) lists the file in `/a` as `new` and opens it as `/a/new`, while `/b/new` is
  `NOENT`: the document says "openable under its new name", which holds only for a rename
  within one directory.
- **Confirmed:** reproduced (`b_rename_cut.c`), the cuts and the refused clear (`rename -1`,
  `/a: new`, `/a: new`).
- **Fix:** in `sieffs_readdir` and `dir_find_in`, pass over an entry whose header names another
  parent; of an entry whose hash is not its header's name's, list it only when the directory
  has no entry of that child under the right hash (`has_entry()` does this for the mount). Or
  correct the document.

### R6. [Low] A refused read hides a file from `readdir`, and lets `rmdir` remove a directory with files in it

- **Where:** `src/sieffs_api.c:656`: `... || obj_hdr_read(dir->vol, id, &hdr)) continue;`.
  `src/sieffs_object.c:333-343` (`dir_empty`): `is_header()` is false for any error, and
  `it.err` is not looked at after the loop.
- **What's wrong:** `differences.md`: "a read the flash refuses fails the call
  (`SIEFFS_ERR_IO`): a record, an entry or a piece that could not be read is never taken for one
  that is not there". These two places take it for not there:
  - `sieffs_readdir` skips an entry whose header's read returned any error, `SIEFFS_ERR_IO`
    included, and the listing ends with 0. A caller that syncs or deletes by listing takes the
    file for gone.
  - `dir_empty` counts an entry whose header did not read as no entry, and a chain of entries
    that did not read to its end as ended. `sieffs_rmdir` then removes a directory that holds
    files; nothing leads to them any more, and the next mount deletes them.
- **Confirmed:** reproduced. `k_readdir.c`: a listing of 5 files takes 58 reads; with each
  refused in turn, 38 listings end in an error and 20 list four files and return 0.
  `k_rmdir.c`: a directory of 8 files (in its second record of entries); `sieffs_rmdir` is
  `SIEFFS_ERR_NOTEMPTY` in 74 reads. With each read refused in turn it returns 0 for 19 of
  them: `/d` is gone, and the next mount deletes the 8 files (`mended 16`, 22 records to 6).
- **Why low:** it needs a read the flash refuses, which memory-mapped NOR does not do in
  practice. The loss when it happens is the directory's files.
- **Fix:** in `sieffs_readdir`, `continue` only for `SIEFFS_ERR_NOENT` and `SIEFFS_ERR_INVAL`
  and return `SIEFFS_ERR_IO` for the rest. Give `dir_empty` three answers (empty, not empty,
  error), from `obj_hdr_read`'s result and `it.err`, and have `sieffs_rmdir` return the error.

### R7. [Low] `sieffsimg` crashes on a short command line

- **Where:** `tools/sieffsimg.c:252` checks `argc < 7` and `:293` reads `argv[7]`; `:309` checks
  `argc < 8` and `:311` reads `argv[8]`; `:346` does not check `fopen()`; `:327` prints `\\n`.
- **Confirmed:** reproduced: with `CHUNK` or the command left out, `Segmentation fault`, exit
  139. `get` to a path that cannot be created writes through a null `FILE *`. With
  `SIEFFSIMG_RO` the message ends in a literal `\n`.
- **Fix:** `argc < 9` in the first check, a check of `other`, and `\n`.

### Nits

- **Ids patched from host memory.** `src/sieffs_object.c:378`, `:849` and `:1507` pass
  `&part` / `&id` (a `uint32_t`) to `st_patch_record()` as four bytes. Everything else goes
  through `put32()`. On a big-endian host (a test machine; the phones are little-endian) the
  link is written reversed.
- **`__builtin_clz`** (`src/sieffs_store.c:188`, `:359`) is GCC's and Clang's, not C17's, which
  the README names.
- **A static outside the caller's structures.** `generation` (`src/sieffs_api.c:80`) is shared
  by every volume. The README says the driver "keeps no state outside the structures it is
  given", and callers lock per volume: two volumes mounted from two threads race on it. The
  worst outcome is two volumes with one generation, which is harmless, but the sentence is not
  true as written.
- **`cfg.name` is kept as a pointer** (`vol->cfg = *cfg`) and read again at every block format
  (`header_write`), for as long as the volume is mounted. `sieffs.h` says the arrays stay where
  they are, not the name. A port that builds the name in a local buffer formats blocks under
  whatever is there later, and those blocks are another volume's at the next mount. FW89 keeps
  it in the mount structure, so it is safe there; eight bytes copied into the volume would make
  it safe everywhere.

---

## Efficiency

The numbers are flash read calls counted by the wrapper, on 8 blocks of 256 KiB (ELKA) or
128 KiB (SGOLD2), pieces of 2,048 bytes. On the phone a read is `MTD_READ` over memory-mapped
NOR, so a read call costs a few function calls and a copy: these findings are about CPU time,
not wear. What costs erases is R2.

### E1. [Low] Every `sieffs_read` call costs about nine flash reads before its data

- **Where:** `src/sieffs_object.c:927-945` (`file_hdr()` reads the header and its name from the
  flash at every call), `:902-925` (`file_piece_record` reads the walk's part again and locates
  the data record), `:965` (the record is located a second time).
- **What's wrong:** the header is read again at every call so that a reader sees what another
  handle cut (the second review's C7). It is read whether or not anything on the volume changed
  since the last call, name included, and the name is not used.
- **Measured** (`p_io.c`), a file of 204,800 bytes on ELKA:

  | call size | read calls | a call | bytes read |
  |---|---|---|---|
  | 16 | 115,177 | 9.0 | 1,151,854 |
  | 64 | 28,969 | 9.1 | 443,374 |
  | 512 | 3,825 | 9.6 | 236,734 |
  | 2,048 | 1,131 | 11.3 | 214,594 |
  | 65,536 | 747 | 187 (7.5 a piece) | 210,946 |

  SGOLD2: 8.0 a call. Within one large call a piece still costs 7.5 reads for one of data: the
  kept part is read again to find the next, each part is located and read, and the data record
  is located twice. Writes are cheap by comparison: 2.0 reads a call at 16 bytes, as a new
  file's header is not on the flash yet.
- **Fix:** count the volume's changes (one counter bumped in `st_write_record`,
  `st_delete_record` and `st_patch_record`) and keep the header's size and chain, and the
  current piece's location and its part's `next`, in the handle while the counter stands. A
  read in the piece the last one was in is then one flash read, and the next piece three.
  Short of that: read only the header's 28 bytes, and have `file_piece_record` hand back the
  location it found.

### E2. [Low] A read behind the last one walks the file's chain from its start

- **Where:** `src/sieffs_object.c:908-913`: the kept walk is used only when it is at or before
  the piece wanted.
- **Measured** (`p_io.c`): 100 one-byte reads that alternate between the file's start and
  pieces counted back from its end, on a file of 100 pieces: 7,987 read calls, 80 a call. The
  cost grows with the file: a read near the end of a 3 MB file after a read past it walks
  about 1,460 parts, two reads each.
- **Fix:** a part holds its predecessor (F7, `prev`): walk back from the kept piece when the
  piece wanted is nearer to it than to the start. A second kept walk for the file's middle
  halves the rest.

### E3. [Low] A create scans its directory three times, an unlink twice

- **Where:** `sieffs_open` (`src/sieffs_api.c:337` `lookup`, `:353` `name_free`), then at the
  first flush `dir_add` (`src/sieffs_object.c:420-430`: `dir_free`, then `dir_reuse`, then
  `dir_grow` with `chain_last`, each a walk of the chain). `sieffs_unlink`: `lookup`, then
  `remove_object` finds the entry again (`src/sieffs_object.c:581`). On ELKA a record of
  entries is 256 bytes inline, which `st_read_record` reads as 16 runs of 16 bytes
  (`src/sieffs_store.c:671-684`).
- **Measured** (`p_io.c`), a directory of N files of 100 bytes:

  | layout | N | create, write, close | stat, found | stat, not there | unlink | list, a file |
  |---|---|---|---|---|---|---|
  | ELKA | 100 | 265 | 117 | 107 | 205 | 7.8 |
  | ELKA | 300 | 607 | 231 | 221 | 433 | 8.0 |
  | ELKA | 1000 | 1,861 | 649 | 639 | 1,269 | 8.0 |
  | SGOLD2 | 1000 | 400 | 146 | 140 | 283 | 5.1 |

  Filling a directory with N files is quadratic in both layouts, as the test plan notes; the
  constant is what can be had back.
- **Fix:** one pass that looks for the name and remembers the first free entry, the first
  record with a cleared entry and the chain's last part, handed from the lookup to the add;
  `lookup`'s place of the entry handed to `remove_object`. On ELKA, read a record's inline part
  as one span (from its lowest slot to its entry) and take the runs out of it: one read for a
  record of entries, not 16. By my reckoning (not measured) a create in a directory of 1,000
  files on ELKA then takes about 200 reads, not 1,861.

---

## Looked at and dropped

Suspicions that a test or the dumps did not bear out:

- **An unlink of a file open for writing does not leak what the writer wrote.** The write
  patches the chain's link into the header on the flash as soon as the second piece exists, so
  the unlink finds every piece (`a_unlink_open.c`: 215,872 bytes of records back to 1,408, the
  next mount mends nothing). The handle's later calls return `SIEFFS_ERR_NOENT`.
- **Static wear levelling on a volume whose counters start far apart** would cycle the less
  erased blocks one a reclaim until they catch up. The stock dumps do not start that way: the
  EL71's counters are 0 and 1, the S75's `FFS_0` 94 to 111 over 222 blocks, `FFS_1` 47 to 63.
- **A record over 4,096 bytes** would stop a reclaim of its block (`SIEFFS_ERR_TOOBIG`) after
  the block's header was marked. The largest valid record in the EL71 v41 and v45 and the S75
  v40 dumps is 4,096 bytes (2,048 on the volumes of 2,048-byte pieces).
- **A mount after a cut** costs a quarter to two thirds more reads than a clean one
  (`p_mount.c`: 14,634 against 11,740 on ELKA with 2,886 records), once.

## Checked and found sound

- The pending-piece bookkeeping through `sieffs_write`, `put_piece`, `flush_piece`,
  `drop_piece` and the writer's own reads, traced by hand for appends that continue, writes
  that jump, gaps inside one piece, `SIEFFS_O_TRUNC` rewrites of the same and of another
  length, and truncations above, inside and below the waiting bytes.
- The walk hints: a kept walk is dropped on every id freed or chain cut (`vol->cuts`), and a
  reclaim neither frees ids nor bumps it.
- The scratch: what a caller composed is copied aside before a placement that may reclaim;
  `obj_hdr_read`, `program_data` and `st_patch_record` share `SCRATCH_IMAGE` without holding
  it across a call.
- `fit_next`, `fits()` and `fw_counts()` agree on where the next entry goes and on the slot M2
  keeps, for an empty block and a used one.
- A reclaim cannot strand its block for want of room: what W6 keeps free in one block is
  counted the way `fits()` counts it, and the fullest-first placing only takes records away
  from what that block must hold.
- The index: the marks' bits are free for 1,024 blocks of the largest sizes `check_flash`
  admits on either layout; the mend loop clears and sets the marks again around its writes.
- Renames, attribute and time changes on a file open for writing keep what they wrote: the
  writer's flush reads the header from the flash and changes only size, chain and time.
- `obj_check` deletes nothing when a directory or a chain on the way did not read, and nothing
  while the firmware's journal is busy.
