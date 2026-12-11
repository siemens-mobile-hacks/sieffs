/* SPDX-License-Identifier: MIT */
/*
 * T9: a nearly full volume. Every action runs at every fill level near the end of the space, so
 * that its NOSPC comes at each of its writes in turn. What a refused call leaves is not decided:
 * only invariants are held (a documented code, the other files as they were, the touched file
 * made of its old bytes, the new ones and zeros, a clean image that mounts the same).
 */
#include <stdlib.h>
#include <string.h>
#include "tests.h"

#define T9_BIG "/big"
#define T9_N "/n"

typedef struct t9_ctx {
	env_t *e;
	const char *ctx;
	uint8_t data[12000];
	int nospc;
	char log[200];
	env_t *sh;
} t9_t;

/* The size a mount of the image a cut now would leave shows for path: -1 when it is not there. */
static long cut_size(t9_t *t, const char *path) {
	sieffs_stat_t st;
	long size = -2;
	ff_load(&t->sh->ff, t->e->ff.sim.data);
	if (env_mount(t->sh, 1) == 0) {
		size = sieffs_stat(&t->sh->ram->vol, path, &st) ? -1 : (long)st.size;
		env_unmount(t->sh);
	}
	return size;
}

static sieffs_file_t *fh(t9_t *t, int i) {
	return &t->e->ram->files[i];
}

static int ok_or_nospc(t9_t *t, int rc, int want, const char *what) {
	size_t l = strlen(t->log);
	snprintf(t->log + l, sizeof(t->log) - l, "%s%s %s", l ? ", " : "", what, rc < 0 ? bb_err(rc) : "ok");
	if (rc == SIEFFS_ERR_NOSPC) {
		t->nospc = 1;
		return 1;
	}
	if (rc != want) {
		bb_fail(__FILE__, __LINE__, "%s: %s returned %s (%d), expected %d or NOSPC", t->ctx, what, bb_err(rc), rc, want);
		return 1;
	}
	return 0;
}

static int open_h(t9_t *t, int i, const char *p, int flags) {
	return sieffs_open(&t->e->ram->vol, p, flags, t->e->ram->pieces[i], fh(t, i));
}

/* The actions: each leaves its handles closed. */
static void a_truncate_empty(t9_t *t) {
	if (open_h(t, 0, T9_N, SIEFFS_O_RDWR))
		return;
	if (!ok_or_nospc(t, sieffs_truncate(fh(t, 0), 4095), 0, "truncate"))
		ok_or_nospc(t, sieffs_write(fh(t, 0), t->data, 1), 1, "write");
	ok_or_nospc(t, sieffs_close(fh(t, 0)), 0, "close");
}

static void a_new_file(t9_t *t) {
	int rc = open_h(t, 0, "/m", SIEFFS_O_WRONLY | SIEFFS_O_CREAT);
	if (ok_or_nospc(t, rc, 0, "open"))
		return;
	ok_or_nospc(t, sieffs_write(fh(t, 0), t->data, 3000), 3000, "write");
	ok_or_nospc(t, sieffs_close(fh(t, 0)), 0, "close");
}

static void a_grow_flush(t9_t *t) {
	if (open_h(t, 0, T9_N, SIEFFS_O_WRONLY))
		return;
	if (!ok_or_nospc(t, sieffs_write(fh(t, 0), t->data, 5000), 5000, "write") && !ok_or_nospc(t, sieffs_flush(fh(t, 0)), 0, "flush"))
		ok_or_nospc(t, sieffs_write(fh(t, 0), t->data + 5000, 5000), 5000, "write");
	ok_or_nospc(t, sieffs_close(fh(t, 0)), 0, "close");
}

static void a_rewrite_middle(t9_t *t) {
	if (open_h(t, 0, T9_BIG, SIEFFS_O_RDWR))
		return;
	sieffs_seek(fh(t, 0), 100, SIEFFS_SEEK_SET);
	ok_or_nospc(t, sieffs_write(fh(t, 0), t->data, 2500), 2500, "write");
	ok_or_nospc(t, sieffs_close(fh(t, 0)), 0, "close");
}

/* The header on the flash is the file's as it was opened until a flush (sieffs.h): so after a
 * refused write too. */
static void sparse(t9_t *t, long opened) {
	if (open_h(t, 0, T9_N, SIEFFS_O_RDWR))
		return;
	ok_or_nospc(t, sieffs_write(fh(t, 0), t->data, 1), 1, "write");
	sieffs_seek(fh(t, 0), 1591, SIEFFS_SEEK_SET);
	ok_or_nospc(t, sieffs_write(fh(t, 0), t->data + 1591, 5462), 5462, "write");
	long size = cut_size(t, T9_N);
	CHECK(size == opened, "%s: before its flush the file's header says %ld bytes, not the %ld it was opened with (calls: %s)", t->ctx, size, opened,
	      t->log);
	ok_or_nospc(t, sieffs_close(fh(t, 0)), 0, "close");
}

static void a_sparse(t9_t *t) {
	sparse(t, 700);
}

static void a_sparse_empty(t9_t *t) {
	sparse(t, 0);
}

static void a_mkdir(t9_t *t) {
	ok_or_nospc(t, sieffs_mkdir(&t->e->ram->vol, "/dd"), 0, "mkdir");
}

static void a_rename(t9_t *t) {
	ok_or_nospc(t, sieffs_rename(&t->e->ram->vol, T9_N, "/renamed-n"), 0, "rename");
}

static void a_unlink(t9_t *t) {
	ok_or_nospc(t, sieffs_unlink(&t->e->ram->vol, T9_N), 0, "unlink");
}

static void a_two_writers(t9_t *t) {
	if (open_h(t, 0, T9_N, SIEFFS_O_WRONLY))
		return;
	int rc = open_h(t, 1, "/m", SIEFFS_O_WRONLY | SIEFFS_O_CREAT);
	if (ok_or_nospc(t, rc, 0, "open")) {
		ok_or_nospc(t, sieffs_close(fh(t, 0)), 0, "close");
		return;
	}
	ok_or_nospc(t, sieffs_write(fh(t, 0), t->data, 2100), 2100, "write");
	ok_or_nospc(t, sieffs_write(fh(t, 1), t->data + 1, 2100), 2100, "write");
	ok_or_nospc(t, sieffs_close(fh(t, 1)), 0, "close");
	ok_or_nospc(t, sieffs_close(fh(t, 0)), 0, "close");
}

static const struct {
	const char *name;
	void (*fn)(t9_t *);
	const char *touches[2];
} actions[] = {
	{"truncate an empty file", a_truncate_empty, {T9_N}},
	{"a new file", a_new_file, {"/m"}},
	{"grow with a flush", a_grow_flush, {T9_N}},
	{"rewrite in the middle", a_rewrite_middle, {T9_BIG}},
	{"a write past a pending byte", a_sparse, {T9_N}},
	{"a write past a pending byte in an empty file", a_sparse_empty, {T9_N}},
	{"mkdir", a_mkdir, {"/dd"}},
	{"rename", a_rename, {T9_N, "/renamed-n"}},
	{"unlink", a_unlink, {T9_N}},
	{"two writers", a_two_writers, {T9_N, "/m"}},
};

static int touched(int a, const char *p) {
	for (int i = 0; i < 2; i++)
		if (actions[a].touches[i] && !strcmp(actions[a].touches[i], p))
			return 1;
	return 0;
}

/* Every byte of a touched file is one it had, one the action writes (t->data at some offset), or 0. */
static int bytes_ok(const t9_t *t, const vnode_t *was, const vnode_t *now) {
	for (uint32_t i = 0; i < now->size; i++) {
		uint8_t b = now->data[i];
		if (b == 0 || (was && i < was->size && was->data[i] == b))
			continue;
		/* Where the actions write: t->data (or t->data + 1) from file offset 0, 100 or 4095. */
		static const uint32_t bases[] = {0, 100, 4095};
		int found = 0;
		for (uint32_t k = 0; k < 2 && !found; k++)
			for (int j = 0; j < 3 && !found; j++)
				if (i >= bases[j] && i - bases[j] + k < sizeof(t->data) && t->data[i - bases[j] + k] == b)
					found = 1;
		if (!found)
			return (int)i + 1;
	}
	return 0;
}

static void check_after(t9_t *t, int a, const view_t *before) {
	view_t now, fv;
	char why[400];
	env_t *e = t->e;
	view_init(&now);
	view_init(&fv);
	view_from_driver(&e->ram->vol, &now);
	CHECK(!now.err, "%s: walk: %s", t->ctx, now.why);
	for (int i = 0; i < before->count; i++) {
		const vnode_t *b = &before->n[i];
		const vnode_t *n = view_find(&now, b->path);
		if (touched(a, b->path))
			continue;
		CHECK(n && n->size == b->size && (!b->size || !memcmp(n->data, b->data, b->size)), "%s: %s changed though the action does not touch it",
		      t->ctx, b->path);
	}
	for (int i = 0; i < now.count; i++) {
		const vnode_t *n = &now.n[i];
		const vnode_t *b = view_find(before, n->path);
		if (!b && !strcmp(n->path, "/renamed-n"))
			b = view_find(before, T9_N);
		if (!touched(a, n->path)) {
			CHECK(b != NULL, "%s: %s appeared", t->ctx, n->path);
			continue;
		}
		int bad = n->is_dir ? 0 : bytes_ok(t, b, n);
		CHECK(!bad, "%s: %s byte %d is neither old, new nor zero", t->ctx, n->path, bad - 1);
	}
	/* A refused close may leave pieces nothing leads to until the next mount. */
	e->fsck_orphans_ok = t->nospc;
	if (env_image_problem(e, why, sizeof(why), &fv))
		bb_fail(__FILE__, __LINE__, "%s: image: %s (calls: %s)", t->ctx, why, t->log);
	else if (view_diff(&now, &fv, why, sizeof(why)))
		bb_fail(__FILE__, __LINE__, "%s: driver and image differ: %s", t->ctx, why);
	env_rules_ok(e, t->ctx);
	int rc = env_unmount(e);
	CHECK(!rc, "%s: unmount: %s", t->ctx, bb_err(rc));
	rc = env_mount(e, 0);
	CHECK(!rc, "%s: mount: %s", t->ctx, bb_err(rc));
	CHECK(t->nospc || (!e->ram->vol.mended && !e->ram->vol.repairs), "%s: the mount after a call that was not refused mended %u, repaired %u",
	      t->ctx, e->ram->vol.mended, e->ram->vol.repairs);
	e->fsck_orphans_ok = 0;
	if (env_image_problem(e, why, sizeof(why), NULL))
		bb_fail(__FILE__, __LINE__, "%s: image after the mount: %s", t->ctx, why);
	view_t again;
	view_init(&again);
	view_from_driver(&e->ram->vol, &again);
	if (view_diff(&now, &again, why, sizeof(why)))
		bb_fail(__FILE__, __LINE__, "%s: the mount changed the view: %s", t->ctx, why);
	env_remount_check(e, t->ctx);
	view_free(&again);
	view_free(&now);
	view_free(&fv);
}

/* The largest /big a volume with an empty /n takes. */
static uint32_t fill_max(env_t *e, const uint8_t *big) {
	uint32_t lo = 0, hi = 1u << 20;
	env_snap(e, 1);
	while (lo + 1 < hi) {
		uint32_t mid = (lo + hi) / 2;
		env_restore(e, 1);
		if (env_put(e, T9_BIG, big, mid) == 0)
			lo = mid;
		else
			hi = mid;
	}
	env_restore(e, 1);
	return lo;
}

void t9_full(void) {
	static uint8_t big[1u << 20];
	static t9_t t;
	tag_fill(big, sizeof(big), 90, 1, 0);
	tag_fill(t.data, sizeof(t.data), 91, 1, 0);
	for (int layout = 0; layout < 2; layout++) {
		for (uint32_t chunk = 512; chunk <= 4096; chunk *= 2) {
			env_cfg_t c = env_default((sieffs_layout_t)layout);
			env_t e;
			char ctx[200];
			c.chunk_size = chunk;
			c.nblocks = 4;
			env_t sh;
			env_init(&e, &c);
			env_init(&sh, &c);
			t.e = &e;
			t.sh = &sh;
			if (env_format_fresh(&e) || env_put(&e, T9_N, NULL, 0)) {
				bb_fail(__FILE__, __LINE__, "%s chunk %u: setup", bb_layout_name(layout), chunk);
				env_free(&e);
				continue;
			}
			uint32_t max = fill_max(&e, big);
			uint32_t step = bb_env_int("BB_T9_STEP", 0) ? (uint32_t)bb_env_int("BB_T9_STEP", 0) : chunk / 4 / bb_scale();
			uint32_t span = 4 * chunk + 4096;
			for (size_t a = 0; a < sizeof(actions) / sizeof(actions[0]); a++) {
				long fails0 = bb_test_fails, levels = 0, bad_levels = 0;
				for (uint32_t back = 0; back <= span && back <= max; back += step ? step : 1) {
					uint32_t fill = max - back;
					view_t before;
					env_restore(&e, 1);
					snprintf(ctx, sizeof(ctx), "T9 %s chunk %u: %s with /big of %u bytes (%u short of full)", bb_layout_name(layout), chunk,
					         actions[a].name, fill, back);
					t.ctx = ctx;
					t.nospc = 0;
					t.log[0] = 0;
					if (env_put(&e, T9_N, t.data + 7, 700)) {
						bb_fail(__FILE__, __LINE__, "%s: put /n", ctx);
						break;
					}
					if ((actions[a].fn == a_truncate_empty || actions[a].fn == a_sparse_empty) && env_put(&e, T9_N, NULL, 0))
						bb_fail(__FILE__, __LINE__, "%s: empty /n", ctx);
					int rc = env_put(&e, T9_BIG, big, fill);
					if (rc) {
						/* /n's 700 bytes took what /big needed: the action runs on the fuller volume. */
						if (rc != SIEFFS_ERR_NOSPC)
							bb_fail(__FILE__, __LINE__, "%s: put /big: %s", ctx, bb_err(rc));
						continue;
					}
					long f0 = bb_test_fails;
					/* Past an action's first failing fill level, the others are counted, not printed. */
					bb_mute = bb_test_fails != fails0;
					view_init(&before);
					view_from_driver(&e.ram->vol, &before);
					actions[a].fn(&t);
					check_after(&t, (int)a, &before);
					view_free(&before);
					bb_mute = 0;
					levels++;
					bad_levels += bb_test_fails != f0;
				}
				if (bad_levels > 1)
					fprintf(stderr, "  (T9 %s chunk %u: %s: %ld of %ld fill levels failed)\n", bb_layout_name(layout), chunk, actions[a].name,
					        bad_levels, levels);
			}
			env_unmount(&e);
			env_free(&e);
			env_free(&sh);
		}
	}
}
