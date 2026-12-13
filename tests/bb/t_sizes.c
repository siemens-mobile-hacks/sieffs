/* SPDX-License-Identifier: MIT */
/*
 * T7: file sizes across the boundaries that matter (inline/head splits, pieces) on each layout
 * and piece size: create, grow and shrink between every pair of sizes three ways, overwrites at
 * boundaries, reads across them; power cuts in the grows and shrinks around piece boundaries.
 */
#include <stdlib.h>
#include <string.h>
#include "tests.h"

static int sizes_for(uint32_t c, uint32_t *s) {
	const uint32_t base[] = {0, 1, 15, 16, 17, 31, 32, 33, 511, 512, 513, 1023, 1024, 1025, 1535, 1536, 1537, 2047, 2048, 2049,
	                         c - 1, c, c + 1, 2 * c - 1, 2 * c, 2 * c + 1, 3 * c + 17};
	int n = 0;
	for (unsigned i = 0; i < sizeof(base) / sizeof(base[0]); i++) {
		int dup = 0;
		for (int k = 0; k < n; k++)
			dup |= s[k] == base[i];
		if (!dup)
			s[n++] = base[i];
	}
	return n;
}

typedef struct sz {
	env_t e;
	char ctx[160];
	uint8_t old[13000], neu[13000], want[13000], got[13000];
} sz_t;

static sieffs_file_t *F(sz_t *t) {
	return &t->e.ram->files[0];
}

static int content_is(sz_t *t, const uint8_t *want, uint32_t size) {
	sieffs_file_t *f = &t->e.ram->files[1];
	if (sieffs_open(&t->e.ram->vol, "/f", SIEFFS_O_RDONLY, NULL, f))
		return 0;
	int n = sieffs_read(f, t->got, sizeof(t->got));
	sieffs_close(f);
	return n == (int)size && !memcmp(t->got, want, size);
}

/* S -> T by method m: 0 truncate, 1 write past the end (or truncate down), 2 O_TRUNC rewrite.
 * Fills t->want with what the file must hold. */
static int resize(sz_t *t, uint32_t s, uint32_t tt, int m) {
	sieffs_volume_t *v = &t->e.ram->vol;
	int rc = 0;
	memcpy(t->want, t->old, s < tt ? s : tt);
	if (tt > s)
		memset(t->want + s, 0, tt - s);
	if (m == 2) {
		memcpy(t->want, t->neu, tt);
		return env_put(&t->e, "/f", t->neu, tt);
	}
	if ((rc = sieffs_open(v, "/f", SIEFFS_O_RDWR, t->e.ram->pieces[0], F(t))))
		return rc;
	if (m == 0 || tt <= s) {
		rc = sieffs_truncate(F(t), tt);
	} else {
		sieffs_seek(F(t), (int32_t)tt - 1, SIEFFS_SEEK_SET);
		rc = sieffs_write(F(t), t->neu, 1) == 1 ? 0 : -100;
		t->want[tt - 1] = t->neu[0];
	}
	int c = sieffs_close(F(t));
	return rc ? rc : c;
}

static void check_image(sz_t *t) {
	char why[300];
	if (env_image_problem(&t->e, why, sizeof(why), NULL))
		bb_fail(__FILE__, __LINE__, "%s: %s", t->ctx, why);
	env_rules_ok(&t->e, t->ctx);
}

/* Cuts at every flash op of S -> T: the file shows S or T (piece by piece, zeros where a cut
 * leaves them), the image is clean after the mount, the firmware boots. */
static void cut_sweep(sz_t *t, uint32_t s, uint32_t tt, int m) {
	char why[300];
	env_put(&t->e, "/f", t->old, s);
	env_snap(&t->e, 0);
	long o0 = t->e.ff.ops;
	resize(t, s, tt, m);
	long ops = t->e.ff.ops - o0;
	for (long k = 0; k < ops; k++) {
		env_restore(&t->e, 0);
		ff_arm(&t->e.ff, FF_CUT, k, 1);
		resize(t, s, tt, m);
		ff_power_on(&t->e.ff);
		t->e.ram->mounted = 0;
		int clean;
		if (env_fw(&t->e, &clean, why, sizeof(why)))
			bb_fail(__FILE__, __LINE__, "%s, cut at op %ld: the firmware would not boot: %s", t->ctx, k, why);
		if (env_mount(&t->e, 0)) {
			bb_fail(__FILE__, __LINE__, "%s, cut at op %ld: mount", t->ctx, k);
			continue;
		}
		sieffs_file_t *f = &t->e.ram->files[1];
		int n = -1;
		if (!sieffs_open(&t->e.ram->vol, "/f", SIEFFS_O_RDONLY, NULL, f)) {
			n = sieffs_read(f, t->got, sizeof(t->got));
			sieffs_close(f);
		}
		/* An O_TRUNC rewrite cut leaves the old file, an empty one, or the new one (sieffs.h). */
		int ok = n == (int)s || n == (int)tt || (m == 2 && n == 0);
		for (int i = 0; ok && i < n; i++)
			ok = t->got[i] == 0 || (i < (int)s && t->got[i] == t->old[i]) || (i < (int)tt && t->got[i] == t->want[i]);
		CHECK(ok, "%s, cut at op %ld: the file reads %d bytes, neither before nor after", t->ctx, k, n);
		t->e.fsck_cut = 1;
		check_image(t);
		t->e.fsck_cut = 0;
		env_unmount(&t->e);
	}
	env_restore(&t->e, 0);
}

void t7_sizes(void) {
	static sz_t t;
	tag_fill(t.old, sizeof(t.old), 701, 1, 0);
	tag_fill(t.neu, sizeof(t.neu), 702, 1, 0);
	for (int layout = 0; layout < 2; layout++) {
		for (uint32_t chunk = 256; chunk <= 4096; chunk *= 2) {
			env_cfg_t c = env_default((sieffs_layout_t)layout);
			uint32_t s[40];
			int ns = sizes_for(chunk, s);
			c.chunk_size = chunk;
			c.nblocks = 8;
			env_init(&t.e, &c);
			CHECK(!env_format_fresh(&t.e), "T7 format");
			long fails0 = bb_test_fails;
			for (int i = 0; i < ns; i++) {
				for (int j = 0; j < ns; j++) {
					int m = (i + j) % 3;
					snprintf(t.ctx, sizeof(t.ctx), "T7 %s chunk %u: %u -> %u by %s", bb_layout_name(layout), chunk, s[i], s[j],
					         m == 0 ? "truncate" : m == 1 ? "a write past the end" : "an O_TRUNC rewrite");
					bb_mute = bb_test_fails - fails0 > 10;
					CHECK(!env_put(&t.e, "/f", t.old, s[i]), "%s: create", t.ctx);
					CHECK(content_is(&t, t.old, s[i]), "%s: the created file reads otherwise", t.ctx);
					int rc = resize(&t, s[i], s[j], m);
					CHECK(!rc, "%s: %s", t.ctx, bb_err(rc));
					CHECK(content_is(&t, t.want, s[j]), "%s: the file reads otherwise", t.ctx);
					if ((i * ns + j) % 7 == 0)
						check_image(&t);
					bb_mute = 0;
				}
				/* Overwrites of one byte at the ends and the piece boundaries, an append, reads across. */
				snprintf(t.ctx, sizeof(t.ctx), "T7 %s chunk %u: overwrites in a file of %u", bb_layout_name(layout), chunk, s[i]);
				env_put(&t.e, "/f", t.old, s[i]);
				memcpy(t.want, t.old, s[i]);
				CHECK(!sieffs_open(&t.e.ram->vol, "/f", SIEFFS_O_RDWR, t.e.ram->pieces[0], F(&t)), "%s: open", t.ctx);
				for (uint32_t b = 0; b <= s[i] + chunk; b += chunk) {
					for (int d = -1; d <= 1; d++) {
						int64_t at = (int64_t)b + d;
						if (at < 0 || at >= (int64_t)s[i])
							continue;
						sieffs_seek(F(&t), (int32_t)at, SIEFFS_SEEK_SET);
						sieffs_write(F(&t), "\x5c", 1);
						t.want[at] = 0x5c;
					}
				}
				if (s[i]) {
					sieffs_seek(F(&t), (int32_t)s[i] - 1, SIEFFS_SEEK_SET);
					sieffs_write(F(&t), "\x6d", 1);
					t.want[s[i] - 1] = 0x6d;
				}
				sieffs_seek(F(&t), 0, SIEFFS_SEEK_END);
				sieffs_write(F(&t), "\x7e", 1);
				t.want[s[i]] = 0x7e;
				for (uint32_t b = chunk; b < s[i]; b += chunk) {
					uint8_t buf[64];
					sieffs_seek(F(&t), (int32_t)b - 5, SIEFFS_SEEK_SET);
					int n = sieffs_read(F(&t), buf, 10), exp = (int)(s[i] + 1 - (b - 5)) < 10 ? (int)(s[i] + 1 - (b - 5)) : 10;
					CHECK(n == exp && !memcmp(buf, t.want + b - 5, (size_t)exp), "%s: a read across %u", t.ctx, b);
				}
				CHECK(!sieffs_close(F(&t)), "%s: close", t.ctx);
				CHECK(content_is(&t, t.want, s[i] + 1), "%s: the file reads otherwise", t.ctx);
				check_image(&t);
			}
			if (bb_test_fails - fails0 > 10)
				fprintf(stderr, "  (T7 %s chunk %u: %ld failures)\n", bb_layout_name(layout), chunk, bb_test_fails - fails0);
			/* Cuts in grows and shrinks around the piece boundaries. */
			const uint32_t cs[] = {1, chunk - 1, chunk + 1, 2 * chunk + 1, 3 * chunk + 17};
			for (int i = 0; i < 5; i++)
				for (int j = 0; j < 5; j++)
					if (i != j) {
						int m = (i + j) % 3;
						snprintf(t.ctx, sizeof(t.ctx), "T7 %s chunk %u: %u -> %u by %s", bb_layout_name(layout), chunk, cs[i], cs[j],
						         m == 0 ? "truncate" : m == 1 ? "a write past the end" : "an O_TRUNC rewrite");
						cut_sweep(&t, cs[i], cs[j], m);
					}
			env_remount_check(&t.e, "T7");
			env_unmount(&t.e);
			t5_hook(&t.e, "T7");
			env_free(&t.e);
		}
	}
}

/* The same T7 size pairs on each stock volume. Keep exhaustive fault
 * snapshots on the small T7 fixture rather than copying 60 MiB per cut. */
void t7_phone(const env_cfg_t *c, const char *ctx) {
	static sz_t t;
	uint32_t s[40];
	int ns = sizes_for(c->chunk_size, s);
	tag_fill(t.old, sizeof(t.old), 701, 1, 0);
	tag_fill(t.neu, sizeof(t.neu), 702, 1, 0);
	env_init(&t.e, c);
	int rc = env_format_fresh(&t.e);
	CHECK(!rc, "%s: T7 format: %s", ctx, bb_err(rc));
	if (rc)
		goto out;
	for (int i = 0; i < ns; i++) {
		for (int j = 0; j < ns; j++) {
			int method = (i + j) % 3;
			rc = env_put(&t.e, "/f", t.old, s[i]);
			CHECK(!rc && content_is(&t, t.old, s[i]), "%s: T7 create %u: %s", ctx, s[i], bb_err(rc));
			if (rc)
				goto out;
			rc = resize(&t, s[i], s[j], method);
			CHECK(!rc && content_is(&t, t.want, s[j]), "%s: T7 %u -> %u by %d: %s",
			      ctx, s[i], s[j], method, bb_err(rc));
			if (rc)
				goto out;
		}
	}
	if (c->layout != SIEFFS_LAYOUT_SGOLD)
		env_check_image(&t.e, ctx, NULL);
	env_remount_check(&t.e, ctx);
out:
	env_rules_ok(&t.e, ctx);
	env_unmount(&t.e);
	env_free(&t.e);
}
