#!/bin/sh
# SPDX-License-Identifier: MIT
# Measure caller allocations and GCC stack frames without linking a C runtime.
set -eu
prefix=${CROSS_COMPILE:-arm-none-eabi-}
out=build/bench-arm
mkdir -p "$out"
set -- -std=c17 -mcpu=arm926ej-s -mfloat-abi=soft -marm -Os -Iinclude -Isrc "$@"
printf 'Sieffs ARM926EJ-S  |  ARM state, -Os, GCC %s\n' "$("${prefix}gcc" -dumpfullversion)"
for src in src/*.c; do
    name=${src##*/}
    "${prefix}gcc" "$@" -fstack-usage -ffunction-sections -c "$src" -o "$out/${name%.c}.o"
done
printf '\nObject bytes before linking\n'
"${prefix}size" -t "$out"/*.o

"${prefix}gcc" "$@" -c -x c -o "$out/allocations.obj" - <<'C'
#include "sieffs_internal.h"
unsigned char volume[sizeof(sieffs_volume_t)];
unsigned char block[sizeof(sieffs_block_t)];
unsigned char file[sizeof(sieffs_file_t)];
unsigned char file_stat[sizeof(sieffs_stat_t)];
unsigned char dir_entry[sizeof(sieffs_dirent_t)];
unsigned char object_header[sizeof(sieffs_hdr_t)];
unsigned char directory[sizeof(sieffs_dir_t)];
unsigned char scratch[SCRATCH_SIZE];
C
printf '\nCaller allocations in bytes (buffers and index arrays counted separately)\n'
"${prefix}nm" -S -t d "$out/allocations.obj" | awk '$3 == "B" {printf "%-16s %6d\n", $4, $2}'
printf '\nLargest stack frames in bytes (excludes callees and interrupts)\n'
sort -k2,2nr "$out"/*.su | head -12 | awk '{sub(/^.*:/, "", $1); printf "%-32s %5d  %s\n", $1, $2, $3}'
