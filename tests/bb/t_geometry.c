/* SPDX-License-Identifier: MIT */
/*
 * T12: block counts and sizes, scan_first out of range, and erase counters near 0xFFFF (written
 * into the headers of a formatted image) through reclaims.
 */
#include <stdlib.h>
#include <string.h>
#include "tests.h"

/* Format, a few files, remount: refused cleanly or a volume that works. */
static void volume_of(int layout, uint32_t bs, uint32_t nb, int must_work) {
	env_cfg_t c = env_default((sieffs_layout_t)layout);
	env_t e;
	char ctx[80], why[300];
	uint8_t d[3000];
	c.block_size = bs;
	c.nblocks = nb;
	c.index_n = 8192;
	snprintf(ctx, sizeof(ctx), "T12 %s %u blocks of %u bytes", bb_layout_name(layout), nb, bs);
	tag_fill(d, sizeof(d), 1201, 1, 0);
	env_init(&e, &c);
	int rc = env_format_fresh(&e);
	if (!must_work) {
		bb_note("%s: format %s", ctx, bb_err(rc));
		if (rc) {
			env_unmount(&e);
			env_free(&e);
			return;
		}
	}
	CHECK(rc == 0, "%s: format: %s", ctx, bb_err(rc));
	int n = 0;
	for (int i = 0; i < 20 && !rc; i++) {
		char p[20];
		snprintf(p, sizeof(p), "/f%d", i);
		rc = env_put(&e, p, d, 100 + (uint32_t)i * 140);
		n += rc == 0;
	}
	CHECK(must_work ? n == 20 : 1, "%s: %d of 20 files written (%s)", ctx, n, bb_err(rc));
	if (rc == SIEFFS_ERR_NOSPC)
		e.fsck_orphans_ok = 1;
	if (env_image_problem(&e, why, sizeof(why), NULL))
		bb_fail(__FILE__, __LINE__, "%s: %s", ctx, why);
	env_remount_check(&e, ctx);
	if (!must_work)
		bb_note("%s: %d of 20 files written, capacity_usable %u", ctx, n, e.ram->vol.capacity_usable);
	env_unmount(&e);
	env_free(&e);
}

static void refused_cfg(int layout) {
	env_cfg_t c = env_default((sieffs_layout_t)layout);
	env_t e;
	c.nblocks = 4;
	env_init(&e, &c);
	e.c.scan_first = 4;
	int rc = env_mount(&e, 0);
	CHECK(rc == SIEFFS_ERR_INVAL, "T12 %s: scan_first 4 of 4 blocks: %s", bb_layout_name(layout), bb_err(rc));
	if (!rc)
		env_unmount(&e);
	e.c.scan_first = 0xFFFFFFFF;
	rc = env_mount(&e, 0);
	CHECK(rc == SIEFFS_ERR_INVAL, "T12 %s: scan_first 0xFFFFFFFF: %s", bb_layout_name(layout), bb_err(rc));
	if (!rc)
		env_unmount(&e);
	env_free(&e);
	/* A block size not a multiple of 1 KiB (nothing documents it): refused, or a volume that works. */
	volume_of(layout, 65536 + 512, 4, 0);
}

/* Counters near the top of 16 bits: reclaims count on, the image stays one the firmware boots. */
static void counters(int layout, uint16_t start) {
	env_cfg_t c = env_default((sieffs_layout_t)layout);
	env_t e;
	char ctx[80], why[300];
	uint8_t d[6000];
	c.nblocks = 4;
	snprintf(ctx, sizeof(ctx), "T12 %s erase counters from 0x%04x", bb_layout_name(layout), start);
	tag_fill(d, sizeof(d), 1202, 1, 0);
	env_init(&e, &c);
	env_format_fresh(&e);
	env_unmount(&e);
	uint32_t bs = c.block_size, hdr = layout == SIEFFS_LAYOUT_ELKA ? bs - 32 : 0;
	uint8_t *img = malloc(e.ff.sim.size);
	memcpy(img, e.ff.sim.data, e.ff.sim.size);
	for (uint32_t b = 0; b < c.nblocks; b++) {
		uint16_t v = (uint16_t)(start + b);
		memcpy(img + (size_t)b * bs + hdr + 8, &v, 2);
	}
	ff_load(&e.ff, img);
	free(img);
	int rc = env_mount(&e, 0);
	CHECK(rc == 0 && !e.ram->vol.readonly, "%s: mount: %s%s", ctx, bb_err(rc), e.ram->vol.readonly ? ", read only" : "");
	if (rc) {
		env_free(&e);
		return;
	}
	for (uint32_t b = 0; b < c.nblocks; b++)
		CHECK(e.ram->blocks[b].erase_count == (uint16_t)(start + b), "%s: block %u's counter reads %u", ctx, b, e.ram->blocks[b].erase_count);
	uint32_t before[8];
	for (uint32_t b = 0; b < c.nblocks; b++)
		before[b] = e.ram->blocks[b].erase_count;
	long erases0 = e.ff.erases;
	for (int i = 0; i < 300; i++) {
		char p[8];
		snprintf(p, sizeof(p), "/r%d", i % 7);
		if ((rc = env_put(&e, p, d, 1000 + (uint32_t)(i % 5) * 1000))) {
			bb_fail(__FILE__, __LINE__, "%s: rewrite %d: %s", ctx, i, bb_err(rc));
			break;
		}
	}
	char list[200] = "";
	for (uint32_t b = 0; b < c.nblocks; b++)
		snprintf(list + strlen(list), sizeof(list) - strlen(list), " %u->%u", before[b], e.ram->blocks[b].erase_count);
	bb_note("%s: %ld erases, counters%s", ctx, e.ff.erases - erases0, list);
	int clean;
	if (env_fw(&e, &clean, why, sizeof(why)))
		bb_fail(__FILE__, __LINE__, "%s: the firmware would not boot: %s", ctx, why);
	if (env_image_problem(&e, why, sizeof(why), NULL))
		bb_fail(__FILE__, __LINE__, "%s: %s", ctx, why);
	env_remount_check(&e, ctx);
	env_unmount(&e);
	env_free(&e);
}

void t12_geometry(void) {
	for (int layout = 0; layout < 2; layout++) {
		volume_of(layout, 65536, 1, 0);
		volume_of(layout, 65536, 2, 0);
		volume_of(layout, 65536, 3, 1);
		volume_of(layout, 131072, 4, 1);
		volume_of(layout, 262144, 4, 1);
		if (bb_scale() >= 2 || bb_env_int("BB_T12_BIG", 0)) {
			volume_of(layout, 65536, 1024, 1);
			volume_of(layout, 65536, 1025, 0);
		}
		refused_cfg(layout);
		counters(layout, 0xFFF0);
		counters(layout, 0xFFFC);
	}
}
