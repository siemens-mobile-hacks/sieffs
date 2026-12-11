/* SPDX-License-Identifier: MIT */
/*
 * T16: the name hash the driver writes against node-sie-ffs's (hash.c, through the image
 * checker, which compares every entry's hash with it), for every BMP unit; case-insensitive
 * lookup for every unit the fold changes; names of one hash and different folds side by side.
 */
#include <stdlib.h>
#include <string.h>
#include "tests.h"
#include "hash.h"

static int utf16_path(const char *dir, const uint16_t *u, int n, char *out, size_t cap) {
	char name[600];
	if (utf16_to_utf8(u, n, name, sizeof(name)) < 0)
		return -1;
	snprintf(out, cap, "%s/%s", dir, name);
	return 0;
}

static void batch_check(env_t *e, const char *ctx) {
	char why[300];
	if (env_image_problem(e, why, sizeof(why), NULL))
		bb_fail(__FILE__, __LINE__, "%s: %s", ctx, why);
}

/* Every BMP unit u but the surrogates, in "x" u and u alone: created in batches, the image
 * checked (each entry's hash against hash.c's), then removed. */
static void hashes(int layout) {
	env_cfg_t c = env_default((sieffs_layout_t)layout);
	env_t e;
	char ctx[120], p[700];
	c.nblocks = 8;
	env_init(&e, &c);
	CHECK(!env_format_fresh(&e), "T16 format");
	CHECK(!sieffs_mkdir(&e.ram->vol, "/h"), "T16 mkdir");
	uint32_t step = bb_scale() >= 2 ? 1 : 3;
	char made[31][700];
	int nm = 0, nrefused = 0;
	uint32_t refused[64];
	long fails0 = bb_test_fails;
	for (uint32_t u = 1; u < 0x10000; u += step) {
		if (u >= 0xD800 && u < 0xE000)
			continue;
		for (int form = 0; form < 2; form++) {
			uint16_t name[2] = {'x', (uint16_t)u};
			const uint16_t *nmp = form ? name + 1 : name;
			if (utf16_path("/h", nmp, form ? 1 : 2, p, sizeof(p)))
				continue;
			int rc = env_put(&e, p, NULL, 0);
			/* A name another folds to is there already. */
			if (rc == SIEFFS_ERR_EXIST)
				continue;
			/* Units the driver refuses in a name: listed (the docs name '*' and '?', D2). */
			if (rc == SIEFFS_ERR_INVAL) {
				if (!form && nrefused < 64)
					refused[nrefused++] = u;
				continue;
			}
			if (rc) {
				bb_mute = bb_test_fails - fails0 > 10;
				bb_fail(__FILE__, __LINE__, "T16 %s: create of U+%04X%s: %s", bb_layout_name(layout), u, form ? "" : " after x", bb_err(rc));
				bb_mute = 0;
				continue;
			}
			snprintf(made[nm++], sizeof(made[0]), "%s", p);
			if (nm == 31) {
				snprintf(ctx, sizeof(ctx), "T16 %s: names up to U+%04X", bb_layout_name(layout), u);
				bb_mute = bb_test_fails - fails0 > 10;
				batch_check(&e, ctx);
				bb_mute = 0;
				for (int i = 0; i < nm; i++)
					CHECK(!sieffs_unlink(&e.ram->vol, made[i]), "%s: unlink %s", ctx, made[i]);
				nm = 0;
			}
		}
	}
	if (bb_test_fails - fails0 > 10)
		fprintf(stderr, "  (T16 %s hashes: %ld failures)\n", bb_layout_name(layout), bb_test_fails - fails0);
	char list[64 * 8] = "";
	for (int i = 0; i < nrefused; i++)
		snprintf(list + strlen(list), sizeof(list) - strlen(list), " %04X", refused[i]);
	bb_note("T16 %s: units refused in a name:%s", bb_layout_name(layout), list);
	env_unmount(&e);
	env_free(&e);
}

/* Each unit the fold changes: a file made with it is found by the folded form, and the folded
 * form cannot be made beside it. */
static void folds(int layout) {
	env_cfg_t c = env_default((sieffs_layout_t)layout);
	env_t e;
	char p[700], q[700];
	env_init(&e, &c);
	CHECK(!env_format_fresh(&e), "T16 format");
	CHECK(!sieffs_mkdir(&e.ram->vol, "/f"), "T16 mkdir");
	long fails0 = bb_test_fails;
	int n = 0;
	for (uint32_t u = 1; u < 0x10000; u++) {
		if (u >= 0xD800 && u < 0xE000)
			continue;
		uint16_t f = ffs_fold((uint16_t)u);
		if (f == u || (f >= 0xD800 && f < 0xE000))
			continue;
		uint16_t a[2] = {'y', (uint16_t)u}, b[2] = {'y', f};
		if (utf16_path("/f", a, 2, p, sizeof(p)) || utf16_path("/f", b, 2, q, sizeof(q)))
			continue;
		bb_mute = bb_test_fails - fails0 > 10;
		int rc = env_put(&e, p, NULL, 0);
		CHECK(rc == 0, "T16 %s: create y U+%04X: %s", bb_layout_name(layout), u, bb_err(rc));
		sieffs_stat_t st;
		CHECK(sieffs_stat(&e.ram->vol, q, &st) == 0, "T16 %s: y U+%04X not found as y U+%04X", bb_layout_name(layout), u, f);
		sieffs_file_t *h = &e.ram->files[0];
		rc = sieffs_open(&e.ram->vol, q, SIEFFS_O_WRONLY | SIEFFS_O_CREAT | SIEFFS_O_EXCL, e.ram->pieces[0], h);
		CHECK(rc == SIEFFS_ERR_EXIST, "T16 %s: y U+%04X made beside y U+%04X: %s", bb_layout_name(layout), f, u, bb_err(rc));
		if (rc == 0)
			sieffs_close(h);
		sieffs_unlink(&e.ram->vol, p);
		bb_mute = 0;
		if (++n % 64 == 0)
			batch_check(&e, "T16 folds");
	}
	if (bb_test_fails - fails0 > 10)
		fprintf(stderr, "  (T16 %s folds: %ld failures)\n", bb_layout_name(layout), bb_test_fails - fails0);
	bb_note("T16 %s: %d units the fold changes", bb_layout_name(layout), n);
	env_unmount(&e);
	env_free(&e);
}

/* Names of one hash and different folds in one directory: each call reaches its own file. */
static void collisions(int layout) {
	env_cfg_t c = env_default((sieffs_layout_t)layout);
	env_t e;
	char p[700], q[700];
	static uint32_t seen[65536];
	uint16_t pairs[24][2][3];
	int np = 0;
	memset(seen, 0, sizeof(seen));
	for (uint32_t a = 'a'; a <= 'z' && np < 24; a++)
		for (uint32_t b = 0x30; b < 0x500 && np < 24; b++) {
			uint16_t nm[3] = {'z', (uint16_t)a, (uint16_t)b};
			if (b == '/' || b == '\\' || b == '*' || b == '?' || b == ':' || b == '"' || b == '|' || b == 0x7F)
				continue;
			uint16_t h = ffs_hash(nm, 3);
			if (!seen[h]) {
				seen[h] = a << 16 | b;
				continue;
			}
			uint16_t o[3] = {'z', (uint16_t)(seen[h] >> 16), (uint16_t)(seen[h] & 0xFFFF)};
			if (ffs_same_name(nm, 3, o, 3))
				continue;
			memcpy(pairs[np][0], o, sizeof(o));
			memcpy(pairs[np][1], nm, sizeof(nm));
			np++;
		}
	env_init(&e, &c);
	CHECK(!env_format_fresh(&e), "T16 format");
	CHECK(!sieffs_mkdir(&e.ram->vol, "/c"), "T16 mkdir");
	for (int i = 0; i < np; i++) {
		uint8_t da[8], db[8], got[16];
		memset(da, 0xA0 + i, sizeof(da));
		memset(db, 0x30 + i, sizeof(db));
		if (utf16_path("/c", pairs[i][0], 3, p, sizeof(p)) || utf16_path("/c", pairs[i][1], 3, q, sizeof(q)))
			continue;
		CHECK(!env_put(&e, p, da, 8) && !env_put(&e, q, db, 7), "T16 %s: a pair of hash %04x", bb_layout_name(layout), ffs_hash(pairs[i][0], 3));
		sieffs_stat_t st;
		CHECK(!sieffs_stat(&e.ram->vol, p, &st) && st.size == 8, "T16 %s: stat %s finds another file", bb_layout_name(layout), p);
		CHECK(!sieffs_stat(&e.ram->vol, q, &st) && st.size == 7, "T16 %s: stat %s finds another file", bb_layout_name(layout), q);
		sieffs_file_t *h = &e.ram->files[0];
		if (!sieffs_open(&e.ram->vol, q, SIEFFS_O_RDONLY, NULL, h)) {
			CHECK(sieffs_read(h, got, 16) == 7 && got[0] == db[0], "T16 %s: open %s reads another file", bb_layout_name(layout), q);
			sieffs_close(h);
		}
		char r[700];
		/* One name a pair: two pairs' names may be one by case, and a rename onto a taken name
		 * is refused (D1). */
		snprintf(r, sizeof(r), "%s-renamed%d", p, i);
		CHECK(!sieffs_rename(&e.ram->vol, p, r), "T16 %s: rename %s", bb_layout_name(layout), p);
		CHECK(!sieffs_stat(&e.ram->vol, q, &st) && st.size == 7, "T16 %s: the rename of %s took %s", bb_layout_name(layout), p, q);
		CHECK(!sieffs_unlink(&e.ram->vol, q), "T16 %s: unlink %s", bb_layout_name(layout), q);
		CHECK(!sieffs_stat(&e.ram->vol, r, &st) && st.size == 8, "T16 %s: the unlink of %s took %s", bb_layout_name(layout), q, r);
	}
	bb_note("T16 %s: %d pairs of one hash", bb_layout_name(layout), np);
	batch_check(&e, "T16 collisions");
	env_remount_check(&e, "T16 collisions");
	env_unmount(&e);
	env_free(&e);
}

void t16_hash(void) {
	for (int layout = 0; layout < 2; layout++) {
		hashes(layout);
		folds(layout);
		collisions(layout);
	}
}
