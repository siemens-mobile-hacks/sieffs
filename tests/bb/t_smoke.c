/* SPDX-License-Identifier: MIT */
/* The infrastructure against itself: the image checker reads what the driver shows. */
#include <stdlib.h>
#include <string.h>
#include "tests.h"

void t_smoke(void) {
	static const uint32_t sizes[] = {0, 1, 17, 512, 513, 1024, 1500, 2049, 5000, 9000};
	for (int layout = 0; layout < 2; layout++) {
		for (uint32_t chunk = 256; chunk <= 4096; chunk *= 4) {
			env_cfg_t c = env_default((sieffs_layout_t)layout);
			env_t e;
			view_t dv, fv;
			char why[300], ctx[80];
			uint8_t buf[9000];
			c.chunk_size = chunk;
			env_init(&e, &c);
			view_init(&dv);
			view_init(&fv);
			snprintf(ctx, sizeof(ctx), "smoke %s chunk %u", bb_layout_name(c.layout), chunk);
			CHECK(!env_format_fresh(&e), "%s: format", ctx);
			env_check_image(&e, ctx, NULL);
			CHECK(!sieffs_mkdir(&e.ram->vol, "/d"), "%s: mkdir", ctx);
			CHECK(!sieffs_mkdir(&e.ram->vol, "/d/Ж"), "%s: mkdir", ctx);
			for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
				char p[64];
				snprintf(p, sizeof(p), "%s/f%u", i & 1 ? "/d/Ж" : "/d", sizes[i]);
				tag_fill(buf, sizes[i], i + 1, 1, 0);
				CHECK(!env_put(&e, p, buf, sizes[i]), "%s: put %s", ctx, p);
			}
			view_from_driver(&e.ram->vol, &dv);
			CHECK(!dv.err, "%s: walk: %s", ctx, dv.why);
			env_check_image(&e, ctx, &fv);
			if (view_diff(&dv, &fv, why, sizeof(why))) {
				bb_fail(__FILE__, __LINE__, "%s: driver and fsck disagree: %s", ctx, why);
				view_print(&dv, stderr);
				view_print(&fv, stderr);
			}
			env_remount_check(&e, ctx);
			env_rules_ok(&e, ctx);
			env_unmount(&e);
			view_free(&dv);
			view_free(&fv);
			env_free(&e);
		}
	}
}
