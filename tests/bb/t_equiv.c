/* SPDX-License-Identifier: MIT */
/*
 * T6: one content reached by different sequences of calls. Splits of one write give the same
 * image (W3) on a fresh volume with a fixed clock; the other pairs give the same visible state;
 * cycles bring the number of valid records back; one op list on both layouts and two piece
 * sizes gives the same visible state and the same results.
 */
#include <stdlib.h>
#include <string.h>
#include "tests.h"

#define T6_CLOCK 0x5A5A1234u
#define T6_SIZE 5000

typedef struct eq {
	env_t e;
	uint8_t data[T6_SIZE], got[T6_SIZE + 16];
	char ctx[120];
} eq_t;

static void fresh(eq_t *q, int layout, uint32_t chunk) {
	env_cfg_t c = env_default((sieffs_layout_t)layout);
	c.chunk_size = chunk;
	c.nblocks = 6;
	env_init(&q->e, &c);
	env_format_fresh(&q->e);
	sieffs_set_clock(&q->e.ram->vol, T6_CLOCK);
}

static uint8_t *image_after(eq_t *q, int layout, uint32_t chunk, int split, int flush_each, int use_null) {
	fresh(q, layout, chunk);
	sieffs_file_t *f = &q->e.ram->files[0];
	rng_t r;
	rng_seed(&r, 601);
	sieffs_open(&q->e.ram->vol, "/f", SIEFFS_O_WRONLY | SIEFFS_O_CREAT, q->e.ram->pieces[0], f);
	uint32_t at = 0;
	while (at < T6_SIZE) {
		uint32_t n = split == 0 ? T6_SIZE : split == 1 ? (at == 0 ? chunk - 1 : 1) : split == 2 ? 1 : rng_range(&r, 1, 900);
		if (split == 1 && at >= chunk)
			n = T6_SIZE - at;
		if (n > T6_SIZE - at)
			n = T6_SIZE - at;
		sieffs_write(f, use_null ? NULL : q->data + at, n);
		if (flush_each)
			sieffs_flush(f);
		at += n;
	}
	sieffs_close(f);
	env_unmount(&q->e);
	uint8_t *img = malloc(q->e.ff.sim.size);
	memcpy(img, q->e.ff.sim.data, q->e.ff.sim.size);
	env_free(&q->e);
	return img;
}

static int read_file(eq_t *q, const char *p) {
	sieffs_file_t *f = &q->e.ram->files[1];
	if (sieffs_open(&q->e.ram->vol, p, SIEFFS_O_RDONLY, NULL, f))
		return -1;
	int n = sieffs_read(f, q->got, sizeof(q->got));
	sieffs_close(f);
	return n;
}

static void splits(eq_t *q, int layout, uint32_t chunk) {
	static const char *const how[] = {"one write", "chunk - 1 then 1-byte writes", "1-byte writes", "random splits"};
	const char *L = bb_layout_name(layout);
	uint32_t size = 0;
	uint8_t *ref = image_after(q, layout, chunk, 0, 0, 0);
	size = q->e.ff.sim.size;
	for (int s = 1; s < 4; s++) {
		uint8_t *img = image_after(q, layout, chunk, s, 0, 0);
		uint32_t d = 0;
		while (d < size && img[d] == ref[d])
			d++;
		CHECK(d == size, "T6 %s chunk %u: %s give another image than one write (first difference at 0x%x)", L, chunk, how[s], d);
		free(img);
	}
	/* A flush after every write: the same file, more records. */
	free(image_after(q, layout, chunk, 3, 1, 0));
	fresh(q, layout, chunk);
	sieffs_file_t *f = &q->e.ram->files[0];
	sieffs_open(&q->e.ram->vol, "/f", SIEFFS_O_WRONLY | SIEFFS_O_CREAT, q->e.ram->pieces[0], f);
	for (uint32_t at = 0; at < T6_SIZE; at += 700) {
		sieffs_write(f, q->data + at, T6_SIZE - at < 700 ? T6_SIZE - at : 700);
		sieffs_flush(f);
	}
	sieffs_close(f);
	int n = read_file(q, "/f");
	CHECK(n == T6_SIZE && !memcmp(q->got, q->data, T6_SIZE), "T6 %s chunk %u: writes with a flush after each read otherwise", L, chunk);
	env_unmount(&q->e);
	env_free(&q->e);
	/* write(NULL, n) and write(zeros, n) of a new file. */
	uint8_t *a = image_after(q, layout, chunk, 3, 0, 1);
	memset(q->data, 0, sizeof(q->data));
	uint8_t *b = image_after(q, layout, chunk, 3, 0, 0);
	tag_fill(q->data, sizeof(q->data), 600, 1, 0);
	CHECK(!memcmp(a, b, size), "T6 %s chunk %u: write(NULL, n) gives another image than write(zeros, n)", L, chunk);
	free(a);
	free(b);
	free(ref);
}

/* Pairs of sequences that must leave the same content. */
static void contents(eq_t *q, int layout, uint32_t chunk) {
	const char *L = bb_layout_name(layout);
	sieffs_volume_t *v;
	sieffs_file_t *f;
	uint8_t want[T6_SIZE + 16];
	fresh(q, layout, chunk);
	v = &q->e.ram->vol;
	f = &q->e.ram->files[0];
	/* Growth: truncate, zeros written, a write past the end. */
	memset(want, 0, sizeof(want));
	memcpy(want, q->data, 100);
	want[3999] = 0;
	for (int m = 0; m < 3; m++) {
		env_put(&q->e, "/g", q->data, 100);
		sieffs_open(v, "/g", SIEFFS_O_RDWR, q->e.ram->pieces[0], f);
		if (m == 0)
			sieffs_truncate(f, 4000);
		else if (m == 1) {
			static const uint8_t z[3900];
			sieffs_seek(f, 100, SIEFFS_SEEK_SET);
			sieffs_write(f, z, sizeof(z));
		} else {
			sieffs_seek(f, 3999, SIEFFS_SEEK_SET);
			sieffs_write(f, "", 1);
		}
		sieffs_close(f);
		int n = read_file(q, "/g");
		CHECK(n == 4000 && !memcmp(q->got, want, 4000), "T6 %s chunk %u: growth to 4000 by %s reads otherwise (%d bytes)", L, chunk,
		      m == 0 ? "truncate" : m == 1 ? "writing zeros" : "a write past the end", n);
	}
	/* An overwrite in the middle and a rewrite of the whole. */
	memcpy(want, q->data, T6_SIZE);
	memset(want + 1500, 0x77, 1200);
	env_put(&q->e, "/m", q->data, T6_SIZE);
	sieffs_open(v, "/m", SIEFFS_O_RDWR, q->e.ram->pieces[0], f);
	sieffs_seek(f, 1500, SIEFFS_SEEK_SET);
	sieffs_write(f, want + 1500, 1200);
	sieffs_close(f);
	env_put(&q->e, "/w", want, T6_SIZE);
	int n1 = read_file(q, "/m");
	uint8_t first[T6_SIZE + 16];
	memcpy(first, q->got, sizeof(first));
	int n2 = read_file(q, "/w");
	CHECK(n1 == n2 && n1 == T6_SIZE && !memcmp(first, q->got, T6_SIZE) && !memcmp(first, want, T6_SIZE),
	      "T6 %s chunk %u: an overwrite in the middle and a rewrite differ", L, chunk);
	/* Replacing the content three ways. */
	for (int m = 0; m < 3; m++) {
		env_put(&q->e, "/r", q->data, T6_SIZE);
		if (m == 0)
			env_put(&q->e, "/r", q->data + 7, 333);
		else if (m == 1) {
			sieffs_unlink(v, "/r");
			env_put(&q->e, "/r", q->data + 7, 333);
		} else {
			sieffs_open(v, "/r", SIEFFS_O_RDWR, q->e.ram->pieces[0], f);
			sieffs_truncate(f, 0);
			sieffs_seek(f, 0, SIEFFS_SEEK_SET);
			sieffs_write(f, q->data + 7, 333);
			sieffs_close(f);
		}
		int n = read_file(q, "/r");
		CHECK(n == 333 && !memcmp(q->got, q->data + 7, 333), "T6 %s chunk %u: a replace by %s reads otherwise", L, chunk,
		      m == 0 ? "O_TRUNC" : m == 1 ? "unlink and create" : "truncate(0)");
	}
	/* write(NULL, n) over a file that has data reads as zeros, as write(zeros, n) does. */
	env_put(&q->e, "/z", q->data, 3000);
	sieffs_open(v, "/z", SIEFFS_O_WRONLY, q->e.ram->pieces[0], f);
	sieffs_write(f, NULL, 3000);
	sieffs_close(f);
	memset(want, 0, 3000);
	int nz = read_file(q, "/z");
	CHECK(nz == 3000 && !memcmp(q->got, want, 3000), "T6 %s chunk %u: write(NULL, 3000) over a file of 3000 bytes does not read as zeros", L, chunk);
	sieffs_unlink(v, "/z");
	/* Cycles: the visible state and the number of valid records come back. */
	view_t before, after;
	char why[200];
	view_init(&before);
	view_init(&after);
	sieffs_mkdir(v, "/cd");
	view_from_driver(v, &before);
	uint32_t recs = v->nrecords;
	for (int i = 0; i < 40; i++) {
		sieffs_rename(v, "/m", "/cd/b");
		sieffs_rename(v, "/cd/b", "/m");
		sieffs_mkdir(v, "/cd/x");
		sieffs_rmdir(v, "/cd/x");
		env_put(&q->e, "/cd/t", q->data, 10);
		sieffs_unlink(v, "/cd/t");
	}
	view_from_driver(v, &after);
	CHECK(!view_diff(&before, &after, why, sizeof(why)), "T6 %s chunk %u: after the cycles: %s", L, chunk, why);
	CHECK(v->nrecords <= recs + 1, "T6 %s chunk %u: valid records %u before the cycles, %u after", L, chunk, recs, v->nrecords);
	view_free(&before);
	view_free(&after);
	env_remount_check(&q->e, q->ctx);
	env_unmount(&q->e);
	env_free(&q->e);
}

/* One op list on (ELKA, 256), (ELKA, 4096), (SGOLD2, 256), (SGOLD2, 4096). */
static void across(eq_t *q, uint64_t seed) {
	static const struct {
		int layout;
		uint32_t chunk;
	} cf[4] = {{0, 256}, {0, 4096}, {1, 256}, {1, 4096}};
	view_t views[4];
	int res[4][200];
	for (int k = 0; k < 4; k++) {
		rng_t r;
		rng_seed(&r, seed);
		fresh(q, cf[k].layout, cf[k].chunk);
		sieffs_volume_t *v = &q->e.ram->vol;
		sieffs_file_t *f = &q->e.ram->files[0];
		for (int i = 0; i < 200; i++) {
			char p[16], p2[16];
			snprintf(p, sizeof(p), "/%c%u", rng_chance(&r, 30) ? 'd' : 'f', rng_below(&r, 6));
			snprintf(p2, sizeof(p2), "/d%u/f%u", rng_below(&r, 6), rng_below(&r, 4));
			uint32_t n = rng_below(&r, 3000), at = rng_below(&r, 3000), kind = rng_below(&r, 7);
			int rc;
			switch (kind) {
			case 0: rc = env_put(&q->e, p, q->data, n); break;
			case 1: rc = env_put(&q->e, p2, q->data + 1, n); break;
			case 2: rc = sieffs_mkdir(v, p); break;
			case 3: rc = sieffs_unlink(v, rng_chance(&r, 50) ? p : p2); break;
			case 4: rc = sieffs_rename(v, p, p2); break;
			case 5: rc = sieffs_rmdir(v, p); break;
			default:
				rc = sieffs_open(v, p, SIEFFS_O_RDWR, q->e.ram->pieces[0], f);
				if (!rc) {
					sieffs_seek(f, (int32_t)at, SIEFFS_SEEK_SET);
					rc = sieffs_write(f, q->data + 2, n) == (int)n ? 0 : -100;
					if (rng_chance(&r, 30))
						sieffs_truncate(f, at / 2);
					int c = sieffs_close(f);
					rc = rc ? rc : c;
				}
				break;
			}
			res[k][i] = rc;
		}
		view_init(&views[k]);
		view_from_driver(v, &views[k]);
		env_unmount(&q->e);
		env_free(&q->e);
	}
	for (int k = 1; k < 4; k++) {
		char why[200];
		int i = 0;
		while (i < 200 && res[k][i] == res[0][i])
			i++;
		CHECK(i == 200, "T6 seed %llu: op %d returns %s on %s chunk %u, %s on ELKA chunk 256", (unsigned long long)seed, i, bb_err(i < 200 ? res[k][i] : 0),
		      bb_layout_name(cf[k].layout), cf[k].chunk, bb_err(i < 200 ? res[0][i] : 0));
		CHECK(!view_diff(&views[0], &views[k], why, sizeof(why)), "T6 seed %llu: %s chunk %u and ELKA chunk 256 differ: %s", (unsigned long long)seed,
		      bb_layout_name(cf[k].layout), cf[k].chunk, why);
	}
	for (int k = 0; k < 4; k++)
		view_free(&views[k]);
}

void t6_metamorphic(void) {
	static eq_t q;
	tag_fill(q.data, sizeof(q.data), 600, 1, 0);
	for (int layout = 0; layout < 2; layout++)
		for (uint32_t chunk = 256; chunk <= 4096; chunk *= 4) {
			snprintf(q.ctx, sizeof(q.ctx), "T6 %s chunk %u", bb_layout_name(layout), chunk);
			splits(&q, layout, chunk);
			contents(&q, layout, chunk);
		}
	uint32_t n = bb_iters(10);
	for (uint32_t i = 0; i < n; i++) {
		across(&q, bb_seed(6000) + i);
		if (bb_seed_fixed())
			break;
	}
}
