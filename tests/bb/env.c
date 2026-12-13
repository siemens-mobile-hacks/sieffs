/* SPDX-License-Identifier: MIT */
#include <stdlib.h>
#include <string.h>
#include "env.h"

static fw_result_t fw_res;

env_cfg_t env_default(sieffs_layout_t layout) {
	env_cfg_t c;
	memset(&c, 0, sizeof(c));
	c.layout = layout;
	c.block_size = 65536;
	c.nblocks = 6;
	c.chunk_size = 1024;
	c.index_n = 2048;
	c.region_rules = layout == SIEFFS_LAYOUT_ELKA;
	return c;
}

void env_init(env_t *e, const env_cfg_t *c) {
	memset(e, 0, sizeof(*e));
	e->c = *c;
	if (!e->c.name)
		e->c.name = "FFS_0";
	ff_init(&e->ff, c->block_size, c->nblocks, c->region_rules);
	e->ram = calloc(1, sizeof(env_ram_t));
	e->ram_snap[0] = calloc(1, sizeof(env_ram_t));
	e->ram_snap[1] = calloc(1, sizeof(env_ram_t));
}

void env_free(env_t *e) {
	ff_free(&e->ff);
	ff_snap_free(&e->flash_snap[0]);
	ff_snap_free(&e->flash_snap[1]);
	free(e->ram);
	free(e->ram_snap[0]);
	free(e->ram_snap[1]);
	memset(e, 0, sizeof(*e));
}

int env_mount(env_t *e, int readonly) {
	env_ram_t *r = e->ram;
	memset(r->keys, 0xA5, sizeof(r->keys));
	memset(r->vals, 0xA5, sizeof(r->vals));
	memset(r->blocks, 0xA5, sizeof(r->blocks));
	memset(r->scratch, 0xA5, sizeof(r->scratch));
	memset(&r->cfg, 0, sizeof(r->cfg));
	r->cfg.layout = e->c.layout;
	r->cfg.name = e->c.name;
	r->cfg.sgold_write = e->c.layout == SIEFFS_LAYOUT_SGOLD;
	r->cfg.chunk_size = e->c.chunk_size;
	r->cfg.index.keys = r->keys;
	r->cfg.index.vals = r->vals;
	r->cfg.index.n = e->c.index_n;
	r->cfg.blocks = r->blocks;
	r->cfg.scratch = r->scratch;
	r->cfg.scratch_size = (uint32_t)sieffs_scratch_size();
	r->cfg.scan_first = e->c.scan_first;
	r->cfg.readonly = (uint8_t)readonly;
	r->cfg.id_limit = e->c.id_limit;
	r->cfg.wear_spread = e->c.wear_spread;
	int rc = sieffs_mount(&r->vol, &e->ff.flash, &r->cfg);
	r->mounted = rc == 0;
	return rc;
}

int env_unmount(env_t *e) {
	int rc = 0;
	if (e->ram->mounted)
		rc = sieffs_unmount(&e->ram->vol);
	e->ram->mounted = 0;
	return rc;
}

int env_format_fresh(env_t *e) {
	int rc = env_mount(e, 0);
	if (rc)
		return rc;
	rc = sieffs_format(&e->ram->vol);
	if (rc)
		return rc;
	return sieffs_formatted(&e->ram->vol) ? 0 : -100;
}

void env_snap(env_t *e, int slot) {
	memcpy(e->ram_snap[slot], e->ram, sizeof(env_ram_t));
	ff_snap_take(&e->ff, &e->flash_snap[slot]);
}

void env_restore(env_t *e, int slot) {
	memcpy(e->ram, e->ram_snap[slot], sizeof(env_ram_t));
	ff_snap_restore(&e->ff, &e->flash_snap[slot]);
	ff_power_on(&e->ff);
}

fsck_opts_t env_fsck_opts(const env_t *e) {
	fsck_opts_t o;
	memset(&o, 0, sizeof(o));
	o.layout = e->c.layout;
	o.block_size = e->c.block_size;
	o.nblocks = e->c.nblocks;
	o.name = e->c.name;
	o.chunk_size = 0;
	o.id_limit = e->c.id_limit;
	o.cut = e->fsck_cut;
	o.orphans_ok = e->fsck_orphans_ok;
	o.torn_ok = e->fsck_torn_ok;
	o.incomplete_ok = e->fsck_incomplete_ok;
	return o;
}

int env_fw(env_t *e, int *clean, char *why, size_t n) {
	fw_mount(e->ff.sim.data, e->c.block_size, e->c.nblocks, e->c.layout, e->c.name, e->c.scan_first, e->c.id_limit, &fw_res);
	if (clean)
		*clean = fw_clean(&fw_res);
	if (why)
		snprintf(why, n, "fatal 0x%x %s; formats %d roundings %d incomplete %d duplicates %d reclaim %d full %d", fw_res.fatal, fw_res.why,
		         fw_res.formats, fw_res.roundings, fw_res.incomplete, fw_res.duplicates, fw_res.reclaim, fw_res.full_blocks);
	return fw_res.fatal ? -1 : 0;
}

const fw_result_t *env_fw_last(void) {
	return &fw_res;
}

int env_check_image(env_t *e, const char *ctx, view_t *fsck_view) {
	fsck_opts_t o = env_fsck_opts(e);
	fsck_report_t rep;
	int bad = 0, clean;
	char why[400];
	if (fsck_image(e->ff.sim.data, &o, &rep, fsck_view)) {
		bb_fail(__FILE__, __LINE__, "%s: fsck finds %d errors (%s)", ctx, rep.errors, bb_layout_name(e->c.layout));
		fsck_print(&rep, stderr);
		bad = 1;
	}
	if (env_fw(e, &clean, why, sizeof(why)) || !clean) {
		bb_fail(__FILE__, __LINE__, "%s: fw_model: the firmware's boot would %s: %s", ctx, fw_res.fatal ? "stop" : "change the volume", why);
		bad = 1;
	}
	bb_checks += 2;
	return bad;
}

env_mark_t env_mark(const env_t *e) {
	env_mark_t m = {e->ff.programs, e->ff.erases, e->ff.reads};
	return m;
}

long env_writes_since(const env_t *e, env_mark_t m) {
	return (e->ff.programs - m.programs) + (e->ff.erases - m.erases);
}

int env_rules_ok(env_t *e, const char *ctx) {
	int ok = 1;
	if (e->ff.sim.failed) {
		bb_fail(__FILE__, __LINE__, "%s: the flash's rules broken: %s", ctx, e->ff.sim.why);
		e->ff.sim.failed = 0;
		ok = 0;
	}
	if (e->ff.d3_hazards) {
		bb_fail(__FILE__, __LINE__, "%s: D3 hazard: a directory entry of id 0 under a live hash at 0x%x (%ld times)", ctx, e->ff.d3_where,
		        e->ff.d3_hazards);
		e->ff.d3_hazards = 0;
		ok = 0;
	}
	bb_checks++;
	return ok;
}

int env_remount_check(env_t *e, const char *ctx) {
	view_t a, b;
	char why[300];
	int bad = 0, rc;
	env_mark_t m;
	view_init(&a);
	view_init(&b);
	view_from_driver(&e->ram->vol, &a);
	rc = env_unmount(e);
	if (rc) {
		bb_fail(__FILE__, __LINE__, "%s: unmount: %s", ctx, bb_err(rc));
		bad = 1;
	}
	m = env_mark(e);
	rc = env_mount(e, 0);
	if (rc) {
		bb_fail(__FILE__, __LINE__, "%s: mount after a clean unmount: %s", ctx, bb_err(rc));
		bad = 1;
		goto out;
	}
	/* With orphans allowed (a refused write left them), the mount may mend them. */
	if ((env_writes_since(e, m) && !e->fsck_orphans_ok) || e->ram->vol.repairs || (e->ram->vol.mended && !e->fsck_orphans_ok) ||
	    e->ram->vol.readonly) {
		bb_fail(__FILE__, __LINE__, "%s: a mount after a clean unmount wrote %ld ops, repairs %u mended %u readonly %d", ctx,
		        env_writes_since(e, m), e->ram->vol.repairs, e->ram->vol.mended, e->ram->vol.readonly);
		bad = 1;
	}
	view_from_driver(&e->ram->vol, &b);
	if (b.err) {
		bb_fail(__FILE__, __LINE__, "%s: walk after remount: %s", ctx, b.why);
		bad = 1;
	}
	if (view_diff(&a, &b, why, sizeof(why))) {
		bb_fail(__FILE__, __LINE__, "%s: remount changed the view: %s", ctx, why);
		bad = 1;
	}
	bb_checks += 3;
out:
	view_free(&a);
	view_free(&b);
	return bad;
}

int env_put(env_t *e, const char *path, const uint8_t *data, uint32_t size) {
	sieffs_file_t *f = &e->ram->files[ENV_FILES - 1];
	int rc = sieffs_open(&e->ram->vol, path, SIEFFS_O_WRONLY | SIEFFS_O_CREAT | SIEFFS_O_TRUNC, e->ram->pieces[ENV_FILES - 1], f);
	if (rc)
		return rc;
	if (size) {
		rc = sieffs_write(f, data, size);
		if (rc != (int)size) {
			sieffs_close(f);
			return rc < 0 ? rc : -100;
		}
	}
	return sieffs_close(f);
}

int env_rules_ok_quiet(env_t *e, char *why, size_t n) {
	if (e->ff.sim.failed) {
		snprintf(why, n, "the flash's rules broken: %s", e->ff.sim.why);
		e->ff.sim.failed = 0;
		return 0;
	}
	if (e->ff.d3_hazards) {
		snprintf(why, n, "D3 hazard: a directory entry of id 0 under a live hash at 0x%x", e->ff.d3_where);
		e->ff.d3_hazards = 0;
		return 0;
	}
	return 1;
}

int env_image_problem(env_t *e, char *why, size_t n, view_t *fsck_view) {
	fsck_opts_t o = env_fsck_opts(e);
	fsck_report_t rep;
	int clean;
	char fw[400];
	if (fsck_image(e->ff.sim.data, &o, &rep, fsck_view)) {
		snprintf(why, n, "fsck: %d errors, first: %s", rep.errors, rep.msg[0]);
		if (bb_env_int("BB_VERBOSE", 0))
			for (int i = 0; i < rep.errors && i < 8; i++)
				fprintf(stderr, "    fsck: %s\n", rep.msg[i]);
		return 1;
	}
	if (env_fw(e, &clean, fw, sizeof(fw)) || (!clean && !e->fsck_incomplete_ok)) {
		snprintf(why, n, "fw_model: %s", fw);
		return 1;
	}
	if (e->ff.sim.failed) {
		snprintf(why, n, "flash rules broken: %s", e->ff.sim.why);
		return 1;
	}
	return 0;
}
