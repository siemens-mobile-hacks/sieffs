/* SPDX-License-Identifier: MIT */
/*
 * T11: id and index limits, and the caller's buffers at their exact sizes.
 */
#include <stdlib.h>
#include <string.h>
#include "tests.h"

static void finish(env_t *e, const char *ctx) {
	char why[300];
	if (env_image_problem(e, why, sizeof(why), NULL))
		bb_fail(__FILE__, __LINE__, "%s: %s", ctx, why);
	env_rules_ok(e, ctx);
	env_remount_check(e, ctx);
	env_unmount(e);
	t5_hook(e, ctx);
}

/* Small id_limit: creates run out with NOSPC, never an id at or above the limit (fsck checks
 * it); a delete gives ids back; create/delete cycles with few files live never fail. */
static void ids(int layout, uint32_t limit) {
	env_cfg_t c = env_default((sieffs_layout_t)layout);
	env_t e;
	char ctx[120];
	uint8_t d[600];
	tag_fill(d, sizeof(d), 601, 1, 0);
	c.id_limit = limit;
	env_init(&e, &c);
	snprintf(ctx, sizeof(ctx), "T11 %s id_limit 0x%x", bb_layout_name(layout), limit);
	CHECK(!env_format_fresh(&e), "%s: format", ctx);
	int n = 0, rc = 0;
	while (n < 4000) {
		char p[16];
		snprintf(p, sizeof(p), "/f%d", n);
		rc = env_put(&e, p, d, 300);
		if (rc)
			break;
		n++;
	}
	CHECK(rc == SIEFFS_ERR_NOSPC, "%s: creates stopped after %d with %s, not NOSPC", ctx, n, bb_err(rc));
	e.fsck_orphans_ok = 1;
	char why[300];
	if (env_image_problem(&e, why, sizeof(why), NULL))
		bb_fail(__FILE__, __LINE__, "%s: out of ids: %s", ctx, why);
	e.fsck_orphans_ok = 0;
	env_unmount(&e);
	CHECK(!env_mount(&e, 0), "%s: remount out of ids", ctx);
	CHECK(!sieffs_unlink(&e.ram->vol, "/f0"), "%s: unlink", ctx);
	CHECK(!env_put(&e, "/again", d, 300), "%s: a create after a delete", ctx);
	for (int i = 1; i < n; i++) {
		char p[16];
		snprintf(p, sizeof(p), "/f%d", i);
		sieffs_unlink(&e.ram->vol, p);
	}
	uint32_t cycles = bb_iters(3000);
	for (uint32_t i = 0; i < cycles; i++) {
		char p[16];
		snprintf(p, sizeof(p), "/c%u", i % 5);
		sieffs_unlink(&e.ram->vol, p);
		rc = env_put(&e, p, d + (i % 7), 1 + i % 500);
		if (rc) {
			bb_fail(__FILE__, __LINE__, "%s: cycle %u with 5 files live: %s", ctx, i, bb_err(rc));
			break;
		}
	}
	finish(&e, ctx);
	env_free(&e);
}

/* A sparse file far past the volume's size: refused cleanly, the volume intact. */
static void sparse(int layout) {
	env_cfg_t c = env_default((sieffs_layout_t)layout);
	env_t e;
	char ctx[120];
	env_init(&e, &c);
	snprintf(ctx, sizeof(ctx), "T11 %s a write 200 MiB into a file", bb_layout_name(layout));
	CHECK(!env_format_fresh(&e), "%s: format", ctx);
	CHECK(!env_put(&e, "/keep", (const uint8_t *)"keep", 4), "%s: put", ctx);
	sieffs_file_t *f = &e.ram->files[0];
	CHECK(!sieffs_open(&e.ram->vol, "/s", SIEFFS_O_WRONLY | SIEFFS_O_CREAT, e.ram->pieces[0], f), "%s: open", ctx);
	CHECK(sieffs_seek(f, 200 << 20, SIEFFS_SEEK_SET) == 200 << 20, "%s: seek", ctx);
	int w = sieffs_write(f, "x", 1);
	int cl = sieffs_close(f);
	CHECK(w == 1 || w == SIEFFS_ERR_NOSPC, "%s: write returned %s", ctx, bb_err(w));
	CHECK(cl == 0 || cl == SIEFFS_ERR_NOSPC, "%s: close returned %s", ctx, bb_err(cl));
	e.fsck_orphans_ok = w < 0 || cl < 0;
	char why[300];
	if (env_image_problem(&e, why, sizeof(why), NULL))
		bb_fail(__FILE__, __LINE__, "%s: %s", ctx, why);
	e.fsck_orphans_ok = 0;
	env_unmount(&e);
	CHECK(!env_mount(&e, 0), "%s: remount", ctx);
	finish(&e, ctx);
	env_free(&e);
}

/* A small index: the record that would take the volume past 3n/4 is refused (NOSPC), the volume
 * always remounts; reached by creates, by pieces, by a mkdir, with a cut in the last write. */
static void index_limit(int layout, int how) {
	static const char *const hows[] = {"creates", "pieces", "mkdirs"};
	env_cfg_t c = env_default((sieffs_layout_t)layout);
	env_t e;
	char ctx[120], why[300];
	static uint8_t d[256 * 200];
	tag_fill(d, sizeof(d), 602, 1, 0);
	c.index_n = 64;
	c.chunk_size = 256;
	env_init(&e, &c);
	snprintf(ctx, sizeof(ctx), "T11 %s index of 64 filled by %s", bb_layout_name(layout), hows[how]);
	CHECK(!env_format_fresh(&e), "%s: format", ctx);
	int rc = 0, i;
	for (i = 0; i < 200 && !rc; i++) {
		char p[16];
		snprintf(p, sizeof(p), "/x%d", i);
		if (how == 0)
			rc = env_put(&e, p, d, 0);
		else if (how == 1)
			rc = env_put(&e, "/grow", d, 256u * (unsigned)i);
		else
			rc = sieffs_mkdir(&e.ram->vol, p);
		CHECK(e.ram->vol.nrecords <= 48, "%s: %u valid records, past 3n/4", ctx, e.ram->vol.nrecords);
	}
	CHECK(rc == SIEFFS_ERR_NOSPC, "%s: stopped with %s, not NOSPC", ctx, bb_err(rc));
	e.fsck_orphans_ok = 1;
	if (env_image_problem(&e, why, sizeof(why), NULL))
		bb_fail(__FILE__, __LINE__, "%s: at the limit: %s", ctx, why);
	env_unmount(&e);
	rc = env_mount(&e, 0);
	CHECK(rc == 0, "%s: a volume the driver wrote does not remount: %s", ctx, bb_err(rc));
	e.fsck_orphans_ok = 0;
	if (rc)
		goto out;
	/* At the limit, a rewrite of a file (a new record of an id that has one, W4 when cut). */
	env_snap(&e, 0);
	long ops0 = e.ff.ops;
	rc = env_put(&e, "/x0", d, 200);
	long ops = e.ff.ops - ops0;
	for (long k = 0; k < ops; k++) {
		env_restore(&e, 0);
		ff_arm(&e.ff, FF_CUT, k, 1);
		env_put(&e, "/x0", d, 200);
		ff_power_on(&e.ff);
		e.ram->mounted = 0;
		int mrc = env_mount(&e, 0);
		CHECK(mrc == 0, "%s: at the limit, a rewrite cut at op %ld: the volume does not mount: %s", ctx, k, bb_err(mrc));
		env_unmount(&e);
	}
	env_restore(&e, 0);
	finish(&e, ctx);
out:
	env_free(&e);
}

/* Index churn: n 64, many creates, deletes and renames of up to 30 empty files (a record each). */
static void churn(int layout) {
	env_cfg_t c = env_default((sieffs_layout_t)layout);
	env_t e;
	char ctx[120];
	rng_t r;
	c.index_n = 64;
	env_init(&e, &c);
	rng_seed(&r, bb_seed(611));
	snprintf(ctx, sizeof(ctx), "T11 %s index churn", bb_layout_name(layout));
	CHECK(!env_format_fresh(&e), "%s: format", ctx);
	int live[30] = {0};
	uint32_t n = bb_iters(20000);
	for (uint32_t i = 0; i < n; i++) {
		int k = (int)rng_below(&r, 30);
		char p[16], q[16];
		snprintf(p, sizeof(p), "/k%d", k);
		long r0 = e.ff.reads;
		int rc;
		if (!live[k]) {
			rc = env_put(&e, p, NULL, 0);
			live[k] = rc == 0;
		} else if (rng_chance(&r, 50)) {
			rc = sieffs_unlink(&e.ram->vol, p);
			live[k] = rc != 0;
		} else {
			int k2 = (int)rng_below(&r, 30);
			snprintf(q, sizeof(q), "/k%d", k2);
			rc = live[k2] ? 0 : sieffs_rename(&e.ram->vol, p, q);
			if (!live[k2] && rc == 0) {
				live[k] = 0;
				live[k2] = 1;
			}
		}
		if (rc) {
			bb_fail(__FILE__, __LINE__, "%s: op %u: %s", ctx, i, bb_err(rc));
			break;
		}
		if (e.ff.reads - r0 > 20000) {
			bb_fail(__FILE__, __LINE__, "%s: op %u took %ld reads", ctx, i, e.ff.reads - r0);
			break;
		}
	}
	for (int k = 0; k < 30; k++) {
		char p[16];
		sieffs_stat_t st;
		snprintf(p, sizeof(p), "/k%d", k);
		CHECK((sieffs_stat(&e.ram->vol, p, &st) == 0) == live[k], "%s: /k%d is %s", ctx, k, live[k] ? "lost" : "there");
	}
	finish(&e, ctx);
	env_free(&e);
}

/* The caller's buffers at their exact sizes (heap, so ASan sees an overrun), and a scratch one
 * byte short. */
static void buffers(int layout, uint32_t chunk) {
	nor_sim_t sim;
	sieffs_volume_t vol = {0};
	sieffs_config_t cfg;
	char ctx[120];
	uint32_t *keys = calloc(256, 4), *vals = calloc(256, 4);
	sieffs_block_t *blocks = calloc(6, sizeof(sieffs_block_t));
	size_t ss = sieffs_scratch_size(), ps = sieffs_piece_size(chunk);
	uint8_t *scratch = malloc(ss), *piece = malloc(ps), d[9000];
	tag_fill(d, sizeof(d), 603, 1, 0);
	snprintf(ctx, sizeof(ctx), "T11 %s chunk %u exact buffers", bb_layout_name(layout), chunk);
	sim_init(&sim, 65536, 6, 0);
	sim.silent = 1;
	memset(&cfg, 0, sizeof(cfg));
	cfg.layout = (sieffs_layout_t)layout;
	cfg.name = "FFS_0";
	cfg.chunk_size = chunk;
	cfg.index.keys = keys;
	cfg.index.vals = vals;
	cfg.index.n = 256;
	cfg.blocks = blocks;
	cfg.scratch = scratch;
	cfg.scratch_size = (uint32_t)ss - 1;
	int rc = sieffs_mount(&vol, &sim.flash, &cfg);
	CHECK(rc == SIEFFS_ERR_OVERFLOW, "%s: a scratch of sieffs_scratch_size() - 1 bytes mounts with %s, not OVERFLOW", ctx, bb_err(rc));
	if (rc == 0)
		sieffs_unmount(&vol);
	cfg.scratch_size = (uint32_t)ss;
	CHECK(!sieffs_mount(&vol, &sim.flash, &cfg), "%s: mount", ctx);
	CHECK(!sieffs_format(&vol), "%s: format", ctx);
	sieffs_file_t f;
	for (uint32_t size = 1; size < 9000; size = size * 3 + 7) {
		CHECK(!sieffs_open(&vol, "/a-name-of-some-length-Жж", SIEFFS_O_RDWR | SIEFFS_O_CREAT | SIEFFS_O_TRUNC, piece, &f), "%s: open", ctx);
		CHECK(sieffs_write(&f, d, size) == (int)size, "%s: write %u", ctx, size);
		sieffs_seek(&f, (int32_t)(size / 2), SIEFFS_SEEK_SET);
		CHECK(sieffs_write(&f, d + 1, size / 3 + 1) == (int)(size / 3 + 1), "%s: write", ctx);
		CHECK(sieffs_read(&f, d + 8000, 100) >= 0, "%s: read", ctx);
		CHECK(!sieffs_close(&f), "%s: close", ctx);
	}
	CHECK(!sieffs_unmount(&vol), "%s: unmount", ctx);
	sim_free(&sim);
	free(keys);
	free(vals);
	free(blocks);
	free(scratch);
	free(piece);
}

void t11_limits(void) {
	for (int layout = 0; layout < 2; layout++) {
		ids(layout, 0x40);
		ids(layout, 0x100);
		sparse(layout);
		for (int how = 0; how < 3; how++)
			index_limit(layout, how);
		churn(layout);
		for (uint32_t chunk = 256; chunk <= 4096; chunk *= 2)
			buffers(layout, chunk);
	}
}
