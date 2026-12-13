/* SPDX-License-Identifier: MIT */
/* The infrastructure against itself: the image checker reads what the driver shows. */
#include <stdlib.h>
#include <string.h>
#include "tests.h"
#include "phones.h"
#include "rops.h"

static void smoke_volume(const env_cfg_t *c, const char *ctx, int phone) {
	static const uint32_t sizes[] = {0, 1, 17, 512, 513, 1024, 1500, 2049, 5000, 9000};
	env_t e;
	view_t dv, fv;
	char why[300];
	uint8_t buf[9000], got[9001];
	/* fsck and fw_model only parse the two SGOLD2 variants. */
	int modeled = c->layout != SIEFFS_LAYOUT_SGOLD;
	env_init(&e, c);
	view_init(&dv);
	view_init(&fv);
	int rc = env_format_fresh(&e);
	CHECK(!rc, "%s: format: %s", ctx, bb_err(rc));
	if (rc)
		goto out;
	if (modeled)
		env_check_image(&e, ctx, NULL);
	CHECK(!sieffs_mkdir(&e.ram->vol, "/d"), "%s: mkdir", ctx);
	CHECK(!sieffs_mkdir(&e.ram->vol, "/d/Ж"), "%s: mkdir", ctx);
	for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		char p[64];
		snprintf(p, sizeof(p), "%s/f%u", i & 1 ? "/d/Ж" : "/d", i);
		tag_fill(buf, sizes[i], i + 1, 1, 0);
		CHECK(!env_put(&e, p, buf, sizes[i]), "%s: put %s", ctx, p);
	}
	view_from_driver(&e.ram->vol, &dv);
	CHECK(!dv.err, "%s: walk: %s", ctx, dv.why);
	if (modeled) {
		env_check_image(&e, ctx, &fv);
		if (view_diff(&dv, &fv, why, sizeof(why))) {
			bb_fail(__FILE__, __LINE__, "%s: driver and fsck disagree: %s", ctx, why);
			view_print(&dv, stderr);
			view_print(&fv, stderr);
		}
	}
	env_remount_check(&e, ctx);
	if (phone) {
		CHECK(!env_unmount(&e), "%s: unmount", ctx);
		env_mark_t mark = env_mark(&e);
		rc = env_mount(&e, 1);
		CHECK(!rc, "%s: readonly mount: %s", ctx, bb_err(rc));
		if (rc)
			goto out;
		CHECK(sieffs_mkdir(&e.ram->vol, "/forbidden") == SIEFFS_ERR_ROFS, "%s: readonly mkdir", ctx);
		for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
			char p[64];
			snprintf(p, sizeof(p), "%s/f%u", i & 1 ? "/d/Ж" : "/d", i);
			tag_fill(buf, sizes[i], i + 1, 1, 0);
			sieffs_file_t f;
			rc = sieffs_open(&e.ram->vol, p, SIEFFS_O_RDONLY, NULL, &f);
			CHECK(!rc, "%s: open %s", ctx, p);
			if (rc)
				continue;
			CHECK(sieffs_read(&f, got, sizeof(got)) == (int)sizes[i] &&
			      !memcmp(buf, got, sizes[i]), "%s: contents of %s", ctx, p);
			CHECK(!sieffs_close(&f), "%s: close %s", ctx, p);
		}
		CHECK(!env_unmount(&e) && !env_writes_since(&e, mark), "%s: readonly changed flash", ctx);
	}
out:
	env_rules_ok(&e, ctx);
	env_unmount(&e);
	view_free(&dv);
	view_free(&fv);
	env_free(&e);
}

void t_smoke(void) {
	for (int layout = 0; layout < 2; layout++) {
		for (uint32_t chunk = 256; chunk <= 4096; chunk *= 4) {
			env_cfg_t c = env_default((sieffs_layout_t)layout);
			char ctx[80];
			c.chunk_size = chunk;
			snprintf(ctx, sizeof(ctx), "smoke %s chunk %u", bb_layout_name(c.layout), chunk);
			smoke_volume(&c, ctx, 0);
		}
	}
}

/* One seed per mode and volume. The large stock geometries use a bounded
 * sample because each swept call snapshots the entire flash. */
static void random_volume(const env_cfg_t *c, unsigned index, rstats_t *stats) {
	static const int mode[] = {RM_PLAIN, RM_CUTS, RM_FAULTS, RM_PLAIN};
	for (unsigned i = 0; i < 4; i++) {
		uint64_t seed = bb_seed(7000 + index * 4 + i);
		rcfg_t rc = rops_config(seed, c->layout, mode[i], i == 3 ? PROF_MULTI : PROF_DEFAULT);
		rc.ec = *c;
		bb_cur_seed = seed;
		rops_seed(&rc, bb_iters(48), stats);
	}
	bb_cur_seed = 0;
}

void t_phones(void) {
	rstats_t stats = {0};
	for (unsigned i = 0; i < PHONE_VOLUMES; i++) {
		const struct phone_volume *p = &phones[i];
		env_cfg_t c = env_default(p->layout);
		c.name = p->name;
		c.block_size = p->block_size;
		c.nblocks = p->count;
		c.chunk_size = p->chunk;
		c.scan_first = p->first;
		char ctx[100];
		snprintf(ctx, sizeof(ctx), "%s %s %ux%u chunk %u scan %u", p->phone, p->name,
		         c.nblocks, c.block_size, c.chunk_size, c.scan_first);
		long before = bb_fails;
		smoke_volume(&c, ctx, 1);
		t7_phone(&c, ctx);
		if (c.layout != SIEFFS_LAYOUT_SGOLD)
			random_volume(&c, i, &stats);
		printf("BB %s: %s\n", ctx, bb_fails == before ? "passed" : "FAILED");
	}
	printf("BB %zu volumes, SGOLD2/ELKA %ld random ops, %ld cuts, %ld faults\n",
	       PHONE_VOLUMES, stats.ops, stats.cuts, stats.faults);
}
