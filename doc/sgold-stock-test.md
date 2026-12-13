# SGOLD stock interoperability, 13 December 2026

**Passed in both directions** on stock CX70 v56 and SL65 v49 TIM in
pmb887x-emu. SieFFS wrote the files, the phones read and changed them over
OBEX, then SieFFS read the changes and added another file. All comparisons
used the actual bytes.

The runs used the writer in `56d2a03`, the `node-sie-ffs` end-to-end
helpers at `5d5966a` and the local `build-fresh/pmb887x-emu` executable.
The emulator was unchanged. Only disposable copies of the 32 MiB images
`CX70v56lg3.bin` and `SL65v49lg1_TIM.bin` were opened for emulation.
The inputs still matched their original copies afterwards.

## Reproduce the edits

Build with `make img`. For each model use a fresh directory, put a copy at
`input.bin` and set `IMG` to the absolute path of `build/sieffsimg`. This
89-block map applies only to these two images. Verify the partition table
separately for any other source.

```sh
set -e
python3 - <<'PY'
from pathlib import Path
blocks = [0x4e0000 + i * 131072 for i in range(25)]
blocks += [0x1800000 + i * 131072 for i in range(64)]
Path("map").write_text("".join(f"{x:x}\n" for x in blocks))
Path("small").write_bytes(b"SieFFS independent SGOLD readback under emulated stock firmware\n")
Path("multi").write_bytes(bytes(range(256)) * 4 + b"!")
PY
export SIEFFSIMG_MAP="$PWD/map"
edit_copy() {
    src=$1
    dst=$2
    shift 2
    SIEFFSIMG_SGOLD_OUT="$dst" "$IMG" "$src" 0 131072 89 SGOLD FFS 1024 "$@"
}
edit_copy input.bin a.bin mkdir /FwTest
edit_copy a.bin b.bin put /FwTest/test.txt small
edit_copy b.bin c.bin put /FwTest/temp.bin multi
edit_copy c.bin d.bin mv /FwTest/temp.bin /FwTest/renamed.bin
edit_copy d.bin e.bin put /FwTest/файл.txt small
edit_copy e.bin edited.bin put /FwTest/Ärger.txt small
```

## Stock round trip

1. Set `SIE_FFS_E2E_EMU` to the emulator executable and
   `SIE_FFS_TEST_FULLFLASHES` to the directory containing the originals.
   Use `CX70` or `SL65` from `tests/e2e/phones.ts`. Pass the edited bytes to
   `workDir`, then `boot(phone, fullflash)` in `tests/e2e/phone.ts`. The
   helper waits for the ready screen and downloads an existing firmware file.
2. Call `session.obex.getFile` on the four files under `/Data/FwTest/`.
   Compare the three text files with `small` (64 bytes) and `renamed.bin`
   with `multi` (1025 bytes). All eight reads across both phones matched.
   Before the CP1252 fix CX70 reported `Ärger.txt` missing on all three
   attempts. Both phones now find it and the prefixed UTF-8 Cyrillic name.
3. Call `shutdown(session)`. Boot a fresh copy of `edited.bin` again. In the
   same OBEX directory use `putFile` to create `byStock.txt` from `small`,
   replace `renamed.bin` with `small`, then `deleteFile` on `test.txt`.
   Call `shutdown` and copy the resulting emulated flash to `stock.bin`.
4. Use `edit_copy stock.bin unused.bin info` to request a writable mount.
   Both reported `readonly 0`, zero repairs and zero mends. Use
   `"$IMG" stock.bin 0 131072 89 SGOLD FFS 1024 get /FwTest/NAME OUTPUT`
   with a new output per file. All four surviving files matched `small`
   and `stat /FwTest/test.txt` returned `-3` (missing). Run
   `edit_copy stock.bin final.bin put /FwTest/new-again.bin multi` and
   extract from `final.bin`. Both copies matched all 1025 bytes.

The SL65 emulator rendered a skewed 130×130 screen. The test fixture is
132×132. A temporary capture of the 130×130 network search screen served
as the ready image for both an unedited control and the edited test.
Both served the original firmware file. The display issue remains.

This checks the main FFS partition and short OBEX transfers on two
emulated models. It does not establish physical NOR safety, interrupted
stock journal recovery, long serial transfers or compatibility with every
SGOLD variant. Keep hardware mounts read-only.
