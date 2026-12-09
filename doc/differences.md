# Where the driver is not the stock firmware

The driver writes what the stock firmware would write, record for record (`stock-ffs.md`).
These are the places where it does something else. None changes what a record looks like, so
the stock firmware and node-sie-ffs read a volume the driver wrote.

- **Formatting writes three records, not six.** The firmware writes the records 0, 3, 1 and 4,
  then the root's header (10) and its directory record (11) (M1). The driver writes record 0,
  the root's directory record and the root's header: records 1, 3 and 4 are the firmware's own
  working data, not part of any file, and a volume without them is read by the stock firmware
  and by node-sie-ffs. The order of the last two is the reverse of the firmware's: the directory
  record is complete before the header that points to it is valid.
- **A reclaim is run only when a write needs room.** The firmware may also reclaim at boot
  (not established, `stock-ffs.md`). The driver reclaims the block with the most dead bytes when
  no block has room for a record, the least erased first of equals, where the firmware picks the
  block with the most free space (B2). With the driver's placement (B1) the two are the same
  block as a rule: the dead bytes are what a block has free besides its valid records.
- **No spare block in the firmware's sense.** The driver leaves one block's worth of capacity
  unused over the volume (`sieffs_statvfs`), which is what the reclaim needs to move a block's
  records elsewhere, and does not keep a named spare.
- **A file is rewritten piece by piece.** A write into the middle of a file rewrites every piece
  it touches as new records, as the firmware does (W1, state 0x10). A write past the end writes
  only the pieces it reaches; the pieces in between are never written and read as zeros. A
  `truncate` that grows a file writes the added bytes as zeros.
- **Names with a NUL unit.** A name is stored without a terminator (F6), so it can hold a NUL
  unit; the firmware has no API to make one, but one such file is in a stock S75 dump. The
  driver lists such a name cut at the NUL and cannot open it by path. It is left alone.
- **Paths.** The firmware takes `\` and `/` as separators and `X:` for a drive (D2); the driver
  takes `/` only, one volume at a time, with paths of up to 511 UTF-8 bytes. `.` and `..` are
  ordinary names, as they are to the firmware.
- **Sizes.** A record is at most 4096 bytes, so a piece size of at most 4096, and a name at most
  126 UTF-16 units, as the firmware's. A file is at most 2 GiB less one byte, and its chain
  needs two ids per piece it has, of the 65536 ids a volume has.
- **Time.** The driver stamps what it writes with the time the caller last gave
  (`sieffs_set_clock`); it has no clock. The FAT time word is the firmware's.
- **What is refused.** A volume with a record that lies outside its block, or with more valid
  records than the index takes, mounts read only rather than being repaired. The firmware
  repairs some of what a cut of power leaves (`AAAAAA80` states, W2): the driver needs no
  repair, as each state word goes from one state to the next in a single program.
- **In FW89**, the volume is not where the phones keep `FFS_0` (`A2840000` on the EL71), with
  their other two volumes beside it, but over FW89's whole data region from `A1800000`: one
  volume, in the phone's layout, named `FFS_0`. A phone with the stock file system beside it is
  not the use: FW89 does not run the stock firmware.
