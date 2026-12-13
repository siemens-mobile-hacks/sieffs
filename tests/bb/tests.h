/* SPDX-License-Identifier: MIT */
#ifndef BB_TESTS_H
#define BB_TESTS_H

#include "env.h"

/* Every group: named for BB_ONLY and BB_SKIP (comma separated). */
void t_smoke(void);
void t_phones(void);
void t1_random(void);
void t2_cuts(void);
void t3_faults(void);
void t3_fixed(void);
void t4_mount_reads(void);
void t5_idempotence(void);
void t6_metamorphic(void);
void t7_sizes(void);
void t7_phone(const env_cfg_t *c, const char *ctx);
void t8_block_fill(void);
void t9_full(void);
void t10_names(void);
void t11_limits(void);
void t12_geometry(void);
void t13_handles(void);
void t14_shared(void);
void t15_misuse(void);
void t16_hash(void);
void t20_fuzz(void);
void t21_aging(void);
void t22_cost(void);
void t23_format(void);

/* T5's hook: every image a group leaves goes through it (mount twice, readonly, scan_first). */
void t5_hook(env_t *e, const char *ctx);

/* Tagged data: every byte depends on file serial, generation and offset; never 0x00 or 0xFF. */
void tag_fill(uint8_t *buf, uint32_t len, uint32_t serial, uint32_t gen, uint32_t off);
uint8_t tag_byte(uint32_t serial, uint32_t gen, uint32_t off);

#endif
