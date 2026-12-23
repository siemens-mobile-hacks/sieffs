/* SPDX-License-Identifier: MIT */
/*
 * An image checker written from doc/stock-ffs.md and, for SGOLD2, node-sie-ffs's reading
 * (doc/testing.md): reads the records off the flash, rebuilds the tree, and checks the invariants a
 * volume the driver left after its own mount must keep.
 */
#ifndef BB_FSCK_H
#define BB_FSCK_H

#include "view.h"

typedef struct fsck_opts {
	sieffs_layout_t layout;
	uint32_t block_size, nblocks;
	const char *name;
	uint32_t chunk_size;   /* expected record 0 piece size; 0: take it from record 0 */
	uint32_t id_limit;
	/* Allow what a cut of power leaves before a mount repaired it (FC/F0 entries, duplicates,
	 * rounded states, half-cleared entries, orphans). */
	int raw;
	/* After a cut and the driver's mount: a file's header may be behind its data
	 * (differences.md, "Pieces commit on their own"), so its last record may run past its size. */
	int cut;
	/* Records nothing leads to are counted, not errors (after a refused close: T9 asserts it). */
	int orphans_ok;
	/* What a torn in-place program leaves and the mount keeps (a directory entry or a part link
	 * half written, the records past it): counted in torn_left, not errors (BB_ALLOW_KNOWN). */
	int torn_ok;
	/* An entry a refused program left at FFFFFFFC or FFFFFFF0, which stays until the next mount
	 * (differences.md): counted in incomplete. */
	int incomplete_ok;
} fsck_opts_t;

typedef struct fsck_report {
	int errors;
	char msg[8][200];
	/* Counters, for the long runs. */
	uint32_t valid, deleted, entries;
	uint32_t stale_entries;      /* entries left by a rename cut, not listed (differences.md) */
	uint32_t dir_records_max;    /* records of entries of the largest directory */
	uint32_t dir_live_max;       /* and its live entries */
	uint32_t orphans, torn_left, incomplete;
	uint32_t max_id;
	uint32_t erase_min, erase_max; /* the headers' counters */
} fsck_report_t;

/* Checks the image; fills view (if given) with the tree the records describe. Returns the number
 * of errors. */
int fsck_image(const uint8_t *img, const fsck_opts_t *o, fsck_report_t *rep, view_t *view);
void fsck_print(const fsck_report_t *rep, FILE *out);

/* One record of the image, for tests that look at what the driver wrote (T16, T20). */
typedef struct fsck_record {
	uint32_t id, size, block, fit;
	uint8_t data[4096];
} fsck_record_t;
/* Finds the valid record of an id; returns 0 when found. */
int fsck_find_record(const uint8_t *img, const fsck_opts_t *o, uint32_t id, fsck_record_t *out);

#endif
