/* SPDX-License-Identifier: MIT */
#include "tests.h"

void t1_random(void) {}
void t2_cuts(void) {}
void t3_faults(void) {}
void t4_mount_reads(void) {}
void t5_idempotence(void) {}
void t6_metamorphic(void) {}
void t7_sizes(void) {}
void t8_block_fill(void) {}
void t9_full(void) {}
void t10_names(void) {}
void t11_limits(void) {}
void t12_geometry(void) {}
void t13_handles(void) {}
void t14_shared(void) {}
void t15_misuse(void) {}
void t16_hash(void) {}
void t20_fuzz(void) {}
void t21_aging(void) {}
void t22_cost(void) {}
void t23_format(void) {}
void t5_hook(env_t *e, const char *ctx) {
	(void)e;
	(void)ctx;
}
