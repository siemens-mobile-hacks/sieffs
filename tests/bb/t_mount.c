/* SPDX-License-Identifier: MIT */
/*
 * T4: a mount that cannot read something deletes nothing it cannot prove dead.
 * T5: mount idempotence (a hook the other groups call on the images they leave), scan_first
 * metamorphic, cuts of the mount's own repairs two levels deep.
 */
#include <stdlib.h>
#include <string.h>
#include "tests.h"

/* An env of the same geometry for images loaded from another (one per configuration). */
static env_t hook_env;
static int hook_ready;
static env_cfg_t hook_cfg;

static env_t *scratch_env(const env_cfg_t *c) {
	if (!hook_ready || memcmp(&hook_cfg, c, sizeof(*c))) {
		if (hook_ready)
			env_free(&hook_env);
		env_init(&hook_env, c);
		hook_cfg = *c;
		hook_ready = 1;
	}
	return &hook_env;
}

static void load(env_t *dst, const env_t *src) {
	env_unmount(dst);
	ff_load(&dst->ff, src->ff.sim.data);
	ff_power_on(&dst->ff);
	dst->ff.sim.failed = 0;
}

/* T5 on an image a group leaves (not mounted by the caller while this runs): a read-only mount
 * writes nothing; mount, unmount, mount: the second writes nothing and shows the same; a clean
 * image shows the same whichever block the scan starts at. */
void t5_hook(env_t *e, const char *ctx) {
	env_t *h = scratch_env(&e->c);
	view_t a, b;
	env_mark_t m;
	view_init(&a);
	view_init(&b);
	load(h, e);
	m = env_mark(h);
	int rc = env_mount(h, 1);
	CHECK(env_writes_since(h, m) == 0, "%s: T5: a read-only mount wrote %ld ops", ctx, env_writes_since(h, m));
	if (rc == 0) {
		view_from_driver(&h->ram->vol, &a);
		env_unmount(h);
	}
	rc = env_mount(h, 0);
	CHECK(rc == 0, "%s: T5: mount: %s", ctx, bb_err(rc));
	if (rc) {
		view_free(&a);
		return;
	}
	int repaired = h->ram->vol.repairs || h->ram->vol.mended;
	view_from_driver(&h->ram->vol, &b);
	env_unmount(h);
	m = env_mark(h);
	rc = env_mount(h, 0);
	CHECK(rc == 0 && env_writes_since(h, m) == 0 && !h->ram->vol.repairs && !h->ram->vol.mended,
	      "%s: T5: a second mount: %s, %ld ops, repairs %u mended %u", ctx, bb_err(rc), env_writes_since(h, m), h->ram->vol.repairs,
	      h->ram->vol.mended);
	view_clear(&a);
	view_from_driver(&h->ram->vol, &a);
	char why[300];
	if (view_diff(&a, &b, why, sizeof(why)))
		bb_fail(__FILE__, __LINE__, "%s: T5: the second mount shows otherwise: %s", ctx, why);
	env_unmount(h);
	if (!repaired) {
		env_cfg_t c = e->c;
		for (uint32_t sf = 0; sf < c.nblocks; sf++) {
			c.scan_first = sf;
			env_t *k = scratch_env(&c);
			load(k, e);
			m = env_mark(k);
			rc = env_mount(k, 0);
			if (rc) {
				bb_fail(__FILE__, __LINE__, "%s: T5: mount with scan_first %u: %s", ctx, sf, bb_err(rc));
				continue;
			}
			view_clear(&a);
			view_from_driver(&k->ram->vol, &a);
			CHECK(env_writes_since(k, m) == 0, "%s: T5: a mount of a clean image with scan_first %u wrote %ld ops", ctx, sf, env_writes_since(k, m));
			if (view_diff(&a, &b, why, sizeof(why)))
				bb_fail(__FILE__, __LINE__, "%s: T5: scan_first %u shows otherwise: %s", ctx, sf, why);
			env_unmount(k);
		}
	}
	view_free(&a);
	view_free(&b);
}

/* ------------------------------------------------------------------------------------------- */

/* Images for T4 and T5: a clean volume, and volumes a cut left in a write, a rename, a delete. */
typedef struct images {
	int n;
	uint8_t *img[16];
	char what[16][80];
} images_t;

static void add_image(images_t *im, const env_t *e, const char *what) {
	if (im->n >= 16)
		return;
	im->img[im->n] = malloc(e->ff.sim.size);
	memcpy(im->img[im->n], e->ff.sim.data, e->ff.sim.size);
	snprintf(im->what[im->n], sizeof(im->what[0]), "%s", what);
	im->n++;
}

static void populate(env_t *e) {
	uint8_t d[7100];
	tag_fill(d, sizeof(d), 401, 1, 0);
	env_format_fresh(e);
	sieffs_mkdir(&e->ram->vol, "/d");
	sieffs_mkdir(&e->ram->vol, "/d/e");
	env_put(e, "/a", d, 5000);
	env_put(e, "/d/b", d + 1, 1300);
	env_put(e, "/d/e/c", d + 2, 7000);
	env_put(e, "/tmp", d + 3, 2000);
	env_put(e, "/tmp", d + 4, 2500);
}

static void cut_images(env_t *e, images_t *im, const char *name, void (*fn)(env_t *)) {
	long ops;
	populate(e);
	env_snap(e, 0);
	long p0 = e->ff.ops;
	fn(e);
	ops = e->ff.ops - p0;
	for (long k = 0; k < ops && im->n < 16; k += ops / 4 + 1) {
		char what[80];
		env_restore(e, 0);
		ff_arm(&e->ff, FF_CUT, k, 1);
		fn(e);
		snprintf(what, sizeof(what), "%s cut at op %ld", name, k);
		add_image(im, e, what);
		ff_power_on(&e->ff);
		e->ram->mounted = 0;
	}
}

static void c_write(env_t *e) {
	uint8_t d[3000];
	tag_fill(d, sizeof(d), 402, 1, 0);
	env_put(e, "/a", d, sizeof(d));
}

static void c_rename(env_t *e) {
	sieffs_rename(&e->ram->vol, "/d/b", "/d/e/b2");
}

static void c_unlink(env_t *e) {
	sieffs_unlink(&e->ram->vol, "/d/e/c");
}

static void make_images(env_t *e, images_t *im) {
	populate(e);
	add_image(im, e, "a clean volume");
	cut_images(e, im, "a rewrite", c_write);
	cut_images(e, im, "a rename", c_rename);
	cut_images(e, im, "an unlink", c_unlink);
}

static void free_images(images_t *im) {
	for (int i = 0; i < im->n; i++)
		free(im->img[i]);
	im->n = 0;
}

static int rec_in(const ff_t *ff, const ff_rec_t *r, long n, const ff_rec_t *x) {
	(void)ff;
	for (long i = 0; i < n; i++)
		if (r[i].type == x->type && r[i].off == x->off && r[i].len == x->len && r[i].hash == x->hash)
			return 1;
	return 0;
}

void t4_mount_reads(void) {
	for (int layout = 0; layout < 2; layout++) {
		env_cfg_t c = env_default((sieffs_layout_t)layout);
		env_t e;
		images_t im = {0};
		c.nblocks = 4;
		env_init(&e, &c);
		make_images(&e, &im);
		for (int i = 0; i < im.n; i++) {
			view_t truth, v;
			char ctx[200], why[300];
			view_init(&truth);
			view_init(&v);
			/* The image's true state: what a fault-free mount shows. */
			ff_load(&e.ff, im.img[i]);
			ff_power_on(&e.ff);
			if (env_mount(&e, 0)) {
				bb_fail(__FILE__, __LINE__, "T4 %s %s: a fault-free mount fails", bb_layout_name(layout), im.what[i]);
				continue;
			}
			view_from_driver(&e.ram->vol, &truth);
			env_unmount(&e);
			/* The programs a fault-free mount does, and its reads. */
			ff_load(&e.ff, im.img[i]);
			long r0 = e.ff.reads;
			ff_rec_start(&e.ff);
			env_mount(&e, 0);
			ff_rec_stop(&e.ff);
			env_unmount(&e);
			long nreads = e.ff.reads - r0, nclean = e.ff.nrecs;
			ff_rec_t *clean = malloc(sizeof(ff_rec_t) * (size_t)(nclean ? nclean : 1));
			if (nclean)
				memcpy(clean, e.ff.recs, sizeof(ff_rec_t) * (size_t)nclean);
			long step = nreads > 200 ? nreads / 200 : 1;
			long fails0 = bb_test_fails;
			for (int sticky = 0; sticky < 2; sticky++) {
				for (long at = 0; at < nreads; at += step) {
					snprintf(ctx, sizeof(ctx), "T4 %s %s: read %ld of %ld fails%s", bb_layout_name(layout), im.what[i], at, nreads,
					         sticky ? " for good" : " once");
					bb_mute = bb_test_fails != fails0;
					ff_load(&e.ff, im.img[i]);
					ff_arm(&e.ff, FF_READ_FAIL, at, 5);
					e.ff.sticky = sticky;
					ff_rec_start(&e.ff);
					int rc = env_mount(&e, 0);
					ff_rec_stop(&e.ff);
					ff_disarm(&e.ff);
					for (long k = 0; k < e.ff.nrecs; k++)
						if (!rec_in(&e.ff, clean, nclean, &e.ff.recs[k])) {
							bb_fail(__FILE__, __LINE__, "%s: the mount (%s) did a %s at 0x%x+%u a fault-free mount does not", ctx, bb_err(rc),
							        e.ff.recs[k].type == 'e' ? "erase" : "program", e.ff.recs[k].off, e.ff.recs[k].len);
							break;
						}
					if (rc == 0) {
						view_clear(&v);
						view_from_driver(&e.ram->vol, &v);
						/* Mounted, it shows all of it or says it could not read something. */
						if (!v.err && !e.ram->vol.readonly && view_diff(&truth, &v, why, sizeof(why)))
							bb_fail(__FILE__, __LINE__, "%s: mounted read-write showing otherwise: %s", ctx, why);
					}
					env_unmount(&e);
					rc = env_mount(&e, 0);
					CHECK(rc == 0, "%s: the next mount: %s", ctx, bb_err(rc));
					view_clear(&v);
					view_from_driver(&e.ram->vol, &v);
					if (view_diff(&truth, &v, why, sizeof(why)))
						bb_fail(__FILE__, __LINE__, "%s: the next mount shows otherwise (lost): %s", ctx, why);
					env_unmount(&e);
					bb_mute = 0;
				}
			}
			if (bb_test_fails - fails0 > 1)
				fprintf(stderr, "  (T4 %s %s: %ld failures)\n", bb_layout_name(layout), im.what[i], bb_test_fails - fails0);
			free(clean);
			view_free(&truth);
			view_free(&v);
		}
		free_images(&im);
		env_free(&e);
	}
}

/* T5: the images, through the hook; then the mount's own repairs cut, two levels deep: the
 * final state is the one an uncut repair leaves, and the firmware boots at every level. */
void t5_idempotence(void) {
	for (int layout = 0; layout < 2; layout++) {
		env_cfg_t c = env_default((sieffs_layout_t)layout);
		env_t e;
		images_t im = {0};
		c.nblocks = 4;
		env_init(&e, &c);
		make_images(&e, &im);
		for (int i = 0; i < im.n; i++) {
			char ctx[200], why[300];
			view_t want, v;
			view_init(&want);
			view_init(&v);
			snprintf(ctx, sizeof(ctx), "T5 %s %s", bb_layout_name(layout), im.what[i]);
			e.fsck_cut = i > 0;
			ff_load(&e.ff, im.img[i]);
			ff_power_on(&e.ff);
			t5_hook(&e, ctx);
			env_mark_t m = env_mark(&e);
			if (env_mount(&e, 0)) {
				bb_fail(__FILE__, __LINE__, "%s: mount", ctx);
				continue;
			}
			long ops = env_writes_since(&e, m);
			view_from_driver(&e.ram->vol, &want);
			env_unmount(&e);
			for (long k1 = 0; k1 < ops; k1++) {
				ff_load(&e.ff, im.img[i]);
				ff_arm(&e.ff, FF_CUT, k1, 1);
				env_mount(&e, 0);
				e.ram->mounted = 0;
				ff_power_on(&e.ff);
				int clean;
				snprintf(ctx, sizeof(ctx), "T5 %s %s, its repair cut at op %ld", bb_layout_name(layout), im.what[i], k1);
				if (env_fw(&e, &clean, why, sizeof(why)))
					bb_fail(__FILE__, __LINE__, "%s: the firmware would not boot: %s", ctx, why);
				uint8_t *lvl1 = malloc(e.ff.sim.size);
				memcpy(lvl1, e.ff.sim.data, e.ff.sim.size);
				m = env_mark(&e);
				env_mount(&e, 0);
				long ops2 = env_writes_since(&e, m);
				env_unmount(&e);
				for (long k2 = 0; k2 <= ops2; k2++) {
					ff_load(&e.ff, lvl1);
					if (k2 < ops2)
						ff_arm(&e.ff, FF_CUT, k2, 1);
					env_mount(&e, 0);
					e.ram->mounted = 0;
					ff_power_on(&e.ff);
					if (env_fw(&e, &clean, why, sizeof(why)))
						bb_fail(__FILE__, __LINE__, "%s, then at op %ld: the firmware would not boot: %s", ctx, k2, why);
					int rc = env_mount(&e, 0);
					CHECK(rc == 0, "%s, then at op %ld: mount: %s", ctx, k2, bb_err(rc));
					view_clear(&v);
					view_from_driver(&e.ram->vol, &v);
					if (view_diff(&want, &v, why, sizeof(why)))
						bb_fail(__FILE__, __LINE__, "%s, then at op %ld: the repair ends elsewhere: %s", ctx, k2, why);
					if (env_image_problem(&e, why, sizeof(why), NULL))
						bb_fail(__FILE__, __LINE__, "%s, then at op %ld: %s", ctx, k2, why);
					env_unmount(&e);
				}
				free(lvl1);
			}
			view_free(&want);
			view_free(&v);
		}
		free_images(&im);
		env_free(&e);
	}
}
