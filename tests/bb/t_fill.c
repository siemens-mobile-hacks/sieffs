/* SPDX-License-Identifier: MIT */
/*
 * T8: blocks filled record by record, with files of every size of a sweep, so that the records
 * end at every distance from the FIT: after each write the block statistics must keep M2's free
 * slot (the next entry wholly above the data), and when a block is full the image is checked
 * (fsck: M2, the firmware: W6) and the next records of each kind go elsewhere.
 */
#include <stdlib.h>
#include <string.h>
#include "tests.h"

static int m2_ok(env_t *e, char *why, size_t n) {
	for (uint32_t b = 0; b < e->c.nblocks; b++) {
		const sieffs_block_t *k = &e->ram->blocks[b];
		if ((k->flags & SIEFFS_BF_FORMATTED) && k->nentries && k->fit_next < k->data_end) {
			snprintf(why, n, "block %u: the next entry at 0x%x is under the data's end 0x%x (M2)", b, k->fit_next, k->data_end);
			return 0;
		}
	}
	return 1;
}

static void fill(int layout, uint32_t chunk, uint32_t size, uint8_t *d) {
	env_cfg_t c = env_default((sieffs_layout_t)layout);
	env_t e;
	char why[300], p[40];
	c.nblocks = 3;
	c.chunk_size = chunk;
	c.index_n = 8192;
	env_init(&e, &c);
	env_format_fresh(&e);
	sieffs_volume_t *v = &e.ram->vol;
	uint32_t slot = layout == SIEFFS_LAYOUT_ELKA ? 32 : 16;
	int full_seen = 0, fails = 0;
	for (int i = 0; i < 4000 && fails < 2; i++) {
		if (i % 30 == 0) {
			snprintf(p, sizeof(p), "/d%d", i / 30);
			if (sieffs_mkdir(v, p) == SIEFFS_ERR_NOSPC) {
				e.fsck_orphans_ok = 1;
				break;
			}
		}
		snprintf(p, sizeof(p), "/d%d/%d", i / 30, i);
		int rc = env_put(&e, p, d, size);
		if (rc == SIEFFS_ERR_NOSPC) {
			/* What a refused write leaves is the driver's (undecided): orphans are counted. */
			e.fsck_orphans_ok = 1;
			break;
		}
		if (rc) {
			fails++;
			bb_fail(__FILE__, __LINE__, "T8 %s chunk %u files of %u: write %d: %s", bb_layout_name(layout), chunk, size, i, bb_err(rc));
		}
		if (!m2_ok(&e, why, sizeof(why))) {
			fails++;
			bb_fail(__FILE__, __LINE__, "T8 %s chunk %u files of %u: after write %d: %s", bb_layout_name(layout), chunk, size, i, why);
		}
		/* A block within two slots of full: the image as it stands. */
		int near = 0;
		for (uint32_t b = 0; b < c.nblocks; b++) {
			const sieffs_block_t *k = &e.ram->blocks[b];
			near |= k->nentries && k->fit_next >= k->data_end && k->fit_next - k->data_end < 2 * slot;
		}
		if (near && full_seen++ < 3) {
			if (env_image_problem(&e, why, sizeof(why), NULL)) {
				fails++;
				bb_fail(__FILE__, __LINE__, "T8 %s chunk %u files of %u: a block full after write %d: %s", bb_layout_name(layout), chunk, size, i, why);
			}
			/* One more of each kind: a directory, an empty file, a piece. */
			int r3[3];
			snprintf(p, sizeof(p), "/x%d", i);
			r3[0] = sieffs_mkdir(v, p);
			snprintf(p, sizeof(p), "/e%d", i);
			r3[1] = env_put(&e, p, NULL, 0);
			snprintf(p, sizeof(p), "/p%d", i);
			r3[2] = env_put(&e, p, d, chunk);
			e.fsck_orphans_ok |= r3[0] == SIEFFS_ERR_NOSPC || r3[1] == SIEFFS_ERR_NOSPC || r3[2] == SIEFFS_ERR_NOSPC;
			if (!m2_ok(&e, why, sizeof(why)) || env_image_problem(&e, why, sizeof(why), NULL)) {
				fails++;
				bb_fail(__FILE__, __LINE__, "T8 %s chunk %u files of %u: one more of each kind after write %d (mkdir %s, empty file %s, a piece %s): %s",
				        bb_layout_name(layout), chunk, size, i, bb_err(r3[0]), bb_err(r3[1]), bb_err(r3[2]), why);
			}
		}
	}
	if (env_image_problem(&e, why, sizeof(why), NULL))
		bb_fail(__FILE__, __LINE__, "T8 %s chunk %u files of %u: at the end: %s", bb_layout_name(layout), chunk, size, why);
	env_remount_check(&e, "T8");
	env_unmount(&e);
	env_free(&e);
}

void t8_block_fill(void) {
	static uint8_t d[5000];
	tag_fill(d, sizeof(d), 801, 1, 0);
	uint32_t step = bb_scale() >= 2 ? 1 : 31;
	for (int layout = 0; layout < 2; layout++)
		for (uint32_t chunk = 256; chunk <= 1024; chunk *= 4) {
			long f0 = bb_test_fails;
			for (uint32_t s = 0; s <= 2 * chunk + 40 && bb_test_fails - f0 < 10; s += s < 40 ? 1 : step)
				fill(layout, chunk, s, d);
		}
}
