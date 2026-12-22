# sieffs code review

State of the findings of the reviews of `ce23537` (R1–R9) and `f2a0264` (H1, H2, L1). The text of the first, with its reproductions, is in `git show f2a0264:review.md`. Each fix below was checked in the code, and by its test on ELKA and SGOLD2. The `review4_*` groups are in `tests/test_sieffs.c`, `power` is `tests/test_power.c`.

**Nothing is open.** R3 is by design.

| ID | Severity | Finding | State | Test |
| --- | --- | --- | --- | --- |
| R1 | High | A failed ancestor read allowed a directory to move into itself | Fixed: the walk to the root returns the read error, and refuses an ancestor that is not a directory or is its own parent | `review4_mount` |
| R2 | High | A successful reformat could resurrect the old volume | Fixed: a block that can be neither erased nor invalidated fails the format and disables writes | `review4_mount` |
| R3 | High | A power cut can leave a mixture of old and new file contents | By design, see below | `review4_files` |
| R4 | High | A reader of an unlinked file could read its replacement | Fixed: handles carry the incarnation of the object they opened, for files and directories | `review4_files` |
| R5 | Medium | Retrying a failed truncation silently kept the original file | Fixed: the request stays pending until the shorter header commits | `review4_files` |
| R6 | Medium | A cut during a same-hash rename left a duplicate listing | Fixed: such a rename writes the header only, and the mount clears a second entry of one id | `review4_repair` |
| R7 | Medium | A mount that failed validation left the previous volume writable | Fixed: every failure unmounts and clears the writers. The header and the README ask for a zeroed volume before the first mount | `review4_mount` |
| R8 | Medium | Read errors could be mistaken for missing records during cleanup | Fixed: a read error stops the deletion or the repair before it writes | `review4_repair` |
| R9 | Low | Time and garbage-collection contracts disagreed with the code | Fixed: years above 2107 give 2107-12-31 23:59:58, and `sieffs_gc` documents "at most `keep`" and its order | T15 in `tests/bb/t_misuse.c`, `review4_files` |
| H1 | High | SGOLD had no recovery from a power cut: nearly every cut left the volume read-only or unmountable | Fixed: a writable mount repairs what one interrupted operation explains ([list](doc/sgold.md#after-a-cut-of-power)), and an SGOLD truncation has a single point at which it takes effect | `power cuts`, `power damage` |
| H2 | High | A rename on a nearly full volume ran out of room after its journal began, and the volume stayed read-only at every mount | Fixed on the three layouts: the rename places all its records before the first write, and volumes already in that state recover | `power full` |
| L1 | Low | A cut in the rename of a file open for writing left the volume read-only on ELKA and SGOLD2 | Fixed: the rename writes what the writer holds first | `power cuts`, step 22 |

## R3 · A file's pieces commit independently

An overwrite without `O_TRUNC` that a cut interrupts can leave new pieces next to old ones. The stock firmware's format has no place for two versions of a file, and keeping the old chain until a switch would cost the file's size in free space. The README states the guarantee per record. A caller that needs the old or the new file whole writes a new file, deletes the old one and renames. `power cuts` checks that sequence at every flash operation: one of the two files is always complete.
