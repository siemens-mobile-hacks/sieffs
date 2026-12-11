/* SPDX-License-Identifier: MIT */
/*
 * Black-box tests of sieffs: only include/sieffs.h, the NOR simulator and the model of the
 * stock firmware's mount (tests/fw_model.h) are used. Common helpers.
 */
#ifndef BB_H
#define BB_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include "sieffs.h"

/* xorshift64*: every random test draws from one of these, seeded from BB_SEED or the test's own. */
typedef struct {
	uint64_t s;
} rng_t;

void rng_seed(rng_t *r, uint64_t seed);
uint64_t rng_next(rng_t *r);
uint32_t rng_below(rng_t *r, uint32_t n);
uint32_t rng_range(rng_t *r, uint32_t lo, uint32_t hi); /* inclusive */
int rng_chance(rng_t *r, uint32_t percent);

/* BB_SCALE (default 1) multiplies iteration counts. */
uint32_t bb_scale(void);
uint32_t bb_iters(uint32_t base);
/* The seed a random test starts from: BB_SEED when set, else the given default. */
uint64_t bb_seed(uint64_t dflt);
int bb_seed_fixed(void);
int bb_env_int(const char *name, int dflt);

/* Failure accounting. A check that fails prints the test, its seed and the message. */
extern const char *bb_test;
extern uint64_t bb_cur_seed;
extern long bb_checks, bb_fails, bb_test_fails;
extern int bb_quiet, bb_mute;

void bb_fail(const char *file, int line, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void bb_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define CHECK(cond, ...)                                       \
	do {                                                       \
		bb_checks++;                                           \
		if (!(cond))                                           \
			bb_fail(__FILE__, __LINE__, __VA_ARGS__);          \
	} while (0)

#define CHECK_EQ(a, b, what)                                                                        \
	do {                                                                                            \
		long long _a = (long long)(a), _b = (long long)(b);                                         \
		bb_checks++;                                                                                \
		if (_a != _b)                                                                               \
			bb_fail(__FILE__, __LINE__, "%s: %lld, expected %lld", (what), _a, _b);                \
	} while (0)

const char *bb_err(int code);

/* Runs fn(arg) in a child process: a crash there is one failure here, not the end of the run.
 * The child's failures are counted here too. */
void bb_isolated(const char *what, void (*fn)(void *), void *arg);

/* Layout names for messages. */
static inline const char *bb_layout_name(int layout) {
	return layout == SIEFFS_LAYOUT_ELKA ? "ELKA" : "SGOLD2";
}

/* UTF-8 <-> UTF-16 for names (no validation beyond what the tests need). */
int utf8_to_utf16(const char *s, uint16_t *out, int max);
int utf16_to_utf8(const uint16_t *u, int n, char *out, int max);

#endif
