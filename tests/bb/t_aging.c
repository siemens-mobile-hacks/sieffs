/* SPDX-License-Identifier: MIT */
/*
 * T21: steady-state aging on 16 blocks. Workloads: hot and cold files (live 60 % of
 * capacity_usable, a tenth of it rewritten), many tiny files in one directory, one large file
 * rewritten in the middle. A remount every 1/100 of the run, a cut every 1/10. Measured: NOSPC
 * under the limit, records and mount reads over the run, erase spread, write amplification.
 * BB_EXPECT_WL=1 asserts the erase spread against the configured wear_spread.
 */
#include <stdlib.h>
#include <string.h>
#include "tests.h"

#define AG_FILES 400

typedef struct ag {
	env_t e;
	rng_t r;
	int nfiles, nhot, workload, cut_file;
	char name[AG_FILES][24];
	uint8_t *data[AG_FILES];
	uint32_t size[AG_FILES], cap[AG_FILES];
	uint8_t buf[70000];
	long api_bytes, nospc_under;
	char ctx[120];
} ag_t;

static void set_size(ag_t *a, int i, uint32_t n) {
	if (n > a->cap[i]) {
		a->data[i] = realloc(a->data[i], n);
		memset(a->data[i] + a->cap[i], 0, n - a->cap[i]);
		a->cap[i] = n;
	}
	if (n > a->size[i])
		memset(a->data[i] + a->size[i], 0, n - a->size[i]);
	a->size[i] = n;
}

static int read_back(ag_t *a, int i, uint32_t *n) {
	sieffs_file_t *f = &a->e.ram->files[1];
	int rc = sieffs_open(&a->e.ram->vol, a->name[i], SIEFFS_O_RDONLY, NULL, f);
	if (rc)
		return rc;
	int k = sieffs_read(f, a->buf, sizeof(a->buf));
	sieffs_close(f);
	if (k < 0)
		return k;
	*n = (uint32_t)k;
	return 0;
}

static void verify(ag_t *a, const char *when) {
	for (int i = 0; i < a->nfiles; i++) {
		uint32_t n = 0;
		int rc = read_back(a, i, &n);
		CHECK(!rc && n == a->size[i] && !memcmp(a->buf, a->data[i], n), "%s %s: %s reads %u bytes (%s), the model holds %u", a->ctx, when,
		      a->name[i], n, bb_err(rc), a->size[i]);
	}
}

/* Room a write of n bytes may need beyond its data: records, FIT entries, a header. */
static uint32_t room(const ag_t *a, uint32_t n) {
	return n + (n / a->e.ram->vol.chunk_size + 4) * 128 + 512;
}

static void hot_op(ag_t *a, int i) {
	sieffs_volume_t *v = &a->e.ram->vol;
	sieffs_file_t *f = &a->e.ram->files[0];
	uint32_t max = a->workload == 2 ? 60000 : a->workload == 1 ? 300 : 8000;
	int kind = a->workload == 2 ? (a->size[i] < 1000 ? 0 : 1) : (int)rng_below(&a->r, 4);
	uint32_t free_before = v->capacity_usable > v->total_bytes ? v->capacity_usable - v->total_bytes : 0;
	uint32_t need = 0;
	int rc = 0;
	if (kind == 0) {
		uint32_t n = a->workload == 2 ? max : rng_below(&a->r, max + 1);
		tag_fill(a->buf, n, (uint32_t)rng_next(&a->r), 1, 0);
		need = room(a, n);
		rc = env_put(&a->e, a->name[i], a->buf, n);
		if (!rc) {
			if (i == a->cut_file)
				a->cut_file = -1;
			set_size(a, i, n);
			memcpy(a->data[i], a->buf, n);
		}
		a->api_bytes += n;
	} else {
		if ((rc = sieffs_open(v, a->name[i], SIEFFS_O_RDWR, a->e.ram->pieces[0], f)))
			goto out;
		uint32_t s = a->size[i];
		if (kind == 1 && s) {
			uint32_t at = rng_below(&a->r, s), n = rng_range(&a->r, 1, s - at < 3000 ? s - at : 3000);
			tag_fill(a->buf, n, (uint32_t)rng_next(&a->r), 1, 0);
			sieffs_seek(f, (int32_t)at, SIEFFS_SEEK_SET);
			need = room(a, n + 2 * v->chunk_size);
			if (sieffs_write(f, a->buf, n) == (int)n)
				memcpy(a->data[i] + at, a->buf, n);
			else
				rc = -1;
			a->api_bytes += n;
		} else if (kind == 2 && s < max) {
			uint32_t n = rng_range(&a->r, 1, max - s < 1500 ? max - s : 1500);
			tag_fill(a->buf, n, (uint32_t)rng_next(&a->r), 1, 0);
			sieffs_seek(f, 0, SIEFFS_SEEK_END);
			need = room(a, n + v->chunk_size);
			if (sieffs_write(f, a->buf, n) == (int)n) {
				set_size(a, i, s + n);
				memcpy(a->data[i] + s, a->buf, n);
			} else
				rc = -1;
			a->api_bytes += n;
		} else {
			uint32_t n = rng_below(&a->r, s + 1);
			need = room(a, v->chunk_size);
			if (!(rc = sieffs_truncate(f, n)))
				set_size(a, i, n);
		}
		int c = sieffs_close(f);
		rc = rc ? rc : c;
	}
out:
	if (rc) {
		/* Over the limit the outcome is the driver's: the model takes what the file reads. */
		uint32_t n = 0;
		if (need <= free_before) {
			a->nospc_under++;
			bb_mute = a->nospc_under > 3;
			bb_fail(__FILE__, __LINE__, "%s: %s on %s with %u bytes free of capacity_usable and %u needed", a->ctx, bb_err(rc), a->name[i],
			        free_before, need);
			bb_mute = 0;
		}
		if (!read_back(a, i, &n)) {
			set_size(a, i, n);
			memcpy(a->data[i], a->buf, n);
		}
	}
}

typedef struct win {
	double recs, reads, wa;
	int n;
} win_t;

static void workload(int layout, int w, long ops) {
	static ag_t a;
	static const char *const wname[] = {"hot and cold", "tiny files", "one large file"};
	env_cfg_t c = env_default((sieffs_layout_t)layout);
	c.nblocks = 16;
	c.index_n = 4096;
	if (bb_env_int("BB_WEAR_SPREAD", -1) >= 0)
		c.wear_spread = (uint16_t)bb_env_int("BB_WEAR_SPREAD", 0);
	memset(&a.nfiles, 0, sizeof(a) - offsetof(ag_t, nfiles));
	a.workload = w;
	a.cut_file = -1;
	snprintf(a.ctx, sizeof(a.ctx), "T21 %s %s", bb_layout_name(layout), wname[w]);
	env_init(&a.e, &c);
	rng_seed(&a.r, bb_seed(2100 + (uint64_t)w * 10 + (uint64_t)layout));
	CHECK(!env_format_fresh(&a.e), "%s: format", a.ctx);
	sieffs_volume_t *v = &a.e.ram->vol;
	if (w == 1)
		sieffs_mkdir(v, "/t");
	/* The live set: 60 % of capacity_usable. Hot files first, cold ones after. */
	uint32_t target = (uint32_t)(v->capacity_usable * 0.6);
	int nhot = w == 0 ? 12 : w == 1 ? 200 : 1;
	while (a.nfiles < AG_FILES && v->total_bytes < target) {
		int i = a.nfiles;
		uint32_t n = i < nhot ? (w == 2 ? 60000 : w == 1 ? 200 : 4000) : rng_range(&a.r, 2000, 20000);
		snprintf(a.name[i], sizeof(a.name[i]), w == 1 && i < nhot ? "/t/%d" : "/%c%d", i < nhot ? 'h' : 'c', i);
		if (w == 1 && i < nhot)
			snprintf(a.name[i], sizeof(a.name[i]), "/t/%d", i);
		tag_fill(a.buf, n, 2100 + (uint32_t)i, 1, 0);
		if (env_put(&a.e, a.name[i], a.buf, n))
			break;
		set_size(&a, i, n);
		memcpy(a.data[i], a.buf, n);
		a.nfiles++;
	}
	a.nhot = nhot < a.nfiles ? nhot : a.nfiles;
	long remount_every = ops / 100 > 50 ? ops / 100 : 50, cut_every = ops / 10 > 500 ? ops / 10 : 500;
	win_t warm = {0}, first = {0}, last = {0};
	long bytes0 = a.e.ff.bytes_programmed, api0 = a.api_bytes, erases0 = a.e.ff.erases;
	for (long op = 1; op <= ops && bb_test_fails < 1000; op++) {
		int i = (int)rng_below(&a.r, (uint32_t)a.nhot);
		if (op % cut_every == 0) {
			/* A cut in a rewrite of a hot file: after the mount it is old, empty or new. */
			env_unmount(&a.e);
			env_mount(&a.e, 0);
			ff_arm(&a.e.ff, FF_CUT, rng_below(&a.r, 20), 1);
			uint32_t n = rng_below(&a.r, 4000);
			tag_fill(a.buf, n, (uint32_t)op, 1, 0);
			env_put(&a.e, a.name[i], a.buf, n);
			ff_power_on(&a.e.ff);
			a.e.ram->mounted = 0;
			uint8_t *nw = malloc(n + 1);
			memcpy(nw, a.buf, n);
			CHECK(!env_mount(&a.e, 0), "%s: mount after the cut at op %ld", a.ctx, op);
			uint32_t got = 0;
			if (!read_back(&a, i, &got)) {
				int ok = got == 0 || (got == a.size[i] && !memcmp(a.buf, a.data[i], got)) || (got == n && !memcmp(a.buf, nw, n));
				CHECK(ok, "%s: after the cut at op %ld %s reads %u bytes, neither old, empty nor new", a.ctx, op, a.name[i], got);
				set_size(&a, i, got);
				memcpy(a.data[i], a.buf, got);
			}
			free(nw);
			/* A header behind its data (differences.md) stays until the file is rewritten. */
			a.cut_file = i;
			a.e.fsck_cut = 1;
			continue;
		}
		hot_op(&a, i);
		if (op % remount_every == 0) {
			char why[300];
			env_unmount(&a.e);
			env_mark_t m = env_mark(&a.e);
			CHECK(!env_mount(&a.e, 0), "%s: remount at op %ld", a.ctx, op);
			long reads = a.e.ff.reads - m.reads;
			if (env_image_problem(&a.e, why, sizeof(why), NULL))
				bb_fail(__FILE__, __LINE__, "%s at op %ld: %s", a.ctx, op, why);
			a.e.fsck_cut = a.cut_file >= 0;
			/* The first tenth starts from a volume with no deleted records: the warm-up, reported;
			 * the second tenth is compared with the last. */
			win_t *wd = op <= ops / 10 ? &warm : op <= ops / 5 ? &first : op > ops - ops / 10 ? &last : NULL;
			if (wd) {
				long dbytes = a.e.ff.bytes_programmed - bytes0, dapi = a.api_bytes - api0;
				wd->recs += v->nrecords;
				wd->reads += (double)reads;
				wd->wa += dapi ? (double)dbytes / (double)dapi : 0;
				wd->n++;
			}
			bytes0 = a.e.ff.bytes_programmed;
			api0 = a.api_bytes;
		}
	}
	verify(&a, "at the end");
	env_remount_check(&a.e, a.ctx);
	if (first.n && last.n) {
		double r0 = first.recs / first.n, r1 = last.recs / last.n, m0 = first.reads / first.n, m1 = last.reads / last.n;
		double w0 = first.wa / first.n, w1 = last.wa / last.n;
		bb_note("%s: records %.0f -> %.0f, mount reads %.0f (warm-up %.0f) -> %.0f, write amplification %.2f -> %.2f", a.ctx, r0, r1, m0,
		        warm.n ? warm.reads / warm.n : 0.0, m1, w0, w1);
		CHECK(r1 <= r0 * 1.2 + 8, "%s: valid records grew from %.0f to %.0f", a.ctx, r0, r1);
		CHECK(m1 <= m0 * 1.2 + 64, "%s: mount reads grew from %.0f to %.0f", a.ctx, m0, m1);
		CHECK(w1 <= w0 * 1.5 + 0.5, "%s: write amplification grew from %.2f to %.2f", a.ctx, w0, w1);
	}
	uint32_t emin = 0xFFFFFFFF, emax = 0;
	double esum = 0;
	for (uint32_t b = 0; b < c.nblocks; b++) {
		uint32_t ec = a.e.ram->blocks[b].erase_count;
		emin = ec < emin ? ec : emin;
		emax = ec > emax ? ec : emax;
		esum += ec;
	}
	long erases = a.e.ff.erases - erases0;
	double mib = (double)a.api_bytes / 1048576.0;
	uint32_t spread = c.wear_spread == 0 ? SIEFFS_WEAR_SPREAD : c.wear_spread;
	bb_note("%s: %ld ops, erase counters %u..%u (mean %.1f, spread %u), %ld erases, %.1f erases per MiB written, wear_spread %u", a.ctx, ops, emin,
	        emax, esum / c.nblocks, emax - emin, erases, mib > 0 ? erases / mib : 0.0, spread);
	/* Once the most erased block is well past the configured spread, the least erased one cannot
	 * lag it by more than the spread plus the erases a round of moves costs (a block each). */
	if (bb_env_int("BB_EXPECT_WL", 0) && spread != 0xFFFF && emax - emin > 0 && emax >= 2 * spread)
		CHECK(emax - emin <= spread + c.nblocks, "%s: erase counters %u..%u lag by more than wear_spread %u + %u blocks", a.ctx, emin, emax, spread,
		      c.nblocks);
	CHECK(a.nospc_under == 0, "%s: %ld refusals under the limit", a.ctx, a.nospc_under);
	env_unmount(&a.e);
	for (int i = 0; i < a.nfiles; i++)
		free(a.data[i]);
	env_free(&a.e);
}

void t21_aging(void) {
	long ops = (long)bb_iters(30000);
	for (int layout = 0; layout < 2; layout++)
		for (int w = 0; w < 3; w++)
			workload(layout, w, w == 2 ? ops / 4 : ops);
}
