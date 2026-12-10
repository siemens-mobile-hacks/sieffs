/* SPDX-License-Identifier: MIT */
/*
 * What the stock firmware's mount does with a volume (doc/stock-ffs.md, W2, W4, B3, M2): a model
 * of FFS_ScanAndMountPartition, written from its decompilation, for the tests to ask whether the
 * firmware would boot on what the driver left, which record of each id it would take, and
 * whether its boot would change anything.
 */
#ifndef FW_MODEL_H
#define FW_MODEL_H

#include <stdint.h>
#include "sieffs.h"

#define FW_IDS 0x10000u

typedef struct fw_result {
	/* The eefull_error code a fatal condition raises at boot (the phone restarts), 0 for none. */
	int fatal;
	char why[160];
	/* What the firmware's boot would write: each is a change to what the driver left. */
	int formats;      /* blocks whose header is not a formatted one of the volume */
	int roundings;    /* state words that are not one of the states */
	int incomplete;   /* entries a cut left at FC or F0 */
	int duplicates;   /* valid entries of an id found once already */
	int cross;        /* of which in another block than the one kept */
	int reclaim;      /* a block left being reclaimed (header C0) */
	int full_blocks;  /* blocks with no free slot left between data and FIT (M2: a stall) */
	uint32_t dup_id, dup_block, dup_fit;   /* the last record found a second time */
	uint32_t spare_free, spare_need; /* the 0x97 check: the most free room of a block, the records it must take */
	/* The record the firmware takes for each id: block and FIT offset, block 0xFFFF for none. */
	uint16_t block[FW_IDS];
	uint32_t fit[FW_IDS];
} fw_result_t;

/*
 * Reads the volume as the firmware's mount does. scan_first is the block the phone's block table
 * lists first (the others follow in order, wrapping); id_limit the ids its drive table gives the
 * volume, 0 for none.
 */
void fw_mount(const uint8_t *flash, uint32_t block_size, uint32_t nblocks, sieffs_layout_t layout,
              const char *name, uint32_t scan_first, uint32_t id_limit, fw_result_t *out);

/* Whether the firmware's boot would leave the volume as it is. */
int fw_clean(const fw_result_t *r);

#endif
