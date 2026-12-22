# Edit an SGOLD image on the host

Use `make img` to build the tool. SGOLD input is always opened read-only.
For each change, set `SIEFFSIMG_SGOLD_OUT` to an unused filename. A successful
edit writes a complete new image of the same size. Without that variable
SGOLD mounts read-only. The variable cannot be combined with `SIEFFSIMG_RO`,
`SIEFFSIMG_CUT` or another layout. Inspection commands do not save edits.

For a four-block test volume created by [sgold-pack](sgold.md), add a file
and read it back after remounting.

```sh
SIEFFSIMG_SGOLD_OUT=added.bin build/sieffsimg new.bin 0 131072 4 SGOLD FFS_B 1024 put /test.txt input.txt
build/sieffsimg added.bin 0 131072 4 SGOLD FFS_B 1024 get /test.txt extracted.txt
cmp input.txt extracted.txt
SIEFFSIMG_SGOLD_OUT=moved.bin build/sieffsimg added.bin 0 131072 4 SGOLD FFS_B 1024 mv /test.txt /renamed.txt
```

For split volumes use the verified block list for that exact image as
[described here](sgold.md). An edit requires exactly one hexadecimal
offset per block. Blocks must be disjoint and entirely within the image.
Compare the original and edited file trees before using an output in the
emulator. Do not flash the output to a phone. If the input was left in the
middle of an edit, the output also holds [the mount's repairs](sgold.md).
