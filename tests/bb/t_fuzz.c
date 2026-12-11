/* SPDX-License-Identifier: MIT */
/*
 * T20: a deterministic mutation fuzzer over small volumes (fresh, cut), structure-aware (FIT
 * fields, block headers, record bytes) and raw (1 -> 0 bit flips, any byte). For each image:
 * a read-only mount writes nothing; a full walk and read of every file; a writable mount and
 * a few ops; reads bounded by the image's size. Runs in a child process per batch, so a crash is
 * a failure here. Plus a tree 2000 directories deep, mounted on a small stack.
 */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tests.h"

typedef struct fz {
	int layout;
	uint64_t seed;
	uint32_t iters;
	long *execs;
	long nor_breaks, mends;
} fz_t;

static void seed_images(env_t *e, uint8_t **img, int *n) {
	uint8_t d[6100];
	tag_fill(d, sizeof(d), 2001, 1, 0);
	env_format_fresh(e);
	sieffs_mkdir(&e->ram->vol, "/d");
	env_put(e, "/d/a", d, 2500);
	env_put(e, "/b", d + 1, 300);
	env_put(e, "/c", d + 2, 6000);
	env_unmount(e);
	img[(*n)++] = memcpy(malloc(e->ff.sim.size), e->ff.sim.data, e->ff.sim.size);
	/* Cuts in a rewrite and a rename. */
	for (int k = 3; k < 30 && *n < 6; k += 9) {
		ff_load(&e->ff, img[0]);
		env_mount(e, 0);
		ff_arm(&e->ff, FF_CUT, k, 1);
		if (k < 12)
			env_put(e, "/c", d + 3, 4000);
		else
			sieffs_rename(&e->ram->vol, "/d/a", "/z");
		ff_power_on(&e->ff);
		e->ram->mounted = 0;
		img[(*n)++] = memcpy(malloc(e->ff.sim.size), e->ff.sim.data, e->ff.sim.size);
	}
}

static void mutate(rng_t *r, uint8_t *img, const env_cfg_t *c) {
	uint32_t bs = c->block_size, nb = c->nblocks;
	int elka = c->layout == SIEFFS_LAYOUT_ELKA;
	int muts = 1 + (int)rng_below(r, 4);
	for (int m = 0; m < muts; m++) {
		uint32_t b = rng_below(r, nb);
		uint8_t *blk = img + (size_t)b * bs;
		uint32_t unit = elka ? 32 : 16, top = elka ? bs - 64 : bs - 16;
		uint32_t slot = rng_below(r, 24);
		uint32_t at = top - slot * unit;
		switch (rng_below(r, 7)) {
		case 0: /* a FIT field: state, id, size or offset */
			blk[at + 4 * rng_below(r, 4) + rng_below(r, 4)] &= (uint8_t)rng_next(r);
			break;
		case 1: /* a FIT field set to a chosen value */
		{
			static const uint32_t vals[] = {0, 0xFFFFFFFF, 0xFFFFFFFC, 0xFFFFFFF0, 0xFFFFFFC0, 0xFFFFFF00, 1, 0x7FFFFFFF, 0x10000, 10, 11};
			uint32_t v = vals[rng_below(r, sizeof(vals) / sizeof(vals[0]))];
			memcpy(blk + at + 4 * rng_below(r, 4), &v, 4);
			break;
		}
		case 2: /* the block header: name, counter, state */
		{
			uint32_t h = elka ? bs - 32 : 0;
			blk[h + rng_below(r, 16)] = (uint8_t)rng_next(r);
			break;
		}
		case 3: /* a byte of the data area (records: headers, parts, directory entries) */
			blk[(elka ? 0 : 16) + rng_below(r, bs / 4)] = (uint8_t)rng_next(r);
			break;
		case 4: /* 1 -> 0 bit flips anywhere */
			for (int i = 0; i < 4; i++)
				blk[rng_below(r, bs)] &= (uint8_t)~(1u << rng_below(r, 8));
			break;
		case 5: /* any byte anywhere */
			blk[rng_below(r, bs)] = (uint8_t)rng_next(r);
			break;
		default: /* a word of a record in the data area cleared */
			memset(blk + ((elka ? 0 : 16) + rng_below(r, bs / 4)) / 4 * 4, 0, 4);
			break;
		}
	}
}

static void fuzz_child(void *p) {
	fz_t *f = p;
	env_cfg_t c = env_default((sieffs_layout_t)f->layout);
	env_t e;
	rng_t r;
	uint8_t *img[8];
	int nimg = 0;
	c.nblocks = 4;
	env_init(&e, &c);
	seed_images(&e, img, &nimg);
	uint8_t *work = malloc(e.ff.sim.size);
	rng_seed(&r, f->seed);
	long fails0 = bb_test_fails;
	for (uint32_t it = 0; it < f->iters; it++) {
		char ctx[120];
		memcpy(work, img[rng_below(&r, (uint32_t)nimg)], e.ff.sim.size);
		mutate(&r, work, &c);
		snprintf(ctx, sizeof(ctx), "T20 %s seed %llu iteration %u", bb_layout_name(f->layout), (unsigned long long)f->seed, it);
		bb_mute = bb_test_fails - fails0 > 10;
		ff_load(&e.ff, work);
		e.ff.sim.failed = 0;
		env_mark_t m = env_mark(&e);
		int rc = env_mount(&e, 1);
		CHECK(env_writes_since(&e, m) == 0, "%s: a read-only mount wrote %ld ops", ctx, env_writes_since(&e, m));
		CHECK(e.ff.reads - m.reads <= 64L * (long)(c.nblocks * c.block_size / 16), "%s: a read-only mount took %ld reads", ctx, e.ff.reads - m.reads);
		if (rc == 0) {
			view_t v;
			view_init(&v);
			m = env_mark(&e);
			view_from_driver(&e.ram->vol, &v);
			CHECK(e.ff.reads - m.reads <= 200000, "%s: a walk took %ld reads", ctx, e.ff.reads - m.reads);
			view_free(&v);
			env_unmount(&e);
		}
		int clean, boots = env_fw(&e, &clean, NULL, 0) == 0;
		m = env_mark(&e);
		long f1 = bb_test_fails;
		rc = env_mount(&e, 0);
		/* The documented mends (entries of no header, orphans) are the firmware's to leave: counted. */
		if (rc == 0 && boots && clean && env_writes_since(&e, m)) {
			CHECK(e.ram->vol.mended, "%s: the firmware would boot it unchanged, the driver's mount wrote %ld ops and mended nothing", ctx,
			      env_writes_since(&e, m));
			f->mends++;
		}
		if (rc == 0 && boots && !clean && !e.ram->vol.readonly) {
			char why[300];
			int clean2;
			int boots2 = env_fw(&e, &clean2, why, sizeof(why)) == 0;
			/* Blocks of another name are left for the firmware to format (differences.md). */
			const fw_result_t *fr = env_fw_last();
			clean2 = !fr->roundings && !fr->incomplete && !fr->duplicates && !fr->reclaim && !fr->full_blocks;
			CHECK(boots2 && clean2, "%s: after the driver's mount the firmware would still change something: %s", ctx, why);
		}
		const char *out = getenv("BB_T20_OUT");
		if (out && bb_test_fails > f1) {
			char fn[300];
			snprintf(fn, sizeof(fn), "%s-%s-%llu-%u.before", out, bb_layout_name(f->layout), (unsigned long long)f->seed, it);
			FILE *o = fopen(fn, "wb");
			if (o) {
				fwrite(work, 1, e.ff.sim.size, o);
				fclose(o);
			}
			snprintf(fn, sizeof(fn), "%s-%s-%llu-%u.after", out, bb_layout_name(f->layout), (unsigned long long)f->seed, it);
			if ((o = fopen(fn, "wb"))) {
				fwrite(e.ff.sim.data, 1, e.ff.sim.size, o);
				fclose(o);
			}
		}
		if (rc == 0 && !e.ram->vol.readonly && sieffs_formatted(&e.ram->vol)) {
			uint8_t d[700];
			memset(d, 0x42, sizeof(d));
			env_put(&e, "/fz", d, (uint32_t)rng_below(&r, sizeof(d)));
			sieffs_mkdir(&e.ram->vol, "/fzd");
			sieffs_rename(&e.ram->vol, "/b", "/fzd/b");
			sieffs_unlink(&e.ram->vol, "/c");
			sieffs_gc(&e.ram->vol, 0);
			view_t v;
			view_init(&v);
			view_from_driver(&e.ram->vol, &v);
			view_free(&v);
			char why[300];
			int clean3;
			if (boots && !e.ff.sim.failed && env_fw(&e, &clean3, why, sizeof(why)))
				bb_fail(__FILE__, __LINE__, "%s: the firmware booted the image, after the driver's writes it would not: %s", ctx, why);
		}
		env_unmount(&e);
		/* Programs over bytes the damage left in space the volume holds free: counted. */
		f->nor_breaks += e.ff.sim.failed;
		bb_mute = 0;
		(*f->execs)++;
	}
	if (f->mends)
		bb_note("T20 %s seed %llu: %ld images the firmware takes as they are and the driver's mount mends", bb_layout_name(f->layout),
		        (unsigned long long)f->seed, f->mends);
	if (f->nor_breaks)
		bb_note("T20 %s seed %llu: %ld images where the driver programmed over bytes the damage left in free space", bb_layout_name(f->layout),
		        (unsigned long long)f->seed, f->nor_breaks);
	for (int i = 0; i < nimg; i++)
		free(img[i]);
	free(work);
	env_free(&e);
}

/* A tree 2000 directories deep, made by renames (no path reaches its bottom). */
typedef struct deep {
	env_t *e;
	int rc;
	long nrec;
} deep_t;

static void *deep_mount(void *p) {
	deep_t *d = p;
	d->rc = env_mount(d->e, 0);
	return NULL;
}

static void deep_tree(int layout) {
	env_cfg_t c = env_default((sieffs_layout_t)layout);
	env_t e;
	char ctx[80];
	c.nblocks = 64;
	c.index_n = 8192;
	env_init(&e, &c);
	snprintf(ctx, sizeof(ctx), "T20 %s a tree 2000 deep", bb_layout_name(layout));
	CHECK(!env_format_fresh(&e), "%s: format", ctx);
	CHECK(!sieffs_mkdir(&e.ram->vol, "/a"), "%s: mkdir", ctx);
	int depth = 1;
	for (; depth < 2000; depth++) {
		if (sieffs_mkdir(&e.ram->vol, "/b") || sieffs_rename(&e.ram->vol, "/a", "/b/a") || sieffs_rename(&e.ram->vol, "/b", "/a"))
			break;
	}
	bb_note("%s: %d levels", ctx, depth);
	env_unmount(&e);
	/* The NuttX budget is 16 KiB; ASan's frames are larger, so four times that here. */
	pthread_attr_t at;
	pthread_t th;
	deep_t d = {&e, -1, 0};
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, 64 * 1024);
	if (pthread_create(&th, &at, deep_mount, &d) == 0) {
		pthread_join(th, NULL);
		CHECK(d.rc == 0, "%s: mount on a small stack: %s", ctx, bb_err(d.rc));
		CHECK(!e.ram->vol.mended, "%s: the mount mended %u (deleted what it could not reach?)", ctx, e.ram->vol.mended);
	}
	pthread_attr_destroy(&at);
	char why[300];
	if (d.rc == 0 && env_image_problem(&e, why, sizeof(why), NULL))
		bb_fail(__FILE__, __LINE__, "%s: %s", ctx, why);
	env_unmount(&e);
	env_free(&e);
}

static void deep_child(void *p) {
	deep_tree(*(int *)p);
}

void t20_fuzz(void) {
	uint32_t batches = bb_iters(10), per = 150;
	static long execs;
	for (int layout = 0; layout < 2; layout++) {
		for (uint32_t b = 0; b < batches; b++) {
			fz_t f = {layout, bb_seed(20000) + b * 7919 + (uint64_t)layout, per, &execs, 0, 0};
			char what[80];
			snprintf(what, sizeof(what), "T20 %s seed %llu", bb_layout_name(layout), (unsigned long long)f.seed);
			bb_isolated(what, fuzz_child, &f);
			if (bb_seed_fixed())
				break;
		}
		char what[60];
		snprintf(what, sizeof(what), "T20 %s deep tree", bb_layout_name(layout));
		bb_isolated(what, deep_child, &layout);
	}
	bb_note("T20: %u batches of %u images per layout", batches, per);
}
