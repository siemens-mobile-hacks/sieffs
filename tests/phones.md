# Phone geometry tests

Run `make test-phones` from the repository root. The host and black-box
tests build fresh simulated NOR volumes using the firmware profiles in
[stock/profiles.json](stock/profiles.json). No dumps, devices or network
access are needed. Each line identifies the firmware variant and drive.

`make test` includes this matrix. `make test-host` also runs the configurable
name/path limits and the full black-box suite. For tests requiring local
images or a stock emulator see [stock/README.md](stock/README.md).

## What runs on each volume

* The host cases `empty`, `files`, `dirs`, `many`, `trunc`, `ixfull`,
  `gap`, `handles2` and `rewrite` exercise formatting, file and directory
  operations, index exhaustion, holes, interrupted appends, simultaneous
  handles, and rewrites. The large file spans sectors even on a four-block
  drive. SGOLD folds only ASCII and derives file length from the data
  chain. A cut can leave complete appended pieces visible there.
* The black-box `phones` group walks the tree, remounts, checks read-only
  access and the original bytes, and runs the T7 size-pair transitions
  around inline and piece boundaries. Use `build/test_bb phones` after
  building to run this part alone.
* SGOLD runs the SGOLD edit suite at its own geometry, including journal
  guards, a cut at every rename operation, directory growth, padded links,
  and enough rewrites to exercise reclamation.
* SGOLD2 and ELKA use the independent image checker and firmware model.
  Each volume also runs a bounded seed for each of T1, T2, T3 and T14
  (random calls, cuts, faults and multiple handles). The defaults use
  48 operations per seed. `BB_SCALE` and `BB_SEED` apply.

## Scope

The generated table checks sector alignment, counts, duplicate sectors
and scan order. The simulator presents logical blocks. SGOLD uses the
descriptor order and SGOLD2 starts scanning at the first descriptor in
the address-sorted map. ELKA enforces the 1 KiB programming regions.
Physical gaps, real file contents and compatibility with stock firmware
are separate image and emulator checks.

The full synthetic suites still run their original fixtures once.
Tests that deliberately change geometry, corrupt a specific byte layout,
exhaust a small index or sweep every cut on a small image can depend on
those fixtures. The phone matrix does not claim that every synthetic
case runs unchanged on every phone. The SGOLD2 firmware model does not
parse SGOLD.
