# The EL71 v45 FFS operation journal (records 1, 2, 4): specification

Source: the EL71 v45 firmware, read-only decompilation and disassembly.
Function addresses are given for every fact. "Deduced" marks a conclusion drawn from
several functions rather than read in one place. Record ids are the FFS record ids of
`stock-ffs.md`; all integers little-endian.

## 0. Primitives (what each write helper does on the flash)

The FFS file layer queues requests to the record layer (`FFS_EnqueueRequest`); the request
state machine `FFS_ProcessRequestStateMachine` (a0573ffc) executes them in FIFO order per
volume. Every completion callback below treats any non-zero status as fatal.

| Helper | Request | Effect on the flash | Completion |
|---|---|---|---|
| FUN_a0565934(id, buf, off, len) | 0xd (a04f2e18) | in-place program of `len` bytes at `off` of record `id` | async, default callback LAB_a04f5284: status ≠0 and ≠0x22 → `blk_error(0xa03)`, fatal (bit 15 clear) |
| FUN_a05658f4(id, buf, off, len, tag) | 0xd | same, in place | async; callback a0565e34: status ≠0 → fatal pickoff (FUN_a0564ff8 "D:%d, FM:%d, A:%d, R:%ld"); posts message (0x4600, tag) to the FFS task |
| FUN_a05659d8(id, value32, off) | 0xd, 4 bytes | in place | synchronous (spins on DAT_a8e2f268); error fatal |
| FUN_a0565974(id, value, off) | 0xd, 2 bytes (low half of value) | in place | synchronous; error fatal |
| FUN_a056581c(id, buf, size, tag) | 0xf (a04f32d4), offset 0, length = size | whole record written as a new record (old one of the id, if any, replaced and deleted, W1) | async, a0565e34 tag |
| FUN_a0565864(id, buf, size) | 0xf | same | async, default callback, no message |
| FUN_a0565a3c(id, size, tag) | 0xf with data NULL, length 0 | **new record of `size` bytes holding nothing programmed: all `FF`** (see below) | async, a0565e34 tag |
| FUN_a05655a0(obj, tag) | 0xf | writes a header (28+2·len bytes; requires word1 = FFFFFFFF, parent ≥10, len ≥1) or a part (12 bytes; prev ≥10) whole | async, tag |
| FFS_WriteObjectRangeAsync = FUN_a05658b4(id, buf, off, len, tag) | 0x10 (`FFS_QueueWriteEntryRange`) | copy-on-write: new record = old bytes with `len` bytes replaced at `off` (size grows to off+len if larger); if the record does not exist, a new record of off+len bytes with FF before `off` | async, tag |
| FUN_a0565b20(id, newsize, tag) | 0x11 (a04f3408) after size check (must grow) | copy-on-write resize: old bytes + FF up to newsize | async, tag |
| FUN_a0565aac(id, newsize, tag) | newsize 0: delete (request 10, tag); else 0x11 (must shrink) | new record of the first `newsize` bytes | async, tag |
| FUN_a0565b84(id) | 10 (a04f2cf0) | delete record | synchronous |
| FUN_a0565a84(id, tag) | 10 | delete record | async, tag |

**"No data" record (request 0xf with NULL data)**: in states 0xf/0x10 of a0573ffc, when the
record exists, the program list is built only from old ranges before `offset` (skipped for
0xf) and the new bytes (length 0), so nothing is programmed into the data; when it does not
exist, state 9 programs data only when data ≠ NULL and length ≠ 0. The record's bytes are
therefore erased flash: **all `FF`**. So `FUN_a0565a3c(1, 0xa0)` leaves record 1 = 160 × `FF`
(every state, op and id `FFFF`/`FFFF`/`FFFFFFFF`), `FUN_a0565a3c(4,100)` 100 × `FF`, a
directory record `FUN_a0565a3c(d+1, 0x100)` 256 × `FF`.

**In-place (request 0xd) rules** (a0573ffc case 0xd, compare FUN_a8fae354: result 0 =
identical, 1 = only 1→0 changes, 2 = a 0→1 change; FUN_a8fac39c = range all FF):
- record does not exist → callback status 0x13 → fatal;
- range beyond the record's size → status 0x14 → fatal;
- bytes in the inline part (all records ≤ 512 bytes, i.e. every journal, header, part and
  directory record): compared over the inline geometry; result 2 → status 0x15 → **fatal**;
  otherwise programmed in place (identical bytes are re-programmed, harmless);
- bytes in the data area (1 KiB units): if the covering units are all FF → programmed in
  place; identical → no flash operation; result 1 → converted into request 0x10
  (copy-on-write new record); result 2 → status 0x15, fatal.

So every journal-related in-place write may only clear bits; one that would set a bit stops
the phone.

## 1. RAM state

- `DAT_a8e2f470[drive]` = **J**, the journal slot (0..19). Written only by FUN_a0567848 (mount)
  and the end routines.
- `DAT_a8e2f484[drive]` = **K**, the next free index of record 4 (0..25). Written by
  FUN_a0567848 (0 when a replay is started), FUN_a05679dc (append/compaction), FUN_a0567ee4
  (reset to 0).
- `DAT_a8e2f498 + drive*100` = RAM copy of record 4 (25 u32). Loaded from the flash only by
  op-1 replay (FUN_a05683fc); updated in RAM by FUN_a05679dc and FUN_a0567f20.
- `DAT_a8d9b234` bit 0 = an entry is open (set in FUN_a0567b68 after the FFFF/op/id write,
  cleared by every end).
- `DAT_a8e2f468` = 8-byte entry staging buffer (state u16, op u16, id u32).
- Ids are "valid" when `id >= 10 && id <= 0xFFFFFFFC && id even` (test repeated in
  a0567cb8, a05679dc, a05683fc, a056bbfc, ...).

Initial J at power-on: not set anywhere except FUN_a0567848; if that is not reached (records
10, 11 or 1 missing or record 0 bad, a04eac74) or record 1 is not 0xa0 bytes, J keeps its
previous RAM value (presumably 0 from zero-init RAM; the init of that RAM was not checked).

## 2. Record 1 (the journal) — begin, end, mount

Entry i at offset 8·i: u16 state, u16 op, u32 id.

### Begin: FUN_a0567cb8(op, id, rec2_ptr, rec2_len, rec4_id, handler, cont) (a0567cb8)
Sets the handler `DAT_a8d9b1fc = handler`, `DAT_a8d9b238 = cont`. Flags:
bit0 = id valid, bit1 = rec2_ptr ≠ 0, bit2 = rec4_id valid. Then, in this order:

1. **FUN_a0567b68** (only if bit0): if J > 19 → fatal ("D:%d, Jx:%d, Mx:%d"). Program entry J
   in place, 8 bytes `FFFF, op, id` (FUN_a0565934, offset 8·J, no tag). Set
   `DAT_a8d9b234 |= 1`. Program state `0x3333` in place, 2 bytes at 8·J: with FUN_a05658f4
   tag **0x52** when no other flag is left, else FUN_a0565934 (no message).
   (The FFFF state in the first write programs nothing; only op and id bits are programmed.)
2. **FUN_a0567aac** (only if bit1): if record 2 exists → non-fatal pickoff 6 (fatal if the
   pickoff is configured so) and synchronous delete of record 2. Then record 2 is written
   **whole as a new record** of `rec2_len` bytes from `rec2_ptr`: FUN_a056581c tag **0x52**
   when bit2 is not set, else FUN_a0565864 (no message).
3. **FUN_a05679dc** (only if bit2; fatal pickoff 9 if bit2 missing or other bits left):
   - if K < 25: `cache[K] = rec4_id`; program 4 bytes in place at offset 4·K of record 4
     (FUN_a05658f4 tag **0x52**); K++;
   - else (compaction, FUN_a056792c): a 25-word buffer filled with FF; every *valid* id of the
     cache copied in order (zeros and invalid words dropped); `rec4_id` appended after them;
     K = count+1; cache = buffer; record 4 **rewritten whole** (100 bytes, FUN_a056581c tag
     **0x52**). If all 25 cache words are valid ids, the new id is stored one word past the
     100-byte stack buffer (stack overwrite) and is lost; K becomes 26 (then every later
     append goes through compaction again). Deduced from the code at a056792c.

A begin with an invalid id (op 0, see §5) writes no journal entry, only steps 2/3.
Exactly one of the steps ends with a tag-0x52 message; the operation's handler continues
on (0x4600, 0x52).

### End: FUN_a0567d64 (a0567d64), also inlined identically in FFS_ContinueRename,
FUN_a0565eac, FUN_a0567f88, FUN_a056a73c, FUN_a056ac54
1. if record 2 exists → delete it (synchronous FUN_a0565b84);
2. if J < 19: program state `0x0000` in place, 2 bytes at 8·J (FUN_a05658f4 tag **0x53**);
   J++;
3. else (J == 19): J = 0; **record 1 rewritten whole: 160 bytes of FF** (FUN_a0565a3c(1, 0xa0)
   tag **0x53**). Entry 19 never receives state 0.
4. `DAT_a8d9b234 &= ~1`.
Generic completion FUN_a04ea544 calls FUN_a0567d64 when bit 0 is still set.

### Mount: FUN_a04eac74 message 0x3d → FUN_a0567848(drive) (a0567848)
Requires record 0 valid (a0565d0c) and records 10, 11, 1 to exist; otherwise the drive goes
to state 2 without journal processing.
- Reads record 1; if the read fails or its size ≠ 0xa0 → return -0xbb (no replay; J
  unchanged).
- For i = 0..19: J = i; if state(i) ≠ 0:
  - state 0x3333 → replay op(i);
  - state 0xFFFF and 0 < J < 19 → FUN_a056782c(J-1): program `0x0000` at 8·(J-1) in place
    (FUN_a04f2e18, default callback). Entry J-1 is already 0 (it is before the first
    non-zero entry), so this re-programs zeros: no change. Then op := 1.
  - any other state (also FFFF with J = 0 or 19) → op := 1.
  Allocates the 0x3ac replay context (DAT_a8d9b248: +0 state/op word, +4 id, +8 record-4 cache
  pointer), sets **K = 0**, returns -0xbc (replay; drive state 3, message 0x40 →
  FUN_a05693a4).
- All 20 states 0 → J = 19 at loop exit, return -0xbb, no replay. The next begin would then
  program FFFF over state 0 at entry 19: a 0→1 change → status 0x15 → fatal (deduced; the
  stock firmware itself never leaves all 20 states 0).

Consequence (deduced): after any normal session the entry at J is untouched FF, so **every
boot replays op 1** at that J, ends it (state 0, J++), and so consumes one slot per boot.

### What the format writes (FUN_a05666e0, "format" handler; tags in brackets)
Record 0 whole, 20 bytes (FUN_a04eac18 config) [0x4d] → record 3 whole, 8 bytes: u32 FAT time
(FUN_a056bb44), u32 1 [0x55] → **record 1: 160 × FF** (FUN_a0565a3c(1,0xa0)) [0x4e] →
**record 4: 100 × FF** (FUN_a0565a3c(4,100)) [0x58] → root header (FUN_a0566ac4 builds it,
name `\`, length 1; FUN_a05655a0) [0x47] → its directory record id+1: 256 × FF [0x48].
So the "twenty pairs 0x00050000/ids 150..188, last 0x00053333" of `stock-ffs.md` M1 is **not
what the format writes**: read as entries it is states 0/op 5 for entries 0..18 and state
0x3333/op 5/id 188 at entry 19, i.e. a snapshot taken while the 20th create (since the last
wrap) was in progress. Likewise record 4 "110, 128, zeros, 0x144" is runtime content (ids
appended at open, zeroed at close), not the format's.
The first boot after a format finds entry 0 at FFFF → J = 0, op 1 replay, end → entry 0
state 0 (op/id stay FFFF/FFFFFFFF), J = 1.

## 3. Record 2 and record 4 contents

- **Record 2** exists only while an op 8, 9 or 11 entry is open: created whole (new record)
  at begin step 2, deleted at end step 1. Sizes: 4 bytes (ops 8, 9), 0x18 bytes (op 11).
  - ops 8/9: u32 = the file object's offset within its current piece (`obj+0x10`) at begin.
  - op 11 (0x18 bytes; write context created by FUN_a056ccf4 with these bytes set to FF and
    u16 +0x14 = 0, then filled in by FUN_a056cdcc/FUN_a056cbd8/FUN_a056c6c8):
    | Off | Size | Meaning |
    |---|---|---|
    | +0x00 | u32 | R0: the node being replaced (the current node `obj+8`), or FFFFFFFF when a new part is appended after a full piece (flag 0x40) |
    | +0x04 | u32 | R1: last old node of the overwritten range (FUN_a056cbd8), else FFFFFFFF |
    | +0x08 | u32 | R2: node following the overwritten range, else FFFFFFFF |
    | +0x0C | u32 | R3: id of the new first node (new part, or new header when flag 0x20) |
    | +0x10 | u32 | R4: FFFFFFFF at begin; later programmed in place = last new node |
    | +0x14 | u16 | flags F (FUN_a056cbd8): 0x20 = replace the header (write position inside the first piece); 0x41 = current piece full (0x40 append, 1 link); 3 = replace a middle node (1 link prev.next, 2 detach R0); `|0x1c` when the new data ends in fewer pieces than the old (4, 8, 0x10: splice R4↔R2) |
    | +0x16 | u16 | FFFF at begin; programmed in place `0x33CC` = all new data written |
- **Record 4** (100 bytes, 25 u32): ids appended at begin step 3 for: op 5 (new file id),
  op 6 (file id), op 0 (file id on open-for-write without truncate), op 11 (new id, when
  ctx[0x52] ≠ 0 — where ctx[0x52] is set was not found). Zeroed in place (4 bytes 0 at its
  index, synchronous FUN_a0567f20 → FUN_a05659d8) on close (FUN_a0564274 after the header
  size write; FUN_a0564354 when the file is not dirty) and, in op 11, for the old header id
  when ctx[0x52] ≠ 0. Reset to 100 × FF as a new record (FUN_a0567ee4, tag 0x58, K = 0) at
  the end of every op-1 replay. Compaction: §2 step 3.

## 4. Per operation

Common: "begin" = §2 begin, "end" = §2 end. "dir entry write" = FFS_WriteDirectoryEntry mode
2 (a056afa0): 4-byte id in place at 8·slot (sync), then u16 hash in place at 8·slot+4 (sync);
+6 stays FFFF. "dir entry clear" = FFS_ClearDirectoryEntry (a056b070): u16 0 at 8·slot+4,
then u32 0 at 8·slot (both in place, sync). Slot > 32 → non-fatal pickoff, error.

### Directory free-slot handling (used by create, mkdir, rename, op 11 header replace)
FFS_FindFreeDirectoryEntrySlot (a056ba4c), walking the directory chain (header, then parts via
word +8): per node record (node+1), the first slot with id FFFFFFFF → 0; else the first slot
with id 0 → -0xb8 (that node); else next node; chain end → slot 0, -0xbd.
- 0 → use that node/slot.
- -0xb8 → **refresh** of that node (FUN_a06284a8 + FUN_a06284d4): read node+1 (fatal pickoff
  0xb if unreadable); every slot whose u16 at +4 is 0 becomes id FFFFFFFF and u16 +4 FFFF
  (+6 untouched, so the entry is all FF); the chosen slot = the lowest such slot, **0 if
  none**; node+1 is rewritten whole (FUN_a056581c, 256 bytes, tag 0x48) even when unchanged;
  then the header is re-read and the caller continues. (`stock-ffs.md` D3 says such entries
  become `FFFFFFFF 0000FFFF`; the code writes FFFF into +4..+5 so they are all FF.)
- -0xbd → **directory growth**, linkinode (FUN_a0628638(node,3) + FUN_a0628660) = op 2 below,
  then slot 0 of the new part's record.

### Op 2 — link a new part (linkinode, a0628660). Flags word: bit0 = create a directory record, bit1 = journalled.
Context 0x278 (DAT_a8d9b23c): +4 node id, +8 node buffer, +0x140 new part (P, prev, next),
+0x274 slot.
Forward:
1. read node (last node of the chain); allocate P (FUN_a0566a90: P = FUN_a0567700(10), prev =
   next = FFFFFFFF); P.prev = node; node.next(RAM) = P.
2. bit1 set (directory growth uses flags 3): begin op 2, **id = node**, no record 2/4 →
   3333 tag 0x52. On 0x52: node.next := P, 4 bytes in place at node+8 (sync FUN_a05659d8).
   bit1 clear (file growth, flags 0): node.next := P in place, FUN_a05658f4 tag 0x49.
3. write part P whole, 12 bytes `P, node, FFFFFFFF` (tag 0x45).
4. bit0: write record P+1 = 256 × FF (tag 0x48), slot = 0.
5. bit1: end (tag 0x53). Then the caller's continuation.
Replay (FUN_a05693a4 case 2): read record `id` (0x1a bytes max) into A — missing → return 0
(see §6); read A.next into B; if that read fails, or B.prev ≠ A.id, or A.next = FFFFFFFF →
new next = FFFFFFFF, else new next = B.id (unchanged). Write A.next with request 0x10 (always a
new record of A, even when unchanged), tag 0x46 → FUN_a0568534: if A is a header with attr &
0x10 and record (A.next+1) does not exist → write it as 256 × FF (tag 0x48). (For A a part the
attr field is zero from ClearMemory, so the missing directory record of a new part is **not**
created.) Then op 1, end.
Cut points: before node.next → next stays FF → kept FFFFFFFF (rewritten); after node.next,
before P → B unreadable → next set back to FFFFFFFF, orphan P never existed; after P → link
kept; after P+1 → nothing missing. P itself is never deleted by the replay.

### Op 3 — mkdir (FUN_a0567f88)
Pre: free-slot handling in the parent (§ above, done by the caller before 0x3f).
1. build header (FUN_a0566a0c): new id H (FUN_a0567700), FFFFFFFF, next FFFFFFFF, parent,
   size 0, time, attr 0x10, name. Begin op 3, **id = H**, no record 2/4 (3333 tag 0x52).
2. 0x52: header H whole (tag 0x45).
3. 0x45: dir entry write (H, hash) in the parent's node record at the slot.
4. record H+1 = 256 × FF (tag 0x48).
5. 0x48: end (0x53).
Replay (case 3, shared with case 5): read header H full — missing → op 1 only (end). Else
FUN_a0568c74 searches H's parent chain (see §4.x "search") and:
- 1 or 2 → FUN_a05686a0: write (H, hash(name)) at that node/slot with request 0x10 (new
  directory record, tag 0x49) → FUN_a056909c: op ≠ 5 and record H+1 missing → write it 256 ×
  FF (0x48) → op 1.
- 3 → FUN_a05689ac: refresh every record of the parent chain (as above), re-read the parent,
  FFS_FindFreeDirectoryEntrySlot must return 0 else **fatal pickoff 6**; then FUN_a056909c
  with 0x4101: **delete header H** (FUN_a0565a84, tag 0x50) → op 1.
- 4 → return 0 (§6).

**Search FUN_a0568c74(A, name, B, &slot)**: read A.parent into B (fail → 4); for each node of
B's chain, while record node+1 exists (missing → stop): read it (fail → 4); for each slot:
id == A.id → 1 if u16 +4 == hash(name) else 2; else u16 +4 == 0 with id ≠ 0 → 2; u16 +4 ==
FFFF with id ≠ FFFFFFFF → 2; remember the first slot with id FFFFFFFF. End of chain → 3 with
the remembered node/slot (FFFFFFFF if none). Note a 2 at a slot of **another** file's
half-cleared or half-written entry makes the replay overwrite that slot with A's entry.

### Op 4 — rename (FFS_HandleRenameRequest a0569d5c, FFS_ContinueRename a0569bf4)
Context: [0] source node, [1] source slot (FFS_FindDirectoryEntrySlot in that node's first
record), [2]/[3] destination node/slot, [4] low = hash(new name), [5] object id, +0x18 object
header with parent := new parent, name := new name.
Pre: free-slot handling in the destination.
1. begin op 4, **id = object**, no record 2/4 (3333 tag 0x52).
2. 0x52: **dir entry clear of the source** (u16 0 at +4, then u32 0), then header rewritten
   whole as a new record (new parent, new name; size 28+2·len) tag 0x46.
3. 0x46: dir entry write (object, hash) at destination; end (0x53).
Replay (case 4): read header full (missing → op 1); search its (current) parent:
- 1/2 → rewrite the entry (0x10, tag 0x49) → op 1;
- 3 → refresh the parent chain. With a free slot, FUN_a05686f8 calls FUN_a05686a0
  at a0568788 to insert the object id and the hash of the name in its current header,
  then proceeds to op 1.
- 4 → return 0.

The result-3 branch shares the refresh handler with other operations. Op 4 loads
its continuation from a0568984 into R1 at a05694f8, then branches at a0569508
to a0569804. FUN_a05689ac saves this continuation at context offset 0x3a8
(a05689e8), reloads it at a0568b78 and dispatches it at a0568c40. The deletion
continuation FUN_a05687f8 at a05689a4 belongs to the op 7/10 path at a05697b8.

**Stock replay checks.** On disposable EL71 v45 images in pmb887x-emu, a pending
op 4 (state 3333) with the source entry cleared and no destination entry restored
`old.txt` before the header rewrite and `new.txt` after it. Both kept the original
object id and all 27 bytes. Slot 19 also recovered the new name and the next
operation used slot 0. The op 10 control removed both the header and its data.
These checks used a same-directory rename, an intact header and a parent with
room. They do not establish the outcomes for a torn header, a full parent,
cross-directory moves or other firmware versions.

**Moving a populated directory.** On copies of EL71 v41 and S75 v40 in
pmb887x-emu, we staged op 4 in slot 0 for a move from `/x/old` to `/y/new`.
Each directory had room. Stock firmware exposed exactly one copy of the
5,207-byte child file `abc` through OBEX in all eight boots. After shutdown
its ID and contents still matched the original in each image.

| Last completed step before boot | Path after stock replay |
|---|---|
| Begin op 4 | `/x/old/abc` |
| Clear source entry | `/x/old/abc` |
| Write new directory header | `/y/new/abc` |
| Link destination, leave op 4 active | `/y/new/abc` |

On SieFFS 249de53, moving a second file to the name still claimed by the
header succeeded during this gap. After stock replay, enumeration returned
two entries with that name, 27 and 12 bytes. Lookup read only the 12-byte file.
The original was still present. See `tests/test_journal.c` for the mount checks.

### Op 5 — create (FUN_a05660ec open with O_CREAT, FUN_a0565eac)
Pre: free-slot handling in the parent.
1. build header (FUN_a0566a0c): new id F, FFFFFFFF, FFFFFFFF, parent, size 0, time, attr =
   (bit 24 of the open flags clear ? 1 : 0), name.
2. begin op 5, **id = F**, rec4_id = F: 3333 (no message), record 4 append of F (tag 0x52).
3. 0x52: header F whole (tag 0x45).
4. 0x45: dir entry write (F, hash); end (0x53).
Replay (case 5): as op 3, except FUN_a056909c does not create F+1 (op 5): 1/2 → rewrite entry
→ op 1; 3 → refresh/free-slot check, **delete header F** → op 1; 4 → return 0.

### Op 6 — open with truncate of a non-empty file (FUN_a05660ec)
1. remove context FUN_a0628858(file, 0); begin op 6, **id = file**, rec4_id = file (record 4
   append, tag 0x52).
2. remove-ic mode 0 (FUN_a0628894): tail = FUN_a056bbfc(file) (last node reachable by next with
   consistent back-links); loop from the tail: delete record tail+1 if present (sync), read
   tail (unreadable → **fatal**, FUN_a056c090 "remove-ic"); tail == file → stop; else delete
   tail (sync), tail = its prev (yields every 21 nodes, no flash effect). At the header: (its
   data record file+1 is already deleted) read it full; if next ≠ FFFFFFFF → next =
   FFFFFFFF, header rewritten whole (tag 0x46). The size field is **not** changed.
3. end via FUN_a0565eac → FUN_a04ea544 → FUN_a0567d64.
Replay (case 6): remove-ic(file, 0) again (alloc failure → return 0), then op 1 (which fixes the
header size from the now empty chain only if the file id is in record 4).

### Op 7 / op 10 — rmdir / unlink (FUN_a05699d8, FUN_a0569878)
1. begin op 7 (rmdir of an empty directory) or 10, **id = object**, no record 2/4 (3333 tag
   0x52).
2. 0x52: dir entry clear in the parent (node record, slot from FFS_FindDirectoryEntrySlot).
3. remove-ic mode 1: as mode 0 but at the header: delete it too (data records, parts and the
   header removed tail first; the header's own data record id+1 before the header). If a read
   of a chain node fails partway → fatal. (At the end, mode 1 rewrites the prev's next =
   FFFFFFFF when the stop node has a valid prev; for a header the prev word is FFFFFFFF, so
   nothing.)
4. end (0x53).
Replay (cases 7, 10): read header full (missing → op 1); search parent: 1/2 → **rewrite the
entry (rollback of the clear)** → op 1; 3 → refresh/free-slot check, then remove-ic(object, 1)
→ op 1; 4 → return 0.

### Op 8 — grow a file (FUN_a056a964 → FUN_a056a73c)
If the growth stays in the current piece: no journal; node+1 created (`delta` × FF, tag 0x56
path via FUN_a0565a3c) or grown (FUN_a0565b20, FF appended, tag 0x56).
Else:
1. begin op 8, **id = current node** (obj+8), record 2 = 4 bytes: offset in that piece
   (obj+0x10), no record 4 (record 2 write carries tag 0x52).
2. loop: if the piece is full → linkinode(node, flags 0) (unjournalled op-2 steps 1–3:
   node.next in place, part P whole), node = P, offset 0; chunk = min(offset+rest, piece) −
   offset; record node+1 grown to offset+chunk (FUN_a0565b20, tag 0x56) or created with that
   size, all FF (FUN_a0565a3c, tag 0x57).
3. rest = 0 → end (0x53).
Replay (cases 8/9 shared): record 2 missing → op 1 only. Read record 2 (4 bytes) into ctx+0x3a0;
read node A (missing → return 0). If A.next is a valid id, readable and its prev == A →
remove-ic(A.next, 1) (deletes every node after A tail-first; then, since A.next's prev = A is
valid, A is read, A.next = FFFFFFFF and A rewritten whole, tag 0x46); else A.next = FFFFFFFF via
request 0x10 (tag 0x46). Then FUN_a05691f4: size of A+1: exists and ≠ saved → FUN_a0565aac(A+1,
saved, 0x4f) (saved 0 → delete A+1, else shrink copy-on-write); missing and saved ≠ 0 →
non-fatal pickoff 0xf; then op 1. So a cut grow is **rolled back** to its begin state.

### Op 9 — shrink a file (FUN_a056ade0 → FUN_a0628894 → FUN_a056ac54)
1. seek to the new size (FUN_a0564660: node = node holding the new end, obj+0x10 = offset in
   it); next = FUN_a056bb4c(node). If next is a valid id: begin op 9, **id = node**, record 2 =
   4 bytes obj+0x10 (the new offset), tag 0x52; remove-ic(next, 1) (all following nodes
   deleted; node rewritten whole with next = FFFFFFFF, tag 0x46). Else no journal.
2. FUN_a056ac54: offset == piece size → size set (RAM), end; else FUN_a0565aac(node+1, offset,
   0x4f) (delete when 0, else shrink copy-on-write); 0x4f → end if open (0x53).
Replay: identical to op 8 — which here **completes** the shrink (removes nodes after the node,
truncates node+1 to the saved offset).

### Op 11 — write crossing a piece boundary (FUN_a056cdcc, FUN_a056c6c8, FUN_a056c2e0)
Writes inside one piece are not journalled (node+1 rewritten whole, tag 0x54; overwrite
of existing pieces tag 0x59 without journal).
1. FUN_a056cbd8 sets F, R1, R2; for F & 0x20, free-slot handling in the parent (the header
   is going to get a new id).
2. state 2 (on 0x3f): F & 0x20 → new header N (FUN_a0566a0c with the old header's parent,
   size, time, attr, name), R0 = current node; else new part P (prev = R0's prev when
   replacing (no 0x40), = current node and R0 = FFFFFFFF when appending (0x40)). R3 = new id.
   Begin op 11, **id = the file's header id (obj+4)**, record 2 = the 0x18 bytes above, rec4_id
   = R3 if ctx[0x52] ≠ 0 else none.
3. 0x52: new node R3 whole (tag 0x45).
4. 0x45: if ctx[0x52]: zero the old header id in record 4 (in place). Record R3+1 written whole
   with the composed piece (tag 0x4b). More data → linkinode(node, 0) (unjournalled), record
   P+1 whole (0x4b), repeat.
5. 0x4b with nothing left: R4 = last new node: program 4 bytes in place at record 2 +0x10;
   program `0x33CC` in place at record 2 +0x16 (both sync).
6. replace-ic FUN_a056c2e0 (state in ctx+0x2a2, starts 1):
   - F&1: if record R3.prev exists → R3.prev.next := R3 (request 0x10, tag 0x4b);
   - F&2: if R0 exists → R0.prev := 0 (4 bytes in place at +4);
   - F&4: R4.next := R2 (4 bytes in place at +8), then R2.prev := R4 (request 0x10 at +4,
     tag 0x4b); then if R1 exists → R1.next := 0 (in place at +8);
   - finally remove-ic(R0, 1) if R0 is valid (old nodes R0..R1 deleted tail first).
7. state 4: F & 0x20 → find the old header's entry (FUN_a056b9d4, fatal pickoff if not found),
   dir entry clear, dir entry write (N, hash) at the reserved slot. End (0x53).
Replay (cases 11 and 12; record 2 missing → op 1): read 0x18 bytes (size ≠ 0x18 → return 0).
- +0x16 ≠ 0x33CC: R3 missing → op 1; else R3.prev word := 0 in place (4 bytes at +4, sync);
  remove-ic(R3, 1) (fatal pickoff 3 on alloc failure) — the new chain from R3 is deleted —
  then flags := 0 → op 1. (**rollback**)
- 0x33CC: read R3 full (fail → return 0). R0 < 10, R0 FFFFFFFF, or R0 still existing →
  replace-ic as in step 6 (roll forward); R0 valid but gone → skip it. Then FUN_a0568de4: if F
  & 0x20, the new header N's entry is searched in its parent: found (1/2) → cleared, searched
  again; 3 → refresh/free slot; finally (N, hash) written with request 0x10 (tag 0x49) at the
  slot found; search result 4 → fatal pickoff 4. Then op 1. The replay does **not** clear the
  old header's entry (read literally from a0568de4; whether that entry is already gone in
  every cut was not established).
**Op 12** is handled by the replay exactly as op 11; no caller of FUN_a0567cb8 begins op 12
(callers: a056ade0 9, a05660ec 6/0, a05699d8 7/10, a056a964 8, a0565eac 5, a0567f88 3,
a0569bf4 4, a056c6c8 11, a0628660 2).

### Op 1 — synchronise file sizes (replay only; FUN_a05683fc)
1. first call: read record 4 (100 bytes) into the cache; read error or size ≠ 100 → reset.
2. for i = 0..24: v = cache[i]; v = FFFFFFFF → stop; invalid (e.g. 0) → skip; read v (≤0x1a
   bytes; a part → skip; missing → skip); size = Σ size(node+1) over the chain by next
   (FUN_a056bc8c, missing data records count 0); if ≠ header size → header bytes +0x10..+0x17
   (size, time = now) rewritten via request 0x10 (FUN_a0565dbc, tag 0x4a).
3. reset: record 4 := 100 × FF whole (FUN_a0567ee4, tag 0x58), K = 0.
4. on the next 0x3f: end (FUN_a0567d64 from LAB_a05683c0).

### Op 0
FUN_a05660ec on open for write without truncate: FUN_a0567cb8(0, 0, …, rec4_id = file) — no
journal entry (id 0 invalid), only the record-4 append (tag 0x52).

## 5. The FFFF state (item 4)
- The begin's first write programs only op and id (state FFFF programs nothing). A cut
  before the 0x3333 program leaves state FFFF; a cut during it leaves a partial state (some
  bits of 3333 cleared). Both are replayed as op 1 at that J; FFFF with 0<J<19 also re-programs
  zero at J-1 (no change). The end then programs 0 into that entry and J++, so the stock
  firmware never begins again at an entry whose op/id bits are programmed.
- A begin at an entry whose op/id are already programmed would program FFFF/op'/id': fatal
  status 0x15 if any bit of op'/id' is 1 where the old is 0, else an AND of both (§0 rules).
  The state FFFF over a non-FFFF state is always fatal.

## 6. Fatal and stuck paths
- Replay returns 0 (no end, entry left at 0x3333, drive goes on as mounted) when: op 0 or
  unknown op; op 2 node unreadable; op 3/4/5/7/10 search result 4 (parent unreadable or its
  directory record unreadable); op 8/9 node unreadable; op 6 alloc failure; op 11 record 2 size
  ≠ 0x18 or R3 unreadable with 33CC. Deduced: the next journalled op at that J programs FFFF
  over 0x3333 → status 0x15 → `blk_error(0xa03)`, fatal; at every boot the same replay repeats.
- Fatal pickoffs in replay: free slot not found after refresh (FUN_a05689ac, 6); parent
  unreadable in FUN_a05689ac (5); refresh alloc (7); unexpected messages (1, 2); remove-ic node
  unreadable (FUN_a056c090, 10); FUN_a0565080 sanity (record size > 0x11c or == 0x1a, id
  mismatch, word1 ≥ id limit, header parent < 10 or ≥ limit) at any read.
- Any in-place write that sets a bit, any write to a missing record by request 0xd: fatal.

## 7. Not established
- Where ctx[0x52] (record-4 replacement in op 11) is set.
- The complete truth table of FUN_a056cbd8's R1/R2 and flags 0x1c for overwrites spanning
  several pieces (described from the code, not exercised).
- Whether the op-11 replay with F & 0x20 can leave the old header's directory entry behind.
- RAM initial value of J/K before the first mount (zero-init not checked).
- Exact bytes of the root header the format writes (FUN_a0566ac4 not read).
