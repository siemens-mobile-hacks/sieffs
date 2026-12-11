# sieffs test plan: finding the bugs the current tests miss

Written black-box from `README.md`, `include/sieffs.h`, `doc/*.md`, `tests/stock/README.md` and
`tests/nor_sim.h`. The existing groups (empty … check) are taken to cover the documented happy
paths and single power cuts; this plan targets what slipped through the review: **state that
crosses operations** (pending pieces, handles, RAM index vs flash), **failures that are not a clean
power cut** (failed program/erase/read, torn programs), **foreign images** (what the firmware
writes that the driver never does), and **costs and exhaustion over long runs**.

Every test runs on both layouts unless it says otherwise. "Clean" below means: the simulator
reports no rule broken (`sim.failed == 0`, NOR rule, EL71 regions with `SIM_REGION_RULES`), ASan
and UBSan quiet, `fsck` (§1.3) finds nothing, `fw_model` says the firmware boots the image and its
boot changes nothing.

Priorities: **P0** = build first, highest expected yield; **P1** = next; **P2** = worth having.

---

## 1. Infrastructure

### 1.1 Fault-injecting flash (`tests/flash_fault.[ch]`) — needed by P0 tests

A `sieffs_flash_t` that wraps a `nor_sim_t` and adds:

| Fault | Behaviour |
|---|---|
| `PROG_FAIL` | program returns `SIEFFS_ERR_IO`, flash unchanged |
| `PROG_FAIL_PARTIAL` | a prefix of the bytes (length chosen by the seed, word aligned or not) or a random subset of the bits to be cleared is applied, then `SIEFFS_ERR_IO` |
| `ERASE_FAIL` | erase returns `SIEFFS_ERR_IO`, block unchanged |
| `ERASE_FAIL_PARTIAL` | a random subset of the block's 0 bits become 1 (an erase that stopped half way), then `SIEFFS_ERR_IO` |
| `READ_FAIL` | read returns `SIEFFS_ERR_IO` (one-shot, or sticky for a range of offsets) |
| `READ_FLIP` (P2) | read returns data with one bit flipped (no error) |
| `TORN_CUT` | power cut *during* operation k: apply as `PROG_FAIL_PARTIAL` / `ERASE_FAIL_PARTIAL`, then every later operation fails as after `sim_cut` |

Selection: by global operation index, by n-th occurrence of (type, block, offset range), or by a
predicate callback (e.g. "the program of a state word `FFFFFFC0`", "the first program into the
data area", "any read of block 3 during the mount"). Every op is logged (type, off, len, first
bytes) into a ring for failure reports. Also: per-block erase counters (for §8) and
`snapshot()/restore()` of the image + sim mode bytes (memcpy), so a cut sweep over one API call
restores the image taken before the call instead of replaying the whole history.

`nor_sim` today cuts *after* an operation only; torn cuts need a hook inside the program and erase
paths (or the wrapper applies the partial effect itself through `sim.data` and then calls
`sim_cut(sim, sim.ops)`).

### 1.2 Reference model (`tests/model.[ch]`) — needed by P0 tests

An in-memory file system with the driver's documented semantics:

- Tree of directories; names keyed by a *fold* of the name (case-insensitive lookup, D2), keeping
  the name as created. Fold = the firmware's (take it from node-sie-ffs's hash/fold as a black box,
  §6.1, or from a table generated once by that test).
- File: committed bytes, attributes, time. Write handles: mode, position, and a *private view*
  (committed bytes + its own unflushed writes). Readers and `stat` see committed bytes; the writer
  reads its private view. `flush`/`close` commits the private view (README: "until then the header
  on the flash is the file's as it was opened").
- For other handles' reads while a writer is open, the model returns a **set** per piece: the
  committed piece or the writer's piece (completed pieces go to flash before the header).
- Errors: same code as the driver must return (`EXIST`, `NOENT`, `NOTDIR`, `ISDIR`, `NOTEMPTY`,
  `NAMETOOLONG`, `INVAL`, `RANGE`, `ROFS`). For `NOSPC` the model does not predict *when*; when the
  driver returns it, the model must accept "operation had no effect" (or, for `write`, the
  documented partial result — pin this down with the author: does a short write return a count
  or an error, and what is the file afterwards?).
- **Allowed states after a cut** of API call X: the set {state before X, state after X}, refined
  per file:
  - untouched files and directories: byte-identical to the model;
  - a file written since its last flush/open: size ∈ {size at last durable point, new size}; each
    piece ∈ {durable piece, new piece}; bytes past the durable size that become visible must be
    the new bytes or zeros, **never bytes of an older generation** (the "stale bytes" class);
  - `O_TRUNC` open: {old, empty, new} (differences.md, W3);
  - rename/move: the file exists exactly once, under the old or the new name, with its content;
  - unlink/rmdir: present (whole) or absent;
  - after the driver's mount, nothing listed may fail to open (obj_check mends).
- Data generator: every write's bytes encode (file serial, generation, file offset) in a 16-byte
  repeating tag, so a wrong byte identifies where it came from (stale generation, other file,
  wrong offset).

### 1.3 Independent image checker (`tests/fsck.[ch]` or `tools/ffscheck.py`) — P0

Parses an image from `doc/stock-ffs.md` alone, not from `src/`, and checks the invariants the
driver must keep on every image it leaves (after clean unmount and after its own mount's repairs):

1. Block headers: name, state `FFFFFFF0` (or `C0` for a reclaim), at most one `C0`.
2. FIT entries in known states only; no entry at `FC`/`F0` with an entry under it (W5 `0xb1`);
   valid records inside their block; ELKA inline geometry per F3/F4 (second 16 bytes of every slot
   erased; heads in whole 1 KiB units; a data-area unit that is not all FF is in object mode).
3. **M2**: each block keeps at least one free slot between data and the lowest entry.
4. At most one valid record per id; ids even pairs; every id `< id_limit` (or `< 0xFFFF`).
5. Records 0, 1, 3, 4, 10, 11 present; record 0 per F11 for the volume's piece size.
6. Tree: from the root, every directory entry's id is a live header whose parent is that
   directory; entry hash = F9 hash of the header's name (hash from the node-sie-ffs oracle);
   exactly one entry per live header (except the documented transient "rename cut" case, which must
   be gone after the driver's mount); no two entries with names of equal fold in one directory.
7. **D3 safety**: no directory entry with id 0 and a live hash; no entry whose hash half is 0 with
   a non-zero id after the driver's mount; free entries all FF.
8. Chains: part prev/next consistent; a file's records: every non-last piece exactly `chunk_size`,
   last ends where the header's size ends (differences.md, "a file cut short"); header size = sum
   of data records after a clean close; directory chain parts each have their 256-byte record.
9. No record unreachable from the root (other than 0–4), after the driver's mount.
10. W6: the block with most free room can take every other block's live records.
11. SGOLD2: records the driver wrote start at even offsets.

The checker doubles as the oracle for synthetic images (§7): what it accepts on a firmware image
the driver must read identically.

### 1.4 Random operation driver and shrinker (`tests/rand_ops.c`) — P0

- Config space per run (from the seed): layout, `chunk_size` ∈ {256, 512, 1024, 2048, 4096},
  block size ∈ {64 KiB, 128 KiB, 256 KiB}, `nblocks` ∈ {3 … 12} (small, to force reclaims), index
  `n` ∈ {64 … 4096}, `id_limit` ∈ {0, small like 0x200, the stock values}, `scan_first` ∈ {0, 1,
  nblocks−1}, region rules on for ELKA.
- Operations, weighted: open (all flag combinations, existing/new, file/dir path), close, flush,
  read (len 0 … 3·chunk), write (len 0 … 3·chunk, `buf == NULL` sometimes), seek (all whences,
  negative, past EOF, near 2 GiB), truncate (shrink, grow, same, to piece boundaries ±1), unlink,
  mkdir, rmdir, rename (file, dir, across dirs, onto existing, case-only change, into own subtree),
  stat, set_time, set_attr, opendir/readdir (partial)/closedir, statvfs, gc(keep), set_clock,
  unmount+mount, readonly mount, and "cut here".
- Up to 8 handles open at once, of which up to 2 writers on the same file (in a separate weight
  profile, §5).
- After every op: compare result code and returned data with the model; every K ops and at the
  end: full tree walk (readdir + stat + read every file) against the model, fsck, fw_model.
- **Shrinking**: the run is a list of ops with parameters. On failure: ddmin over the op list
  (keeping open/close pairing valid), then shrink parameters (sizes halved toward boundaries,
  names shortened, fewer blocks, earlier cut index, fault index), then print a ready-to-paste C
  test (`seed`, config, op list). Replays are deterministic (fixed clock).
- Budgets: `make test` runs ~200 seeds × 300 ops; `make soak` runs unbounded with a seed counter.

### 1.5 Firmware-like image builder (`tests/ffsgen.py` or C) — P1

Builds volumes directly from `stock-ffs.md`, not through the driver, with knobs the driver never
uses: S75 byte-packed records at odd offsets, records in any block/order, deleted entries, all
journal states, firmware directory refresh results, FF-filled grown records. Validate the builder
by building a copy of a stock volume's tree and checking sieffsimg `hash` and node-sie-ffs give the
same answers. Where the S75's on-flash geometry is not spelled out in the doc, confirm it from the
stock S75 dump before building.

### 1.6 Seed corpus of real volumes — P0

The six stock volumes from `/workspace/fullflashes` (`EL71v41lg91.bin`, `S75v40lg1.bin`, offsets per
V1; S75 `FFS_0` with `scan_first = 32` over the covering run), plus images from the emulator
`phone-cuts` and `roundtrip` suites if kept. Loaded with `sim_load`; the model is seeded from a
read-only driver walk cross-checked once against node-sie-ffs (sieffsimg `hash` vs node-sie-ffs).

---

## 2. P0 — Randomized differential testing

### T1. Differential random ops vs model, with remounts (P0)
- **Property**: the driver's visible state equals the model after every op; results and error
  codes match.
- **Scenario**: §1.4 on (a) fresh formatted volumes, (b) each of the six stock volumes (§1.6).
  Remount (`unmount` + new `sieffs_volume_t` + new index/blocks arrays filled with `0xA5` garbage
  first) with probability 2 % per op and whenever no handle is open.
- **Oracle**: model equality; fsck and fw_model clean after every remount; `repairs == 0 &&
  mended == 0` and **zero flash operations** on every mount after a clean unmount.
- **Targets**: truncate/write interplay with pending pieces, writes past EOF, growth after shrink,
  deleted-entry reuse, readdir state, the stock S75 odd offsets, RAM index out of step.

### T2. Power cut at every flash operation of every API call (P0)
- **Property**: README's atomicity claim; the mount repairs to a state fw_model and fsck accept.
- **Scenario**: run T1's op list; before each mutating call (including `close`, `flush`, `read` —
  a read can flush a pending piece —, `gc`, `mount`), snapshot; for k = 1 … ops(call): restore,
  `sim_cut(k)`, run the call, discard the volume, then:
  1. fw_model on the raw cut image: boots (no W5 stop);
  2. readonly mount: visible state ∈ allowed set (§1.2), zero flash operations;
  3. rw mount: visible state ∈ allowed set; fsck clean; fw_model: boots, no change;
  4. mount again: zero operations;
  5. continue the random run from the chosen allowed state for 20 more ops (the model adopts the
     state the driver showed), with another cut sweep on the next call (**two-generation cuts**:
     the "stale bytes after a cut then grow" class needs the cut and the later grow).
  Repeat with `TORN_CUT` for every program and erase: prefixes of a state word (`FFFFFFFE`,
  `FFFFFFF8`, `FFFFFF30`… W2), half an entry, half a 1 KiB unit, half a directory entry
  (id written, hash not; hash written, id not), half an erase of a block being reclaimed.
- **Oracle**: as listed; plus untouched files byte-identical; tagged data shows no foreign bytes.
- **Targets**: stale bytes, dangling chain links after shrink, half-cleared entries, D3 hazard,
  reclaim resume.

### T3. Failed program / erase / read without a power cut (P0)
- **Property**: an operation the flash refused returns an error and leaves **RAM and flash in
  step**: the live volume's view equals the view after a remount, and the volume stays usable.
- **Scenario**: T1's run with one fault per call, swept over every flash op of the call
  (like T2): `PROG_FAIL`, `PROG_FAIL_PARTIAL`, `ERASE_FAIL`, `ERASE_FAIL_PARTIAL`, `READ_FAIL`.
  After the failing call:
  1. walk the live volume (no remount) → view L; the call's result must be an error (not 0) unless
     the driver recovered (then L = post state);
  2. retry the same call with no fault → must succeed (or `NOSPC`), and the model takes the post
     state; NOR/region rules not broken by the retry (a retry over half-programmed bytes breaks
     them);
  3. 30 more random ops, then unmount, remount → view R; L-derived model = R; fsck, fw_model clean.
  Special cases: failure in the mount's own repairs (mount must fail or go read only, never
  delete); failure while a reclaim moves records (block must not be erased before its records are
  safe); failure of the erase of a reclaimed block (the block must not be used as spare as if
  erased); failure in `close` of a file with pending data (handle must remain closable / data
  retryable, not lost silently with return 0).
- **Targets**: "failed program left RAM out of step", lost data on error paths, reuse of a block
  whose erase failed.

### T4. Mount under read faults never destroys data (P0)
- **Property**: a mount that cannot read something deletes nothing it cannot prove dead.
- **Scenario**: for each image in {T1 end states, stock volumes, T2 cut images}: count the
  mount's reads R; for i in 1 … R (sample 200 if large): `READ_FAIL` on read i (one-shot and
  sticky), mount rw. Then mount again without faults (rw).
- **Oracle**: the first mount returns an error or mounts read only, or mounts with the full
  state; in all cases the second mount's view equals the image's true state (from a fault-free
  readonly mount beforehand) — no file, directory or byte missing. Also: compare the set of
  flash programs the faulty mount did against the set a fault-free mount would do: must be a
  subset.
- **Targets**: "orphan sweep deleted live files when a directory read failed" — generalized to
  every repair (W4 duplicate deletion, `FC/F0` entry deletion, mends, block formatting).

---

## 3. P0/P1 — Metamorphic tests

### T5. Remount and mount idempotence (P0)
- After **every** image the test suite produces (all groups, add a hook in the common teardown):
  mount → unmount → mount: the second mount does **0** programs and erases and reads the same
  tree; `readonly` mount does 0 operations always, even on cut/damaged images.
- After a cut: mount (repairs) → cut at every op of the *repair* → mount again → … three levels
  deep. Final state identical whichever level was cut; each level's fw_model verdict "boots".
- `scan_first` metamorphic: a clean image mounted with each `scan_first` ∈ [0, nblocks): same
  tree, 0 writes. A cut image: the record kept per id = fw_model's for that `scan_first`.
- **Targets**: non-idempotent repairs, repairs that themselves leave W5 states when cut.

### T6. Same content, different operation sequences (P1)
Pairs that must give the same visible state (and, where noted, the **same image bytes** with a
fixed clock on a fresh volume):
- file written in 1 call vs `chunk−1` + 1 vs 1-byte calls vs random splits → same image (W3:
  cost independent of calls); same with a `flush` after every call → same visible state, more
  records;
- `write(NULL, n)` vs `write(zeros, n)` → same image; `truncate(grow)` vs `seek`+`write` zeros vs
  write past EOF (hole) → same visible content;
- overwrite in the middle vs read-modify-rewrite the whole file → same content;
- `O_TRUNC` + write vs `unlink` + create vs `truncate(0)` + write → same content;
- rename a→b→a, mkdir/rmdir, create/unlink cycles → same visible state as before, and the number
  of valid records and directory records returns to its starting value (bounded growth);
- same op list on ELKA vs SGOLD2, and with chunk 256 vs 4096 → same visible state and same error
  codes (except `NOSPC`);
- same op list with remounts inserted at random quiescent points → same visible state;
- same op list with `gc(0)` inserted anywhere → same visible state; `gc` on a volume with nothing
  dead → returns 0, does 0 ops.
- **Targets**: pending-piece bugs, header-vs-data size mismatches, allocation leaks.

---

## 4. P1 — Boundary sizes

### T7. File size × piece × layout grid (P0 for the sweep, cheap)
- For each layout × `chunk_size` ∈ {256, 512, 1024, 2048, 4096}: sizes S ∈ {0, 1, 15, 16, 17, 31,
  32, 33, 511, 512, 513, 1023, 1024, 1025, 1024+511, 1024+512, 1024+513, 2047, 2048, 2049, C−1, C,
  C+1, 2C−1, 2C, 2C+1, 3C+17} (C = chunk). ELKA: F3's boundaries are per record, so the record
  sizes that matter are the last piece's size and the header (28+2·len) and directory (256)
  records.
- Operations per S: create with S; grow S→T and shrink S→T for every pair (T from the same list,
  by `truncate`, by write past EOF, by `O_TRUNC` rewrite); overwrite one byte at 0, S−1, each piece
  boundary ±1; append 1 byte; read at every boundary with len crossing it.
- **Oracle**: model content; fsck rule 8 (last record ends at file end, non-last pieces full);
  ELKA geometry rule 2; region rules; fw_model; remount equality. Each with a power-cut sweep on
  the shrink and grow (T2 machinery).
- **Targets**: inline/head split errors, shrink-to-one-piece chain link, grow from a short last
  record.

### T8. Block fill boundaries (P1)
- Fill one block record by record with record sizes chosen so that the next FIT slot lands
  exactly at (a) the M2 slot, (b) one slot above, (c) data end = next slot; ELKA with heads that
  end exactly at a 1 KiB unit under the FIT. Then one more record of each size class.
- **Oracle**: fsck M2 and W6; the record goes to another block or a reclaim; fw_model boots.

### T9. Nearly full volume (P0 within T1 profile, P1 standalone)
- Fill to `NOSPC` with files of random sizes (and with one huge file), then: every op kind once,
  with power-cut sweeps: overwrite in place, grow by 1, shrink, rename (needs a new header record),
  mkdir, create in a directory whose last record is full (needs a new part + directory record),
  unlink (must always succeed on a full volume), `gc`, remount.
- **Oracle**: an op that returns `NOSPC` had no effect (model unchanged, remount equal); after
  freeing X bytes, a write of X − overhead succeeds; `statvfs` free never above what can be
  written and never negative/wrapped; unlink never `NOSPC`; fw_model W6 holds at every step.
- **Targets**: partial effects of a failed write, reserve accounting, W6 regressions.

### T10. Names and paths (P1)
- Name lengths in UTF-16 units: 1, 125, 126 (ok), 127 (`NAMETOOLONG`); made of 1-, 2-, 3- and
  4-byte UTF-8 characters (63 astral characters = 126 units ok, 64 = 128 refused; 62 astral + 1
  BMP + … exactly 126). Path of 511 and 512 bytes; component counts up to the path limit.
- Invalid UTF-8 → `INVAL`: overlong encodings (`C0 AF` is an overlong `/`!, `E0 80 AF`),
  encoded surrogates (`ED A0 80`), lone continuation bytes, truncated sequences at the end of the
  path, `F5`–`FF`, code points above U+10FFFF, embedded NUL is the end of the C string.
- Characters the firmware treats specially (D2): `\`, `*`, `?`, `:` in a name; `.` and `..`
  (ordinary names per differences.md, so `/a/..` is a directory named `..`); empty components
  (`//a`, `/a/`), no leading slash, root operations (`unlink("/")`, `rmdir("/")`, `rename("/", …)`,
  `open("/")`). Decide and assert: names the firmware cannot reach (containing `\`, path over 127
  units) are refused or documented.
- `stat`/`readdir` output buffer: 126 units of 3-byte BMP characters, of surrogate pairs, of lone
  surrogates read from a foreign image (§7) — no overflow (ASan), output valid or documented.
- **Targets**: name-length off-by-one, conversion overruns, names unreachable from the phone.

### T11. Id and index limits (P0)
- `id_limit` small (0x40, 0x100): create files/pieces until ids run out → `NOSPC` (not a crash, not
  an id ≥ limit on flash: fsck rule 4); delete one file, create again (wrap, F10); 100 000
  create/delete cycles with ≤ limit/4 live → never fails. A sparse file: `seek(200 MiB)` +
  `write(1)` on a small volume — the chain's ids per piece (differences.md: two per piece) must
  fail cleanly.
- Index `n` small (64): live records at exactly `3n/4 − 1`, `3n/4`, `3n/4 + 1` reached by (a) creates,
  (b) writes that add pieces, (c) a power cut that leaves both the old and new record of an id
  valid (W4 duplicate), (d) mount of a foreign image with that many records, (e) a mkdir whose
  directory needs a new part. The driver must refuse the op that would cross the limit; a volume
  the driver wrote must **always** remount (`OVERFLOW` on mount only for foreign images).
- Index churn: n = 64, 1 000 000 create/delete/rename ops with ~40 live records → lookups stay
  correct, no hang (op budget per call: reads ≤ bound), mount after it fine. (Open addressing
  with deletion: tombstone accumulation or broken probe chains.)
- `sieffs_scratch_size()` and `sieffs_piece_size()` buffers placed at the end of a guard page
  (mmap + mprotect) or as exact-size ASan allocations; `scratch_size` one less → `OVERFLOW` at
  mount, not an overrun.
- **Targets**: "full index made the volume unmountable", id wrap bugs, buffer overruns.

### T12. Block counts and geometry (P2)
- `nblocks` ∈ {1, 2, 3, 1024, 1025}; block sizes 64/128/256 KiB, a block size not a multiple of
  1 KiB (should be refused). `scan_first ≥ nblocks` (refused). 1024 blocks: the mount's marks in
  the index values' top bits (differences.md) with ids near 0xFFFE.
- Erase counter 0xFFFE/0xFFFF in headers (built with §1.5): reclaim increments and wraps as the
  firmware does; W2's "half way between lowest and highest" for a block formatted at mount when
  counters straddle the wrap.

---

## 5. P0 — Handles and concurrency

### T13. Open handles vs namespace changes (P0)
Each scenario on both layouts, file sizes 100 B and 3 pieces, with pending (unflushed) data and
without, then close, remount, fsck, fw_model:
1. `unlink` of a file open for writing, then `write` + `close` through the handle → the file stays
   deleted (or unlink returns an error — pick one and assert); **then create a new file that reuses
   the freed ids** (small `id_limit` forces reuse) and only then close the old handle: the new
   file must be intact. Same with a reader handle (read after unlink → error or old data, never the
   new file's bytes).
2. `rename` (same dir and across dirs) of a file open for writing, then write + close → the file is
   under the new name with the written data; the close does not restore the old name/parent.
3. `set_attr`/`set_time` on a file open for writing, then close → the attribute change is not
   undone by the close's header write (or the documented rule holds).
4. `rmdir`/`rename` of a directory being read with `opendir`, then `readdir` → error or end, no
   read of freed records; `rename` of a directory into its own subtree → `INVAL` (cycle; else the
   subtree becomes unreachable and the mount's orphan sweep deletes it).
5. `readdir` while creating and deleting entries in the same directory (including growth to a new
   part, and reuse of deleted slots): every entry that existed throughout is returned exactly
   once.
6. `format` / `unmount` with handles open → refused or handles invalidated; operations on those
   handles afterwards return an error, no writes.
- **Targets**: id reuse through stale handles, header rewrites from stale handle state, cycles.

### T14. Several handles on one file (P0)
1. Writer + reader: the reader's reads during the writer's life ∈ the model's piece-wise set
   (§1.2); after the writer closes, a reader opened afterwards sees the new content; a reader
   opened before sees new content or the old size — pin down and assert.
2. Two writers on one file, interleaved writes to the same piece, different pieces, and one
   truncating while the other has a pending piece beyond the new end; close in both orders.
   Minimum oracle: no corruption (fsck clean, chain consistent), size ∈ {A's, B's}, every byte ∈
   {original, A's, B's} at its own offset, pieces touched by only one writer have that writer's
   bytes.
3. Writer handle reads its own pending data at every offset (read flushes the piece per the
   header comment), seeks back, truncates below the pending range, then writes again.
4. Random: §1.4 with the "multi-handle" weight profile and the set-valued oracle.
- **Targets**: "two write handles losing data", truncate after unflushed write.

### T15. API misuse (P1)
Every call with: a closed handle, a handle never opened (zeroed and `0xA5`-filled), a double
close/closedir, a handle of an unmounted volume; `write` on `O_RDONLY`, `read` on `O_WRONLY`;
`O_WRONLY` with `piece == NULL` → `INVAL` (known), `O_RDONLY` with `piece == NULL` → fine;
`O_EXCL` without `O_CREAT`; `O_TRUNC` on `O_RDONLY`; unknown flag bits; `open` of a directory;
`opendir` of a file; `mkdir` of an existing file; `rmdir` of a file; `unlink` of a directory;
`seek` to negative, `SEEK_CUR` underflow, `SEEK_END` past 2 GiB − 1, `INT32_MIN`; `truncate`
to 0x7FFFFFFF and 0x80000000; `write` whose end passes 2 GiB − 1 (`RANGE`, position unchanged);
`read`/`write` of len 0 and of len 0xFFFFFFFF; `set_attr` setting or clearing `SIEFFS_ATTR_DIR`
(must not turn a file into a directory) or bit 15 (root); `sieffs_fat_time` with out-of-range
fields; mutating calls on a read-only mount (`ROFS`, 0 flash ops); mount over a `sieffs_volume_t`
still mounted; `cfg.index.n` not a power of two, 0; `cfg.name` of 9 bytes; `chunk_size` 128, 3000,
8192.
- **Oracle**: documented error code, no flash operation on error, ASan quiet, volume intact.

---

## 6. P1 — Interoperability with the stock firmware

### T16. Name hash and case folding, exhaustive (P1, high yield for its cost)
- For each BMP unit u (65 536) create name `"x" + u` (and `u` alone, and `u u`, for the previous
  unit's shift in F9) in a scratch directory (valid UTF-16 only; surrogates in pairs), read the
  hash the driver wrote from the directory record (low half of the entry's second word), and
  compare with node-sie-ffs's hash of the same name run as a black box. Also 100 000 random names
  of 1–126 units mixing scripts.
- Case-insensitive lookup: for each u with fold(u) ≠ u (from the oracle), create with u, `stat` with
  the other case form: found; create the other form: `EXIST`. Cover Latin-1, Latin Extended
  (U+0178 Ÿ, U+0130/U+0131, ſ), Greek (final sigma), Cyrillic, Armenian, fullwidth (U+FF21–FF5A,
  known), Kelvin/Ångström signs, Deseret (surrogate pairs: folds per unit or not).
- **Hash collisions**: from the hashes harvested above, pick names of equal hash and different
  fold; create both in one directory, open/stat/rename/unlink each → the right file every time.
- **Targets**: fold mismatches with the firmware (phone cannot open the driver's files), lookup
  relying on the hash alone.

### T17. fw_model verdict after every operation (P0, cheap: a hook)
In T1/T2/T3/T7/T9 runs, after every API call (not only at unmount): snapshot the image as a cut
right after the call would leave it, and run fw_model: boots; and after the driver's mount on it,
"no change". Plus fsck rule 7 (D3: no id 0 under a live hash) at **every flash operation** — a
cheap scan of the touched directory record inside the flash wrapper.

### T18. Synthetic firmware-like images (P1, needs §1.5)
For each image: readonly mount view = fsck's view = node-sie-ffs's view; rw mount: no write unless
the doc says the firmware would repair it; then T1's random ops (200) on top, fsck + fw_model
clean, and the untouched foreign files byte-identical at the end.
1. S75 byte-packed records at odd offsets, records of 1 and 3 bytes, `end_pad`; then overwrite,
   grow, shrink, delete those files (odd-offset programs, known class) and reclaim their block.
2. Journal states (stock-journal.md): record 1 with an entry at `3333` for each op 2–11; at `FFFF`
   with op/id programmed; all 20 at 0; entry 19 in progress; record 2 present (4 and 24 bytes);
   record 4 with ids. Driver: no mends while an op is in progress (differences.md), records 1/2/4
   untouched byte for byte, and fw_model boots after the driver wrote on.
3. Directories as the firmware leaves them: entries `00000000 FFFF0000` (D3 cleared), refreshed
   records with all-FF entries between live ones, an entry with id 0 and live hash (driver must
   not reuse slot 0 the firmware would overwrite), directory chains of 3 parts with an empty
   middle part, a part whose 256-byte record is missing (op-2 replay leftover), 32 live entries
   exactly (full first record) then a create.
4. Files as the firmware leaves them: pieces grown by op 8 (records full of `FF`, not zeros);
   a last record shorter than the header's size (header behind data, and ahead of data); a
   missing middle data record; a part whose prev link is wrong; a 0-byte file with a data record;
   a file whose header has `next` → a nonexistent part. Reads: defined result, no crash, no hang
   on a chain loop (part A → B → A).
5. Blocks: one with header `FFFFFFC0` mid-reclaim with copies of some records elsewhere (B4); two
   `C0` blocks (→ read only); a block of another volume's name inside the run (left alone);
   erased block; header with counter 0xFFFF; a block in which the firmware filled the last slot.
6. Names: a name with a NUL unit (listed cut, not openable, never damaged by writes in the same
   directory); name length 127/200/0xFFFF in a header (corrupt) → the record is not taken as a
   header; lone surrogates.
7. Record 0 variants: 4096-byte pieces with the last word `0x80003615`; record 0 missing
   (cfg.chunk_size used); record 0 differing (what does the driver do? the firmware treats the
   volume as not initialised).
8. The six stock volumes with a cut of the *firmware's* own operations (built per the journal
   spec: a create without its entry, an unlink with entry cleared, a rename with source cleared and
   no new entry): the driver mounts, mends nothing while the journal entry is at `3333`, and leaves
   the image so that fw_model still boots.

### T19. Round trip with node-sie-ffs as second reader (P2)
After every T1 seed's end state: node-sie-ffs reads the image; tree and per-file FNV hashes equal
sieffsimg `hash`. And node-sie-ffs-written images (its own random writes, its `move()` order
included) through T18's checks.

---

## 7. P1 — Fuzzing images

### T20. Mount/walk fuzzer (P1, libFuzzer + ASan/UBSan)
- Input: a small volume (3–4 blocks of 64 KiB) seeded from fresh, T2 cut, and §1.5 images; a
  structure-aware mutator flips FIT fields (state, id, size, offset), directory entries, header
  name lengths/parents, part links, block header names/counters; plus raw bit flips (1→0 only, and
  arbitrary).
- Run: readonly mount + full walk + read of every file; rw mount + 20 ops from the input's tail.
- **Oracle**: no crash, no hang (flash reads per mount ≤ c · image size; per walk ≤ c · records ·
  depth), readonly mount writes nothing; when fw_model says the firmware boots the image *without
  change*, the rw mount must also write nothing; when fw_model says it changes something, after
  the driver's rw mount fw_model says "no change"; never an id ≥ limit written.
- Also a deep tree: 2 000 nested directories built by renames (deeper than any path allows), then
  mount on a thread with a 16 KiB stack (the NuttX budget) — the tree walk must not recurse per
  level.

---

## 8. P1 — Long-run wear and aging

### T21. Steady-state aging (P1, `make soak`)
- Volume of 16 blocks; live set 60 % of `capacity_usable`: 10 % hot files rewritten constantly
  (random sizes, overwrite in place, append, truncate), 90 % cold files never touched; also a
  workload of many tiny files in one directory and a workload of one large file rewritten in the
  middle. 10⁶ ops, remount every 10⁴, a random cut every 10⁵.
- **Measure and assert**:
  - no `NOSPC` while live bytes + the request ≤ the documented limit (reclaim always makes
    progress); `statvfs` free consistent with what can be written;
  - bounded growth: valid records, directory records per directory (≤ ⌈live entries / 32⌉ + 1),
    `dead_bytes` before reclaims, mount reads and mount time stay flat over the run (compare first
    and last 10 % windows, ratio ≤ 1.2);
  - erase spread: report max − min erase count per block and erases per MiB written; assert no
    block erased more than X× the mean among blocks that are reclaimed (cold blocks never
    reclaimed are reported, and decide with the author whether static wear levelling is wanted);
  - write amplification (bytes programmed / bytes written by the API) bounded and stable;
  - fsck/fw_model clean at every remount; model equality at the end.

### T22. Cost scaling (P1, extends `cost`/`perf`)
Using `sim.reads`, `sim.programs`, `sim.erases`, for N and 4N: create N files in one directory;
open/stat the last of N; readdir of N entries; unlink all N; seek+read backwards through a file of
N pieces in 512-byte steps; random-offset reads; append to a file of N pieces; truncate a file of N
pieces to 1 byte; rename in a directory of N; mount of N records; gc of a volume of N dead records.
- **Oracle**: ratio(4N)/ratio(N) ≤ 5 for linear operations and ≤ 1.5 for those that should be
  constant per call (append one piece, open of the k-th file amortized, sequential reads per piece).
- **Targets**: quadratic creates/readdir (known) generalized to every path walk and chain walk.

---

## 9. P1 — Format and mount edge cases

### T23. Format with cuts and faults (P1)
- `sieffs_format` with a cut at every op and a torn erase of each block; then mount: either
  `formatted() == false` (read only) or an empty, complete volume (records 0, 1, 3, 4, 10, 11 per
  M1); `format` again succeeds; fw_model boots on the complete one. `ERASE_FAIL` on one block →
  error returned, no volume that half-mounts.
- Format of a run holding another volume's blocks and garbage; format while files are open (T13).
- Mount of an all-zero image, of an image with random bytes, of an image that is one volume's
  blocks shifted by one block.

---

## 10. Order of work

1. §1.1 fault flash, §1.2 model, §1.3 fsck, §1.4 random driver with shrinker (one week of work;
   everything else plugs into them).
2. T1, T2, T3, T4, T5 (mount-twice hook), T17 hooks, T13, T14, T11 — the P0 set.
3. T7, T9 sweeps; T16 hash; §1.5 builder and T18; T20 fuzzer.
4. T21/T22 soak and cost; T6, T8, T10, T12, T15, T19, T23.

Each failure found: shrink (§1.4), add the printed case to `tests/` as a regression in the group it
belongs to, and note the bug class here.
