/* SPDX-License-Identifier: MIT */
/*
 * T3, deterministic part: each scenario runs with one fault (a refused or partial program or
 * erase, a failed read) at each of its flash operations in turn, no cut of power. Then:
 *   - the live volume and a read-only mount of its image show the same (RAM and flash in step);
 *   - every file shows its state before the scenario or after it; the others are untouched;
 *   - the firmware boots on the image (no W5 stop), then again after one more write;
 *   - a remount repairs to an image fsck and fw_model accept, and shows what the live volume did.
 */
#include <stdlib.h>
#include <string.h>
#include "tests.h"

typedef struct fctx {
	env_t *e;
	uint8_t data[9000];
	char log[160];
	int neg;
	/* The fault-free run's states after each call, recorded when rec is set. */
	int rec, nstates, verbose;
	view_t states[8];
} fctx_t;

static sieffs_file_t *F(fctx_t *t, int i) {
	return &t->e->ram->files[i];
}

static sieffs_volume_t *VOL(fctx_t *t) {
	return &t->e->ram->vol;
}

static void note(fctx_t *t, const char *what, int rc) {
	size_t l = strlen(t->log);
	snprintf(t->log + l, sizeof(t->log) - l, "%s%s %s", l ? ", " : "", what, rc < 0 ? bb_err(rc) : "ok");
	t->neg += rc < 0;
	if (t->rec && t->nstates < 8) {
		view_init(&t->states[t->nstates]);
		view_from_driver(&t->e->ram->vol, &t->states[t->nstates++]);
	}
}

static int op_open(fctx_t *t, int i, const char *p, int flags) {
	int rc = sieffs_open(VOL(t), p, flags, t->e->ram->pieces[i], F(t, i));
	note(t, "open", rc);
	return rc;
}

static void op_close(fctx_t *t, int i) {
	note(t, "close", sieffs_close(F(t, i)));
}

static void s_new_file(fctx_t *t) {
	if (op_open(t, 0, "/n", SIEFFS_O_WRONLY | SIEFFS_O_CREAT))
		return;
	note(t, "write", sieffs_write(F(t, 0), t->data, 3000));
	op_close(t, 0);
}

static void s_rewrite(fctx_t *t) {
	if (op_open(t, 0, "/a", SIEFFS_O_RDWR))
		return;
	sieffs_seek(F(t, 0), 700, SIEFFS_SEEK_SET);
	note(t, "write", sieffs_write(F(t, 0), t->data + 1, 2000));
	op_close(t, 0);
}

static void s_append_flush(fctx_t *t) {
	if (op_open(t, 0, "/a", SIEFFS_O_WRONLY))
		return;
	sieffs_seek(F(t, 0), 0, SIEFFS_SEEK_END);
	/* After a refused call the position is the caller's to decide on: the scenario stops. */
	note(t, "write", sieffs_write(F(t, 0), t->data + 2, 1500));
	if (!t->neg)
		note(t, "flush", sieffs_flush(F(t, 0)));
	if (!t->neg)
		note(t, "write", sieffs_write(F(t, 0), t->data + 3, 100));
	op_close(t, 0);
}

static void s_truncate(fctx_t *t) {
	if (op_open(t, 0, "/a", SIEFFS_O_WRONLY))
		return;
	note(t, "truncate", sieffs_truncate(F(t, 0), 1000));
	op_close(t, 0);
}

static void s_read(fctx_t *t) {
	uint8_t buf[6000];
	if (op_open(t, 0, "/a", SIEFFS_O_RDONLY))
		return;
	note(t, "read", sieffs_read(F(t, 0), buf, sizeof(buf)));
	op_close(t, 0);
}

static void s_create_read(fctx_t *t) {
	uint8_t buf[10];
	if (op_open(t, 0, "/n", SIEFFS_O_RDWR | SIEFFS_O_CREAT))
		return;
	note(t, "write", sieffs_write(F(t, 0), t->data, 20));
	note(t, "read", sieffs_read(F(t, 0), buf, sizeof(buf)));
	op_close(t, 0);
}

static void s_mkdir(fctx_t *t) {
	note(t, "mkdir", sieffs_mkdir(VOL(t), "/d/e"));
}

static void s_rename(fctx_t *t) {
	note(t, "rename", sieffs_rename(VOL(t), "/a", "/d/z"));
}

static void s_unlink(fctx_t *t) {
	note(t, "unlink", sieffs_unlink(VOL(t), "/b"));
}

static void s_rmdir(fctx_t *t) {
	note(t, "rmdir", sieffs_rmdir(VOL(t), "/e"));
}

static void s_gc(fctx_t *t) {
	note(t, "gc", sieffs_gc(VOL(t), 0));
}

static const struct {
	const char *name;
	void (*fn)(fctx_t *);
	const char *touches[2];
} scen[] = {
	{"a new file", s_new_file, {"/n"}},
	{"a rewrite in the middle", s_rewrite, {"/a"}},
	{"an append with a flush", s_append_flush, {"/a"}},
	{"a truncate", s_truncate, {"/a"}},
	{"a read", s_read, {NULL}},
	{"a create then a read", s_create_read, {"/n"}},
	{"mkdir", s_mkdir, {"/d/e"}},
	{"rename", s_rename, {"/a", "/d/z"}},
	{"unlink", s_unlink, {"/b"}},
	{"rmdir", s_rmdir, {"/e"}},
	{"gc", s_gc, {NULL}},
};

static int touched(int s, const char *p) {
	for (int i = 0; i < 2; i++)
		if (scen[s].touches[i] && !strcmp(scen[s].touches[i], p))
			return 1;
	return 0;
}

static int same_node(const vnode_t *a, const vnode_t *b) {
	if (!a || !b)
		return a == b;
	return a->is_dir == b->is_dir && a->size == b->size && (a->is_dir || !a->size || !memcmp(a->data, b->data, a->size));
}

/* A touched path shows one of the states the fault-free run went through, each piece of it
 * from one of them or zeros (what a cut may leave, T2); the other paths are untouched. */
static int path_ok(const fctx_t *t, const char *p, const view_t *before, const vnode_t *x, int refused) {
	const vnode_t *cand[10];
	int nc = 0, absent = 0, size_ok = 0;
	cand[nc] = view_find(before, p);
	nc += cand[nc] != NULL;
	absent |= !view_find(before, p);
	for (int i = 0; i < t->nstates; i++) {
		const vnode_t *v = view_find(&t->states[i], p);
		if (v)
			cand[nc++] = v;
		else
			absent = 1;
	}
	if (!x)
		return absent;
	/* After a refused call the size is not decided: up to the largest the run went through. */
	for (int i = 0; i < nc; i++)
		if (cand[i]->is_dir == x->is_dir && (cand[i]->size == x->size || (refused && x->size <= cand[i]->size)))
			size_ok = 1;
	if (!size_ok)
		return 0;
	if (x->is_dir)
		return 1;
	for (uint32_t o = 0; o < x->size; o++) {
		int ok = x->data[o] == 0;
		for (int i = 0; i < nc && !ok; i++)
			ok = !cand[i]->is_dir && o < cand[i]->size && cand[i]->data[o] == x->data[o];
		if (!ok)
			return 0;
	}
	return 1;
}

/* A rename refused after it wrote the header and before the new entry: the file listed under
 * its new name in its old directory, the state a cut there leaves and the next mount mends
 * (differences.md, "The mount mends what a cut left in an operation"). */
static int renamed_in_place(int s, const view_t *before, const view_t *now, const vnode_t *x) {
	return scen[s].fn == s_rename && !strcmp(x->path, "/z") && !view_find(now, "/a") && same_node(x, view_find(before, "/a"));
}

static int state_ok(const fctx_t *t, int s, const view_t *before, const view_t *now, char *why, size_t n) {
	for (int k = 0; k < 2; k++) {
		const char *p = scen[s].touches[k];
		if (p && !path_ok(t, p, before, view_find(now, p), t->neg > 0)) {
			snprintf(why, n, "%s shows a state the scenario does not go through", p);
			return 0;
		}
	}
	for (int i = 0; i < before->count; i++) {
		const vnode_t *b = &before->n[i];
		if (!touched(s, b->path) && !same_node(view_find(now, b->path), b)) {
			snprintf(why, n, "%s changed, which the scenario does not touch", b->path);
			return 0;
		}
	}
	for (int i = 0; i < now->count; i++)
		if (!touched(s, now->n[i].path) && !view_find(before, now->n[i].path) && !renamed_in_place(s, before, now, &now->n[i])) {
			snprintf(why, n, "%s appeared", now->n[i].path);
			return 0;
		}
	return 1;
}

static void setup(fctx_t *t) {
	env_t *e = t->e;
	uint8_t a[5000], b[1300];
	tag_fill(a, sizeof(a), 301, 1, 0);
	tag_fill(b, sizeof(b), 302, 1, 0);
	CHECK(!env_format_fresh(e), "T3 setup: format");
	CHECK(!sieffs_mkdir(&e->ram->vol, "/d"), "T3 setup: mkdir");
	CHECK(!sieffs_mkdir(&e->ram->vol, "/e"), "T3 setup: mkdir");
	CHECK(!env_put(e, "/a", a, sizeof(a)), "T3 setup: /a");
	CHECK(!env_put(e, "/b", b, sizeof(b)), "T3 setup: /b");
	CHECK(!env_put(e, "/d/c", b, 600), "T3 setup: /d/c");
}

static void trial(fctx_t *t, env_t *sh, int s, ff_kind_t kind, long at, const view_t *before, const char *ctx) {
	env_t *e = t->e;
	view_t live, ro, again;
	char why[400];
	view_init(&live);
	view_init(&ro);
	view_init(&again);
	env_restore(e, 0);
	if (getenv("BB_T3_HASH")) {
		uint64_t h1 = 1469598103934665603ull, h2 = h1;
		const uint8_t *rp = (const uint8_t *)e->ram;
		for (size_t i = 0; i < sizeof(env_ram_t); i++)
			h1 = (h1 ^ rp[i]) * 1099511628211ull;
		for (size_t i = 0; i < e->ff.sim.size; i++)
			h2 = (h2 ^ e->ff.sim.data[i]) * 1099511628211ull;
		fprintf(stderr, "%s: ram %016llx flash %016llx kind %d at %ld seen %ld sticky %d cut %d simcut %ld failed %d\n", ctx, (unsigned long long)h1,
		        (unsigned long long)h2, e->ff.kind, e->ff.at, e->ff.seen, e->ff.sticky, e->ff.cut, e->ff.sim.cut_after, e->ff.sim.failed);
	}
	t->log[0] = 0;
	ff_arm(&e->ff, kind, at, (uint64_t)at * 7919 + (uint64_t)kind);
	scen[s].fn(t);
	ff_disarm(&e->ff);
	e->fsck_incomplete_ok = 1;
	e->fsck_cut = 1;
	CHECK(!e->ff.sim.failed, "%s: flash rules broken: %s", ctx, e->ff.sim.why);
	view_from_driver(VOL(t), &live);
	ff_load(&sh->ff, e->ff.sim.data);
	if (env_mount(sh, 1) == 0) {
		view_from_driver(&sh->ram->vol, &ro);
		env_unmount(sh);
		if (t->verbose) {
			fprintf(stderr, "calls: %s\nlive:\n", t->log);
			view_print(&live, stderr);
			fprintf(stderr, "read-only mount:\n");
			view_print(&ro, stderr);
			ff_print_log(&e->ff, stderr);
		}
		if (view_diff(&live, &ro, why, sizeof(why)))
			bb_fail(__FILE__, __LINE__, "%s: RAM and flash out of step: live vs a read-only mount: %s (calls: %s)", ctx, why, t->log);
	} else {
		bb_fail(__FILE__, __LINE__, "%s: a read-only mount of the image fails", ctx);
	}
	if (!state_ok(t, s, before, &live, why, sizeof(why)))
		bb_fail(__FILE__, __LINE__, "%s: %s (calls: %s)", ctx, why, t->log);
	int clean;
	if (env_fw(e, &clean, why, sizeof(why)))
		bb_fail(__FILE__, __LINE__, "%s: the firmware would not boot on the image: %s (calls: %s)", ctx, why, t->log);
	else {
		uint8_t x[1000];
		tag_fill(x, sizeof(x), 303, 1, 0);
		int rc = env_put(e, "/later", x, sizeof(x));
		/* ROFS: a failure that left two valid records of one id (differences.md). */
		if (rc && rc != SIEFFS_ERR_NOSPC && rc != SIEFFS_ERR_IO && rc != SIEFFS_ERR_ROFS)
			bb_fail(__FILE__, __LINE__, "%s: a later write: %s", ctx, bb_err(rc));
		if (env_fw(e, &clean, why, sizeof(why)))
			bb_fail(__FILE__, __LINE__, "%s: after one more write the firmware would not boot: %s (calls: %s)", ctx, why, t->log);
	}
	view_from_driver(VOL(t), &live);
	env_unmount(e);
	e->fsck_incomplete_ok = 0;
	e->fsck_cut = 0;
	int rc = env_mount(e, 0);
	if (rc) {
		bb_fail(__FILE__, __LINE__, "%s: remount: %s", ctx, bb_err(rc));
	} else {
		if (env_image_problem(e, why, sizeof(why), NULL))
			bb_fail(__FILE__, __LINE__, "%s: after the remount: %s (calls: %s)", ctx, why, t->log);
		view_from_driver(VOL(t), &again);
		vnode_t *z = view_find(&live, "/z");
		if (z && renamed_in_place(s, before, &live, z) && view_find(&again, "/d/z")) {
			snprintf(z->path, sizeof(z->path), "/d/z");
			view_sort(&live);
		}
		if (view_diff(&live, &again, why, sizeof(why)))
			bb_fail(__FILE__, __LINE__, "%s: the remount shows otherwise: %s (calls: %s)", ctx, why, t->log);
		env_rules_ok(e, ctx);
	}
	view_free(&live);
	view_free(&ro);
	view_free(&again);
}

void t3_fixed(void) {
	static const ff_kind_t kinds[] = {FF_PROG_FAIL, FF_PROG_PARTIAL, FF_ERASE_FAIL, FF_ERASE_PARTIAL, FF_READ_FAIL};
	static const char *const kname[] = {"none", "PROG_FAIL", "PROG_PARTIAL", "ERASE_FAIL", "ERASE_PARTIAL", "READ_FAIL"};
	static fctx_t t;
	tag_fill(t.data, sizeof(t.data), 300, 1, 0);
	for (int layout = 0; layout < 2; layout++) {
		for (uint32_t chunk = 512; chunk <= 2048; chunk *= 4) {
			env_cfg_t c = env_default((sieffs_layout_t)layout);
			env_t e, sh;
			c.chunk_size = chunk;
			c.nblocks = 4;
			env_init(&e, &c);
			env_init(&sh, &c);
			t.e = &e;
			setup(&t);
			/* A volume that has been through reclaims, so that a scenario's writes can need one. */
			for (int i = 0; i < 6; i++) {
				uint8_t x[3000];
				tag_fill(x, sizeof(x), 310 + (uint32_t)i, 1, 0);
				env_put(&e, "/fill", x, sizeof(x));
			}
			env_snap(&e, 0);
			for (size_t s = 0; s < sizeof(scen) / sizeof(scen[0]); s++) {
				view_t before;
				view_init(&before);
				env_restore(&e, 0);
				view_from_driver(&e.ram->vol, &before);
				long p0 = e.ff.programs, e0 = e.ff.erases, r0 = e.ff.reads;
				t.log[0] = 0;
				t.neg = 0;
				t.nstates = 0;
				t.rec = 1;
				scen[s].fn(&t);
				t.rec = 0;
				/* the views the recording took read the flash too */
				long np = e.ff.programs - p0, ne = e.ff.erases - e0;
				env_restore(&e, 0);
				r0 = e.ff.reads;
				scen[s].fn(&t);
				long nr = e.ff.reads - r0;
				CHECK(!t.neg, "T3 %s: %s fails without a fault: %s", bb_layout_name(layout), scen[s].name, t.log);
				int one[5];
				const char *os = getenv("BB_T3_ONE");
				if (os && sscanf(os, "%d,%d,%d,%d,%d", &one[0], &one[1], &one[2], &one[3], &one[4]) == 5) {
					if (one[0] == layout && (uint32_t)one[1] == chunk && one[2] == (int)s) {
						t.verbose = one[4] >= 0 && !getenv("BB_T3_TO");
						long from = one[4] >= 0 ? one[4] : 0, to = bb_env_int("BB_T3_TO", one[4] >= 0 ? one[4] : 200);
						for (long at = from; at <= to; at++) {
							char c1[64];
							snprintf(c1, sizeof(c1), "T3 one at %ld", at);
							trial(&t, &sh, (int)s, (ff_kind_t)one[3], at, &before, c1);
						}
						t.verbose = 0;
					}
					view_free(&before);
					for (int i = 0; i < t.nstates; i++)
						view_free(&t.states[i]);
					continue;
				}
				for (size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
					long n = kinds[k] == FF_READ_FAIL ? nr : kinds[k] >= FF_ERASE_FAIL ? ne : np;
					long step = kinds[k] == FF_READ_FAIL && n > 40 ? n / 40 : 1;
					long fails0 = bb_test_fails, bad = 0, tried = 0;
					for (long at = 0; at < n; at += step) {
						char ctx[200];
						long f0 = bb_test_fails;
						snprintf(ctx, sizeof(ctx), "T3 %s chunk %u: %s with %s at its flash op %ld of %ld", bb_layout_name(layout), chunk, scen[s].name,
						         kname[kinds[k]], at, n);
						bb_mute = bb_test_fails != fails0;
						trial(&t, &sh, (int)s, kinds[k], at, &before, ctx);
						bb_mute = 0;
						tried++;
						bad += bb_test_fails != f0;
					}
					if (bad > 1)
						fprintf(stderr, "  (T3 %s chunk %u: %s with %s: %ld of %ld fault points failed)\n", bb_layout_name(layout), chunk, scen[s].name,
						        kname[kinds[k]], bad, tried);
				}
				view_free(&before);
				for (int i = 0; i < t.nstates; i++)
					view_free(&t.states[i]);
			}
			env_unmount(&e);
			env_free(&e);
			env_free(&sh);
		}
	}
}
