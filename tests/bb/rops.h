/* SPDX-License-Identifier: MIT */
/*
 * The random operation driver (test-plan §1.4): an op list drawn from a seed, run against the
 * driver and the model side by side, with power-cut sweeps (T2) and flash faults (T3) on the
 * way; a failing list is shrunk (ddmin) and printed.
 */
#ifndef BB_ROPS_H
#define BB_ROPS_H

#include "model.h"

typedef enum {
	OP_OPEN, OP_CLOSE, OP_FLUSH, OP_READ, OP_WRITE, OP_SEEK, OP_TRUNC, OP_UNLINK, OP_MKDIR, OP_RMDIR,
	OP_RENAME, OP_STAT, OP_READDIR, OP_SETATTR, OP_SETTIME, OP_STATVFS, OP_GC, OP_CLOCK, OP_REMOUNT,
	OP_WALK, OP__N
} opkind_t;

typedef struct op {
	uint8_t kind, slot, flags, whence;
	uint16_t p1, p2;
	int32_t a;
	uint32_t b;
} op_t;

enum { RM_PLAIN, RM_CUTS, RM_FAULTS };
enum { PROF_DEFAULT, PROF_MULTI, PROF_FILL };

typedef struct rcfg {
	env_cfg_t ec;
	uint64_t seed;
	int mode;
	int profile;
	int cut_samples;   /* cut points tried per call (all when it has fewer ops) */
	int sweep_pct;     /* calls swept, percent */
	int fault_pct;     /* calls faulted, percent */
	int continue_pct;  /* sweeps continued from a cut state, percent */
	int check_every;   /* full checks every this many ops */
	int remount_pct;
} rcfg_t;

typedef struct rstats {
	long ops, skipped, nospc, sweeps, cuts, faults, remounts, fault_errors, wronly_reads, nospc_leaks, nospc_stay;
} rstats_t;

/* A configuration drawn from a seed (§1.4's config space). */
rcfg_t rops_config(uint64_t seed, int layout, int mode, int profile);
/* An op list drawn from a seed. */
op_t *rops_generate(const rcfg_t *c, int n);
/* Runs the list; 0, or 1 with the failure in why and the op's index in *at. */
int rops_run(const rcfg_t *c, const op_t *ops, int n, char *why, size_t wn, int *at, rstats_t *st);
/* Shrinks a failing list in place, returns its new length. */
int rops_shrink(const rcfg_t *c, op_t *ops, int n, int budget);
void rops_print(const op_t *ops, int n, FILE *out);
const char *rops_path(int i);
int rops_npaths(void);

/* One seed: generate, run, and on failure shrink and report. Returns 1 on failure. */
int rops_seed(const rcfg_t *c, int nops, rstats_t *st);

#endif
