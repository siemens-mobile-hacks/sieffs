# Tests

What the tests of the driver check, how to run them, and what they don't cover. The tests with
private fullflashes and with the stock firmware in the emulator are in
[tests/stock/README.md](../tests/stock/README.md).

## Commands

| Command | Runs |
| --- | --- |
| `make test` | journal, found states, SGOLD, SGOLD packer and editor, phone matrix, `tests/test_sieffs.c` |
| `make -j test-power` | a power cut after every flash operation, and nearly full volumes, on the three layouts |
| `make bbtest` | the black-box groups (`tests/bb`) |
| `make test-limits` | [name and path limits](build-limits.md) and volumes shared between builds |
| `make test-host` | all of the above, without private inputs |
| `make test-phones` | the phone matrix alone (also part of `make test`) |
| `make test-journal`, `test-found`, `test-sgold`, `test-sgold-pack` | one part of `make test` |
| `make soak` | the aging group T21 at `BB_SCALE=20` |
| `make test-all` | `test-host`, the private images and the stock emulator suites |

The host tests are built with ASan and UBSan and run on a simulated NOR flash
(`tests/nor_sim.c`). It fails a program that would set a bit, enforces the EL71's 1 KiB programming
regions when asked, and can cut the power after any operation.

`build/test_sieffs GROUP` runs one group of `tests/test_sieffs.c` on ELKA and SGOLD2; the names are
in the table at its end. `SIEFFS_TEST_ELKA_ONLY` or `SIEFFS_TEST_SGOLD2_ONLY` keeps one layout,
`SIEFFS_TEST_QUICK` shortens the two long groups, and `SIEFFS_PERF_PRINT=1` prints the costs of the
`perf` group, which holds flash reads and driver work per operation under fixed limits on volumes of
the phones' size.

## Oracles

- **The firmware's mount** (`tests/fw_model.c`), written from its decompilation: whether the stock
  firmware would boot on what the driver left (W5, W6, M2), which record it would take for each id
  (W4), and whether its boot would change anything. It covers ELKA and SGOLD2.
- **An image checker** (`tests/bb/fsck.c`), written from [stock-ffs.md](stock-ffs.md) and
  node-sie-ffs's reading, not from `src/`. It reads the records off the flash, rebuilds the tree and
  checks the invariants a mounted volume must keep: known states, one record per id, ids under the
  limit, the free slot of M2, directory entries with the right hash, whole chains, nothing
  unreachable. It covers ELKA and SGOLD2.
- **A reference model** (`tests/bb/model.c`), a tree of directories and files with the documented
  semantics: a file's committed bytes, which `stat`, `readdir` and other handles see, and each
  writer's own view.
- **node-sie-ffs**, an independent reader, whose name hash is built into the tests (T16) and which
  compares real volumes in [tests/stock](../tests/stock/README.md).

Every byte the black-box tests write encodes its file, generation and offset, so a wrong byte says
where it came from.

## Power cuts and full volumes

`tests/test_power.c` has three modes:

- `cuts` takes 25 steps: file replacements, creations, appends, truncations, deletions, directory
  changes, renames and moves, a move of a file open for writing, and 21 moves in a row, which wraps
  the journal. Each runs on a fresh volume and on one so worn that the step must reclaim a block.
  The power is cut after every flash operation, and again in the mount that repairs. A cut that falls
  on an erase also leaves the block half erased in six ways (`sim_tear_erase`: cleared in part from
  either end, cleared whole, half set again), with the header as this driver and as the firmware
  leave it. A read-only
  mount must write nothing; a writable one must give a writable volume that holds the state before
  or after one of the step's calls, with nothing left to repair, and still work. The replacement
  step checks the safe way to replace a file: write a new one, delete the old, rename. One of the
  two is complete after every cut.
- `full` does random work on nearly full volumes: a move does all of its work or none, also when it
  is cut. `POWER_SEEDS=n` sets the volumes per shard (5).
- `damage` (SGOLD) lists damaged volumes the mount must refuse and interrupted ones it must mend.

`tests/test_journal.c` stages the firmware's own pending operations: op 4 with cuts at every write
of its replay in slots 0, 2 and 19, and the cases the mount must leave to the
firmware. `tests/test_found.c` has states found in phones' backups that a fresh volume does not
show: files with an empty last piece, names with control characters, unfinished writes of the
firmware, lost records, records at odd addresses, and volumes with no room left for a deletion.

## Black-box groups

`tests/bb` uses the public API, the simulator and the oracles only, on ELKA and SGOLD2. Its flash
wrapper (`tests/bb/ff.h`) can refuse a program, erase or read, apply one in part, tear the operation
a cut falls on, and restore a snapshot, so one call can be swept fault by fault.

| Group | Checks |
| --- | --- |
| `smoke` | the oracles against the driver |
| `phones` | the phone matrix, below |
| `t1` | random calls against the model, with remounts: every result, error code and byte |
| `t2` | random calls with a clean or torn cut at each flash operation, and more work on the volume after it |
| `t3`, `t3f` | a refused or partial program or erase, or a failed read, in random calls (`t3`) and at every operation of fixed scenarios (`t3f`): RAM and flash stay in step |
| `t4` | a mount that cannot read something deletes nothing it cannot prove dead |
| `t5` | a second mount writes nothing; `scan_first`; cuts of the mount's own repairs. Other groups run it on the images they leave |
| `t6` | one content written by different calls gives the same state, and the same image where it must |
| `t7` | file sizes across the inline and piece boundaries at every piece size, growing and shrinking between each pair, with cuts |
| `t8` | blocks filled record by record up to their last slot (M2, W6) |
| `t9` | every call at every fill level near a full volume |
| `t10` | names and paths: lengths, invalid UTF-8, special characters, `.` and `..`, the root |
| `t11` | id and index limits, and the caller's buffers at their exact sizes |
| `t12` | block counts and sizes, refused configurations, erase counters that wrap |
| `t13`, `t14` | open handles while their files are deleted, renamed or formatted away; several handles on one file |
| `t15` | API misuse: an error, no write, the volume intact |
| `t16` | the name hash and case folding for every BMP unit against node-sie-ffs, and names of one hash |
| `t20` | mutated images: no crash, bounded reads, no write by a read-only mount; a tree 2,000 directories deep on a small stack |
| `t21` | aging on 16 blocks: no early `NOSPC`, bounded records and mount reads, erase spread, write amplification |
| `t22` | flash calls for N and 4N of a thing: nothing grows faster than linearly |
| `t23` | a format cut or refused at every operation, and mounts of images that are no volume |

A failing random run is shrunk to a short list of calls and printed with its seed.

| Variable | Effect |
| --- | --- |
| `BB_ONLY`, `BB_SKIP` | comma-separated groups to run or leave out |
| `BB_SEED`, `BB_SCALE` | rerun one seed; multiply the length of the runs |
| `BB_SHRINK_RUNS`, `BB_NOSHRINK` | tries spent on shrinking (60); no shrinking |
| `BB_TRACE`, `BB_ALL_FAILS` | print the calls (2: the faults too); print every failure |
| `BB_WEAR_SPREAD`, `BB_EXPECT_WL` | T21: set `wear_spread`; fail on the erase spread |
| `BB_T12_BIG` | T12 with 1024 and 1025 blocks (also from `BB_SCALE=2`) |

## Phone matrix

`make test-phones` runs on a fresh simulated volume for each of the 78 drives of the 26 firmware
variants in [profiles.json](../tests/stock/profiles.json). No dumps, devices or network are needed.
`tests/phone_profiles.py` checks the table's alignment, counts, duplicate sectors and scan order.

- `tests/test_sieffs.c`: the groups `empty`, `files`, `dirs`, `many`, `trunc`, `ixfull`, `gap`,
  `handles2` and `rewrite`.
- The black-box `phones` group: a tree, a remount, read-only access, and T7's size pairs around the
  inline and piece boundaries. On ELKA and SGOLD2 also the checker, the firmware model and one
  bounded seed each of T1, T2, T3 and T14 (48 calls).
- SGOLD: the edit suite `tests/test_sgold_write.c` at the drive's geometry, with journal guards, a
  cut at every operation of a move, directory growth and enough rewrites to reclaim.

The simulator presents logical blocks in the order the driver sees them. Physical gaps, real
contents and the stock firmware are the subject of the image and emulator tests. The other tests run
once, on fixtures of their own, because they depend on a geometry, a byte layout or a small index.

## Not covered

- **Physical flash.** The simulator knows the chip's programming rules, not weak cells or timing.
- **SGOLD has fewer oracles.** The firmware model and the image checker don't read it, and of the
  black-box groups only `phones` runs on it. `test_power`, `test_found` and
  `test_sgold_write` cover it.
- **Volumes as the firmware leaves them** are covered by the single states of `test_journal.c` and
  `test_found.c` and by the private images. No generator builds random firmware-like volumes, and
  the random groups start from volumes the driver formatted.
- **A read that returns wrong data without an error** is tested in fixed cases of the mount only
  (`transient`, `detached`).
- **node-sie-ffs does not read the images of the random groups**; it is compared on real volumes and
  in the emulator suites.
