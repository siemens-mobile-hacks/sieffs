/* SPDX-License-Identifier: MIT */
/* The name hash and case folding (doc/stock-ffs.md F9), from node-sie-ffs's hash.ts, kept apart
 * from the driver's tables: the oracle the image checker and T16 compare the driver with. */
#ifndef BB_HASH_H
#define BB_HASH_H

#include <stdint.h>

uint16_t ffs_fold(uint16_t c);
uint16_t ffs_hash(const uint16_t *name, int n);
/* Whether two UTF-16 names are the same name to the firmware. */
int ffs_same_name(const uint16_t *a, int na, const uint16_t *b, int nb);

#endif
