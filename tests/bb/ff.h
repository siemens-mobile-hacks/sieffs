/* SPDX-License-Identifier: MIT */
/*
 * A fault-injecting flash (test-plan §1.1): wraps a nor_sim_t, which still enforces the NOR and
 * the EL71's region rules, and can fail, tear or cut any one operation, count operations per
 * kind and per block, log the last ones, and snapshot the image.
 */
#ifndef BB_FF_H
#define BB_FF_H

#include "bb.h"
#include "nor_sim.h"

typedef enum {
	FF_NONE = 0,
	FF_PROG_FAIL,       /* program returns IO, flash unchanged */
	FF_PROG_PARTIAL,    /* part of the program applied, then IO */
	FF_ERASE_FAIL,      /* erase returns IO, block unchanged */
	FF_ERASE_PARTIAL,   /* some of the block's 0 bits become 1, then IO */
	FF_READ_FAIL,       /* read returns IO */
	FF_READ_FLIP,       /* read returns data with one bit flipped */
	FF_TORN_CUT,        /* operation k applied in part, then the power goes */
	FF_CUT,             /* operation k and every later one fail, the flash as after k-1 */
} ff_kind_t;

typedef struct ff_logent {
	char type;  /* 'r', 'p', 'e' */
	uint32_t off, len;
	uint8_t first[8];
} ff_logent_t;

typedef struct ff_rec {
	char type;
	uint32_t off, len;
	uint64_t hash;
} ff_rec_t;

typedef struct ff ff_t;
/* Selects the operation a fault fires on: returns 1 for a match (type 'r', 'p' or 'e'). */
typedef int (*ff_pred_t)(ff_t *ff, char type, uint32_t off, uint32_t len, const uint8_t *buf);

struct ff {
	sieffs_flash_t flash;
	nor_sim_t sim;
	uint32_t block_size, nblocks;

	long reads, programs, erases, ops;   /* ops = programs + erases, through the wrapper */
	long bytes_programmed;
	long *erase_count;                   /* per block, since ff_init */

	/* The armed fault: fires at the at-th (0-based) operation of its kind counted from arming
	 * (reads for READ_*, programs and erases for the others), or at the at-th match of pred. */
	ff_kind_t kind;
	long at;
	long seen;
	ff_pred_t pred;
	void *pred_ctx;
	int sticky;            /* READ_FAIL: every read overlapping [sticky_lo, sticky_hi) fails;
	                        * ERASE_*: block sticky_lo fails every erase */
	uint32_t sticky_lo, sticky_hi;
	uint64_t fault_seed;
	int fired;
	int cut;               /* the power is gone: every program and erase fails */

	/* D3 hazard: a program that leaves a word of 0 beside a word FFFFxxxx, xxxx a live hash. */
	long d3_hazards;
	uint32_t d3_where;

	/* Every program and erase, while rec is set (T4). */
	int rec;
	ff_rec_t *recs;
	long nrecs, caprecs;

	ff_logent_t log[32];
	int log_pos;
};

void ff_init(ff_t *ff, uint32_t block_size, uint32_t nblocks, int region_rules);
void ff_free(ff_t *ff);
/* Arms one fault; FF_NONE disarms. Counting starts now. */
void ff_arm(ff_t *ff, ff_kind_t kind, long at, uint64_t seed);
void ff_disarm(ff_t *ff);
/* Restores power (after a cut) and disarms. */
void ff_power_on(ff_t *ff);
void ff_print_log(ff_t *ff, FILE *out);
void ff_rec_start(ff_t *ff);
void ff_rec_stop(ff_t *ff);

typedef struct ff_snap {
	uint8_t *data, *mode;
	uint32_t size;
	long erase_count_sum;
	long *erase_count;
	uint32_t nblocks;
} ff_snap_t;

void ff_snap_take(ff_t *ff, ff_snap_t *s);
void ff_snap_restore(ff_t *ff, const ff_snap_t *s);
void ff_snap_free(ff_snap_t *s);

/* Copy an image in from bytes, the regions' modes as the bytes say (as sim_load does). */
void ff_load(ff_t *ff, const uint8_t *img);
void ff_recompute_modes(ff_t *ff, uint32_t from, uint32_t len);

#endif
