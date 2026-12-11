/* SPDX-License-Identifier: MIT */
/*
 * T22: flash work for N and 4N of a thing (files in a directory, pieces of a file, records),
 * counted in flash calls (reads and programs) per unit. Per-unit cost at 4N over that at N: at
 * most 5 for operations linear per call, at most 1.5 for those that should cost the same per call.
 */
#include <stdlib.h>
#include <string.h>
#include "tests.h"

#define NCOST 13

static const struct {
	const char *what;
	double bound;
} costs[NCOST] = {
	{"create in a directory of N, per create", 5},
	{"stat of the last of N", 5},
	{"readdir of N entries, per entry", 5},
	{"open of each of N files, per open", 5},   /* a lookup among the directory's N entries (D2) */
	{"rename in a directory of N", 5},
	{"unlink of N files, per unlink", 5},
	{"sequential read of N pieces, per piece", 1.5},
	{"seek and read backwards through N pieces, per step", 5},
	{"reads at random offsets in N pieces, per read", 5},
	{"append of a piece to N pieces", 1.5},
	{"truncate of N pieces to 1 byte", 5},
	{"mount of a volume of N files, per file", 5},
	{"gc of N deleted files, per file", 5},
};

static long work(const env_t *e) {
	return e->ff.reads + e->ff.programs;
}

static void measure(int layout, uint32_t n, double *per) {
	env_cfg_t c = env_default((sieffs_layout_t)layout);
	env_t e;
	char p[40];
	sieffs_stat_t st;
	sieffs_dirent_t de;
	c.nblocks = 32;
	c.chunk_size = 512;
	c.index_n = 8192;
	env_init(&e, &c);
	env_format_fresh(&e);
	sieffs_volume_t *v = &e.ram->vol;
	sieffs_mkdir(v, "/d");
	long w = work(&e);
	for (uint32_t i = 0; i < n; i++) {
		snprintf(p, sizeof(p), "/d/f%u", i);
		env_put(&e, p, (const uint8_t *)"x", 1);
	}
	per[0] = (double)(work(&e) - w) / n;
	snprintf(p, sizeof(p), "/d/f%u", n - 1);
	w = work(&e);
	sieffs_stat(v, p, &st);
	per[1] = (double)(work(&e) - w);
	w = work(&e);
	sieffs_dir_t *d = &e.ram->dirs[0];
	if (!sieffs_opendir(v, "/d", d)) {
		while (sieffs_readdir(d, &de) == 1)
			;
		sieffs_closedir(d);
	}
	per[2] = (double)(work(&e) - w) / n;
	w = work(&e);
	for (uint32_t i = 0; i < n; i++) {
		sieffs_file_t *f = &e.ram->files[0];
		snprintf(p, sizeof(p), "/d/f%u", i);
		if (!sieffs_open(v, p, SIEFFS_O_RDONLY, NULL, f))
			sieffs_close(f);
	}
	per[3] = (double)(work(&e) - w) / n;
	w = work(&e);
	sieffs_rename(v, "/d/f0", "/d/g0");
	per[4] = (double)(work(&e) - w);
	sieffs_rename(v, "/d/g0", "/d/f0");
	/* A file of n pieces. */
	uint32_t size = n * 512;
	uint8_t *buf = malloc(size + 512);
	tag_fill(buf, size + 512, 2201, 1, 0);
	env_put(&e, "/big", buf, size);
	sieffs_file_t *f = &e.ram->files[0];
	sieffs_open(v, "/big", SIEFFS_O_RDONLY, NULL, f);
	w = work(&e);
	for (uint32_t i = 0; i < n; i++)
		sieffs_read(f, buf, 512);
	per[6] = (double)(work(&e) - w) / n;
	w = work(&e);
	for (int32_t at = (int32_t)size - 512; at >= 0; at -= 512) {
		sieffs_seek(f, at, SIEFFS_SEEK_SET);
		sieffs_read(f, buf, 512);
	}
	per[7] = (double)(work(&e) - w) / n;
	rng_t r;
	rng_seed(&r, 2202);
	w = work(&e);
	for (uint32_t i = 0; i < n; i++) {
		sieffs_seek(f, (int32_t)rng_below(&r, size), SIEFFS_SEEK_SET);
		sieffs_read(f, buf, 100);
	}
	per[8] = (double)(work(&e) - w) / n;
	sieffs_close(f);
	sieffs_open(v, "/big", SIEFFS_O_WRONLY, e.ram->pieces[0], f);
	sieffs_seek(f, 0, SIEFFS_SEEK_END);
	w = work(&e);
	sieffs_write(f, buf, 512);
	long w1 = work(&e);
	sieffs_write(f, buf, 512);
	long w2 = work(&e);
	sieffs_close(f);
	per[9] = (double)(work(&e) - w);
	if (getenv("BB_T22_SPLIT"))
		bb_note("T22 n=%u append: first write %ld, second write %ld, close %ld", n, w1 - w, w2 - w1, work(&e) - w2);
	sieffs_open(v, "/big", SIEFFS_O_RDWR, e.ram->pieces[0], f);
	w = work(&e);
	sieffs_truncate(f, 1);
	sieffs_close(f);
	per[10] = (double)(work(&e) - w);
	env_unmount(&e);
	w = work(&e);
	env_mount(&e, 0);
	per[11] = (double)(work(&e) - w) / n;
	w = work(&e);
	for (uint32_t i = 0; i < n; i++) {
		snprintf(p, sizeof(p), "/d/f%u", i);
		sieffs_unlink(v, p);
	}
	per[5] = (double)(work(&e) - w) / n;
	w = work(&e);
	sieffs_gc(v, 0);
	per[12] = (double)(work(&e) - w) / n;
	free(buf);
	env_unmount(&e);
	env_free(&e);
}

void t22_cost(void) {
	const uint32_t n = 40;
	for (int layout = 0; layout < 2; layout++) {
		double a[NCOST], b[NCOST];
		measure(layout, n, a);
		measure(layout, 4 * n, b);
		for (int i = 0; i < NCOST; i++) {
			double ratio = a[i] > 0 ? b[i] / a[i] : b[i] > 0 ? 99 : 1;
			bb_note("T22 %s %-55s N=%u %8.1f  4N %8.1f  ratio %.2f", bb_layout_name(layout), costs[i].what, n, a[i], b[i], ratio);
			CHECK(ratio <= costs[i].bound, "T22 %s %s: %.1f flash calls at N=%u, %.1f at 4N (ratio %.2f, bound %.1f)", bb_layout_name(layout),
			      costs[i].what, a[i], n, b[i], ratio, costs[i].bound);
		}
	}
}
