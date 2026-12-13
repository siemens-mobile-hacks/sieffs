# sieffs code review

Reviewed revision `ce23537`. The scope covers the driver, public and internal headers, name tables, image and trace tools, Makefile, simulator, firmware model, host and black-box tests, and stock firmware harness. Line numbers refer to that revision. The previous review is available with `git show ce23537:review.md`. Commit `09aa5b8` addressed its findings.

**Fix R1 and R2 first.** Both can return success and lose files on the next ordinary writable mount. R3 matters to callers that rely on the README's power-loss guarantee. E1 is the best measured performance improvement.

## Driver correctness

### R1 · High · A failed ancestor read allows a directory to move into itself

`src/sieffs_api.c:520–533,554–577` and `src/sieffs_object.c:1806–1822`

**Reproduced on both layouts.** Create `/a/b/f` with a one-byte file. Call `sieffs_rename(vol, "/a", "/a/b/moved")` and refuse one flash read while walking from `b` back toward the root. With the setup below this was read 37 on ELKA or 34 on SGOLD2, counting from one at the start of rename. All other reads succeed.

Rename returned zero. The root was empty and the record count fell from 12 to 6 on remount. The failed header read breaks the ancestor loop as though the root had been reached. The move links `a` below `b`, removes the only root entry and leaves the entire subtree unreachable. Orphan cleanup then deletes it.

Return the read error before changing the header. Also reject a non-directory or self-parent encountered short of the root. Sweep a single read failure through this invalid move and assert that every attempt fails, makes zero flash changes and preserves `/a/b/f` across remount.

### R2 · High · A successful reformat can resurrect the old volume

`src/sieffs_store.c:770–794,1556–1584,514–540` and `src/sieffs_api.c:255–314`

**Reproduced on both layouts.** Format a fresh volume and write `/old`. Keep block zero readable but refuse every erase and program on that block only. Format again, write and close `/new`, then mount with the same callbacks.

| Observation | Before remount | After remount |
| --- | --- | --- |
| `stat("/old")` | NOENT | OK |
| `stat("/new")` | OK | NOENT |

Both format and mount returned success. The volume remained writable. After two failed erases, `format_block_as` ignores the error from clearing the block state. The old block still has a valid header. Format counts the other seven blocks and writes new metadata. At boot the scan sees block zero first and discards the newer duplicate records.

Only exclude a failed block if its old records are provably invisible to a subsequent scan. Read the state back if invalidation fails. If the block may still be live, fail the format and disable writes until recovery. Test persistent refusal of both operations alongside the existing erase-only cases.

### R3 · High · A power cut can leave a mixture of old and new file contents

`README.md:14–20`, `src/sieffs_object.c:1146–1237`, `src/sieffs_store.c:1400–1457`, `tests/bb/model.c:350–368`

**Reproduced on both layouts.** Overwrite an existing 4096-byte file with a single 4096-byte write at position zero, without `O_TRUNC`. Allow seven more program/erase calls on ELKA or six on SGOLD2, then cut power. Remount without closing. The first 2048 bytes came from the new write and the second 2048 from the original file. The size stayed 4096.

Each piece commits independently and retires its predecessor. Recovery has no record of the previous whole file. The README promises a before-or-after result for every file. The black-box model permits mixtures by checking each byte independently and accepting zero as well.

Document the actual guarantee at record granularity, including interrupted overwrites and truncation. Add a deterministic two-piece cut test. If whole-file atomicity is required, retain the previous chain until a single durable switch selects the new version. That requires a design review for stock compatibility and free-space cost.

### R4 · High · A reader of an unlinked file can read its replacement

`src/sieffs_object.c:74–98,627–660,965–990`, `tests/bb/t_handles.c:75–97`

**Reproduced on both layouts.** Set `cfg.id_limit = 14` to leave one allocatable pair. Write and close `/old` containing A, open it read-only, unlink it, then write and close `/new` containing B. Reading the old handle returned one byte, B. A larger ID pool delays reuse.

Only writers reserve IDs. The mount generation stays the same and the reader refreshes its header by ID after a change. T13 keeps a writer open during its check, which reserves the ID and masks the reader-only case.

Track object lifetime across reuse, for example with an incarnation number stored with each live index entry and copied into handles. Preserve it on record replacement and reclamation. Reject a mismatched handle before reads and end-relative seeks. Cover directory ID reuse too.

### R5 · Medium · Retrying a failed truncation silently keeps the original file

`src/sieffs_object.c:780–799,1284–1319`

**Reproduced on both layouts.** Open a one-byte file with `O_RDWR | O_TRUNC`. Refuse programs during the first flush, restore them, flush again and close. The results were IO, OK, OK. The file still had size one.

Both truncation paths clear `file->trunc` before the header change commits. A retry can find neither a pending truncation nor a dirty header. Keep the request pending until the shortened header commits. Distinguish failure before that point from failure while disposing of the old chain afterward. Test both flush-only and first-write retries.

### R6 · Medium · A cut during a same-hash rename leaves a duplicate listing

`src/sieffs_api.c:538–577`, `src/sieffs_object.c:268–275,1651–1654,1727–1736`

**Reproduced on both layouts.** Create `/name191`, then rename it to `/name119`. Both names hash to 10631. Cut after seven additional flash operations. A writable remount listed the same file twice and reported zero mended entries.

The two slots have identical parent, ID and hash, so both pass the stale-entry and recovery checks. For a same-directory move with the same hash, after checking destination conflicts, update only the header as for a case change. Repair existing duplicates by retaining one slot per child ID within a directory. Test cuts at each step and distinguish two different children sharing a hash.

### R7 · Medium · Mount validation can leave the previous volume writable

`include/sieffs.h:280–295`, `src/sieffs_api.c:57–76,88–120`, `README.md` usage example

**Reproduced on both layouts.** Mount and format, then mount into the same volume with `chunk_size = 0`. Mount returned INVAL, `sieffs_formatted` returned true and `mkdir("/z")` succeeded against the previous flash. Early configuration errors bypass `mount_failed`. A null configuration also reaches `cfg->layout` before validation.

Route all failures with a valid volume pointer through consistent teardown, including clearing writer slots. Define how a second mount interacts with pending writes. The first successful mount also reads `vol->gen` before clearing the structure. Require zero initialization on first use and show `sieffs_volume_t vol = {0};` in the example, or provide an explicit initializer. Preserve the generation across subsequent mounts.

### R8 · Medium · Read errors can be mistaken for missing records during cleanup

Static review of `src/sieffs_object.c:153–171,607–611,1550–1581`.

- After unlink clears the directory entry, a failed header lookup can skip deletion of the header and proceed to delete its data. A failed part read breaks the loop without setting an error. The caller can see success with unreclaimed records.
- During torn-link recovery, a failed read of a candidate part is treated as a mismatch. If it was the only candidate, the code can rewrite the holder to end the chain. The outer read-error check runs after this decision.

Propagate IO separately from missing or structurally invalid records. Abort the repair before modifying the holder if a candidate could not be inspected. Test a transient refusal during candidate selection, then retry a clean mount and verify the original link can still be recovered.

### R9 · Low · Time and garbage-collection contracts disagree with the code

- `src/sieffs_api.c:28–40` returns `0xFF9F6600` for years above 2107, which encodes 12:48:00. The stated maximum is 23:59:58 (`0xFF9FBF7D`). Compare the upper clamp to an explicit call for 2107-12-31 23:59:58. T15 currently only prints the value.
- `include/sieffs.h:357–362` describes fewer than `keep` dirty blocks and fewest valid records first. `src/sieffs_api.c:792–807` stops at **at most** `keep`, and `src/sieffs_store.c:844–862` prioritizes dead bytes. Clarify the contract and test the equality boundary with one dirty block and `keep = 1`.
