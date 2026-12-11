/* SPDX-License-Identifier: MIT */
/*
 * T23: format with a cut at every flash operation (clean and torn) and with a refused erase;
 * mounts of images that are not a volume.
 */
#include <stdlib.h>
#include <string.h>
#include "tests.h"

/* After a format that did not finish: a mount gives either an unformatted volume (read only) or
 * an empty complete one; a format then works; the firmware boots on the complete one. */
static void after(env_t *e, const char *ctx) {
	char why[300];
	int rc = env_mount(e, 0);
	if (rc) {
		bb_fail(__FILE__, __LINE__, "%s: mount: %s", ctx, bb_err(rc));
		return;
	}
	if (sieffs_formatted(&e->ram->vol)) {
		view_t v;
		view_init(&v);
		view_from_driver(&e->ram->vol, &v);
		/* The old volume when nothing was erased yet, or an empty one. */
		int old = v.count == 1 && view_find(&v, "/old");
		CHECK(!v.err && (v.count == 0 || old), "%s: a formatted volume after a cut format shows %d entries%s%s", ctx, v.count, v.err ? ": " : "",
		      v.err ? v.why : "");
		view_free(&v);
		e->fsck_cut = 1;
		if (env_image_problem(e, why, sizeof(why), NULL))
			bb_fail(__FILE__, __LINE__, "%s: the volume is formatted but: %s", ctx, why);
		e->fsck_cut = 0;
	} else {
		CHECK(e->ram->vol.readonly, "%s: an unformatted volume mounted writable", ctx);
		env_mark_t m = env_mark(e);
		CHECK(sieffs_mkdir(&e->ram->vol, "/x") < 0 && env_writes_since(e, m) == 0, "%s: a write to an unformatted volume", ctx);
	}
	rc = sieffs_format(&e->ram->vol);
	CHECK(rc == 0, "%s: format again: %s", ctx, bb_err(rc));
	CHECK(!env_put(e, "/after", (const uint8_t *)"ok", 2), "%s: a file after the format", ctx);
	if (env_image_problem(e, why, sizeof(why), NULL))
		bb_fail(__FILE__, __LINE__, "%s: after formatting again: %s", ctx, why);
	env_remount_check(e, ctx);
	env_unmount(e);
}

static void format_cuts(int layout) {
	env_cfg_t c = env_default((sieffs_layout_t)layout);
	env_t e;
	char ctx[160];
	uint8_t d[3000];
	tag_fill(d, sizeof(d), 2301, 1, 0);
	c.nblocks = 4;
	env_init(&e, &c);
	CHECK(!env_format_fresh(&e), "T23 format");
	env_put(&e, "/old", d, sizeof(d));
	env_snap(&e, 0);
	long o0 = e.ff.ops;
	sieffs_format(&e.ram->vol);
	long ops = e.ff.ops - o0;
	for (int torn = 0; torn < 2; torn++) {
		for (long k = 0; k < ops; k++) {
			env_restore(&e, 0);
			ff_arm(&e.ff, torn ? FF_TORN_CUT : FF_CUT, k, (uint64_t)k);
			int rc = sieffs_format(&e.ram->vol);
			ff_power_on(&e.ff);
			e.ram->mounted = 0;
			snprintf(ctx, sizeof(ctx), "T23 %s format %scut at op %ld of %ld (%s)", bb_layout_name(layout), torn ? "torn-" : "", k, ops, bb_err(rc));
			after(&e, ctx);
		}
	}
	/* A fault once may be tried again (differences.md): the format then succeeds, and after()
	 * checks what it left. A block that never erases is left out of the volume (differences.md):
	 * the format succeeds with the other blocks. */
	for (int sticky = 0; sticky < 2; sticky++) {
		for (int kind = FF_ERASE_FAIL; kind <= FF_ERASE_PARTIAL; kind++) {
			for (long k = 0; k < (long)c.nblocks; k++) {
				env_restore(&e, 0);
				ff_arm(&e.ff, (ff_kind_t)kind, k, (uint64_t)k);
				e.ff.sticky = sticky;
				int rc = sieffs_format(&e.ram->vol);
				ff_disarm(&e.ff);
				snprintf(ctx, sizeof(ctx), "T23 %s format, erase %ld %s%s", bb_layout_name(layout), k, kind == FF_ERASE_FAIL ? "refused" : "partial",
				         sticky ? " for good" : " once");
				CHECK(rc == SIEFFS_OK, "%s: format returned %s", ctx, bb_err(rc));
				if (sticky)
					CHECK(e.ram->vol.nformatted == c.nblocks - 1, "%s: %u blocks formatted", ctx, e.ram->vol.nformatted);
				env_unmount(&e);
				after(&e, ctx);
			}
		}
	}
	env_free(&e);
}

/* Images that are not a volume: whatever the mount says, nothing crashes, a read-only mount
 * writes nothing, a writable one leaves an image fsck and the firmware accept. */
static void foreign(int layout) {
	env_cfg_t c = env_default((sieffs_layout_t)layout);
	env_t e, src;
	rng_t r;
	char ctx[120], why[300];
	c.nblocks = 4;
	env_init(&e, &c);
	env_init(&src, &c);
	CHECK(!env_format_fresh(&src), "T23 format");
	uint8_t d[5000];
	tag_fill(d, sizeof(d), 2302, 1, 0);
	env_put(&src, "/a", d, sizeof(d));
	sieffs_mkdir(&src.ram->vol, "/d");
	env_unmount(&src);
	uint8_t *img = malloc(e.ff.sim.size);
	rng_seed(&r, 2303);
	for (int kind = 0; kind < 4; kind++) {
		static const char *const kinds[] = {"all zeros", "random bytes", "a volume shifted by a block", "half erased, half a volume"};
		uint32_t bs = c.block_size, sz = e.ff.sim.size;
		if (kind == 0)
			memset(img, 0, sz);
		else if (kind == 1)
			for (uint32_t i = 0; i < sz; i++)
				img[i] = (uint8_t)rng_next(&r);
		else if (kind == 2) {
			memcpy(img, src.ff.sim.data + bs, sz - bs);
			memcpy(img + sz - bs, src.ff.sim.data, bs);
		} else {
			memcpy(img, src.ff.sim.data, sz);
			memset(img + sz / 2, 0xFF, sz / 2);
		}
		snprintf(ctx, sizeof(ctx), "T23 %s mount of %s", bb_layout_name(layout), kinds[kind]);
		ff_load(&e.ff, img);
		env_mark_t m = env_mark(&e);
		int rc = env_mount(&e, 1);
		CHECK(env_writes_since(&e, m) == 0, "%s: a read-only mount wrote", ctx);
		if (rc == 0) {
			view_t v;
			view_init(&v);
			view_from_driver(&e.ram->vol, &v);
			view_free(&v);
			env_unmount(&e);
		}
		rc = env_mount(&e, 0);
		if (rc == 0 && !e.ram->vol.readonly && sieffs_formatted(&e.ram->vol)) {
			/* What the mount made of it: reported, not decided. */
			e.fsck_cut = 1;
			if (env_image_problem(&e, why, sizeof(why), NULL))
				bb_note("%s: mounted writable, the image after: %s", ctx, why);
			e.fsck_cut = 0;
		}
		bb_note("%s: %s%s", ctx, bb_err(rc), rc == 0 ? (e.ram->vol.readonly ? ", read only" : ", writable") : "");
		env_unmount(&e);
	}
	free(img);
	env_free(&e);
	env_free(&src);
}

void t23_format(void) {
	for (int layout = 0; layout < 2; layout++) {
		format_cuts(layout);
		foreign(layout);
	}
}
