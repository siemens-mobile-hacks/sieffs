/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "tests.h"

extern long bb_test_fails;

static const struct {
	const char *name;
	void (*fn)(void);
	int soak_only;
} groups[] = {
	{"smoke", t_smoke, 0},
	{"phones", t_phones, 0},
	{"t1", t1_random, 0},
	{"t2", t2_cuts, 0},
	{"t3", t3_faults, 0},
	{"t3f", t3_fixed, 0},
	{"t4", t4_mount_reads, 0},
	{"t5", t5_idempotence, 0},
	{"t13", t13_handles, 0},
	{"t14", t14_shared, 0},
	{"t11", t11_limits, 0},
	{"t7", t7_sizes, 0},
	{"t9", t9_full, 0},
	{"t16", t16_hash, 0},
	{"t23", t23_format, 0},
	{"t20", t20_fuzz, 0},
	{"t21", t21_aging, 0},
	{"t22", t22_cost, 0},
	{"t6", t6_metamorphic, 0},
	{"t8", t8_block_fill, 0},
	{"t10", t10_names, 0},
	{"t12", t12_geometry, 0},
	{"t15", t15_misuse, 0},
};

static int listed(const char *list, const char *name) {
	size_t n = strlen(name);
	const char *p = list;
	while (p && *p) {
		const char *end = strchr(p, ',');
		size_t len = end ? (size_t)(end - p) : strlen(p);
		if (len == n && !strncmp(p, name, n))
			return 1;
		p = end ? end + 1 : NULL;
	}
	return 0;
}

uint8_t tag_byte(uint32_t serial, uint32_t gen, uint32_t off) {
	uint32_t v = serial * 0x9E3779B1u ^ gen * 0x85EBCA77u ^ off * 0xC2B2AE3Du;
	v ^= v >> 15;
	v *= 0x2C1B3C6Du;
	v ^= v >> 13;
	return (uint8_t)(v % 254 + 1);
}

void tag_fill(uint8_t *buf, uint32_t len, uint32_t serial, uint32_t gen, uint32_t off) {
	for (uint32_t i = 0; i < len; i++)
		buf[i] = tag_byte(serial, gen, off + i);
}

int main(int argc, char **argv) {
	const char *only = getenv("BB_ONLY"), *skip = getenv("BB_SKIP");
	int failed_groups = 0;
	char failed_names[512] = "";
	if (argc > 1)
		only = argv[1];
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (size_t i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
		struct timespec t0, t1;
		long before = bb_fails;
		if (only && *only && !listed(only, groups[i].name))
			continue;
		if (skip && listed(skip, groups[i].name)) {
			printf("%-6s skipped (BB_SKIP)\n", groups[i].name);
			continue;
		}
		bb_test = groups[i].name;
		bb_test_fails = 0;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		groups[i].fn();
		clock_gettime(CLOCK_MONOTONIC, &t1);
		printf("%-6s %s  %.1f s  (%ld failures)\n", groups[i].name, bb_fails == before ? "ok  " : "FAIL",
		       (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9, bb_fails - before);
		if (bb_fails != before) {
			failed_groups++;
			strncat(failed_names, groups[i].name, sizeof(failed_names) - strlen(failed_names) - 2);
			strcat(failed_names, " ");
		}
	}
	printf("black-box: %ld checks, %ld failures%s%s\n", bb_checks, bb_fails, failed_groups ? " in: " : "", failed_names);
	return bb_fails ? 1 : 0;
}
