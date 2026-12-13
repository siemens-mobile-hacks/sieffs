/* SPDX-License-Identifier: MIT */
/*
 * A volume under test: the fault flash, the volume, and every byte of memory the caller gives
 * the driver, at fixed addresses, so that the driver's whole state (flash and RAM) can be
 * snapshot and restored around one API call.
 */
#ifndef BB_ENV_H
#define BB_ENV_H

#include "ff.h"
#include "view.h"
#include "fsck.h"
#include "fw_model.h"

#define ENV_FILES 10
#define ENV_DIRS 3
#define ENV_PIECE (2 * 4096 + 64)
#define ENV_MAX_INDEX 8192
#define ENV_MAX_BLOCKS 1100

typedef struct env_cfg {
	const char *name;
	sieffs_layout_t layout;
	uint32_t block_size, nblocks, chunk_size, index_n, id_limit, scan_first;
	uint16_t wear_spread;
	int region_rules;       /* SIM_REGION_RULES on the EL71 layout */
} env_cfg_t;

typedef struct env_ram {
	sieffs_volume_t vol;
	sieffs_config_t cfg;
	uint32_t keys[ENV_MAX_INDEX], vals[ENV_MAX_INDEX];
	sieffs_block_t blocks[ENV_MAX_BLOCKS];
	uint8_t scratch[16384];
	sieffs_file_t files[ENV_FILES];
	uint8_t pieces[ENV_FILES][ENV_PIECE];
	sieffs_dir_t dirs[ENV_DIRS];
	int mounted;
} env_ram_t;

typedef struct env {
	env_cfg_t c;
	ff_t ff;
	env_ram_t *ram;          /* heap, fixed while the env lives */
	env_ram_t *ram_snap[2];
	ff_snap_t flash_snap[2];
	int fsck_cut;            /* the image went through a cut: fsck_opts_t.cut */
	int fsck_orphans_ok;     /* fsck_opts_t.orphans_ok */
	int fsck_torn_ok;        /* fsck_opts_t.torn_ok */
	int fsck_incomplete_ok;  /* fsck_opts_t.incomplete_ok */
} env_t;

void env_init(env_t *e, const env_cfg_t *c);
void env_free(env_t *e);
/* A small default configuration for a layout. */
env_cfg_t env_default(sieffs_layout_t layout);

/* Mounts over memory filled with 0xA5 garbage. */
int env_mount(env_t *e, int readonly);
int env_unmount(env_t *e);
/* mount + format + check it is formatted. */
int env_format_fresh(env_t *e);

/* Two slots of the whole state, RAM and flash. */
void env_snap(env_t *e, int slot);
void env_restore(env_t *e, int slot);

fsck_opts_t env_fsck_opts(const env_t *e);
/* fsck (not raw) and fw_model over the current image; returns 0 when clean, reports with ctx. */
int env_check_image(env_t *e, const char *ctx, view_t *fsck_view);
/* The same, quiet: 0 when clean, else 1 and the first problem in why. */
int env_image_problem(env_t *e, char *why, size_t n, view_t *fsck_view);
/* fw_model over the current image: 0 when the firmware would boot (no W5 stop); *clean says
 * whether its boot would change nothing. */
int env_fw(env_t *e, int *clean, char *why, size_t n);
/* The result of the last env_fw. */
const fw_result_t *env_fw_last(void);

/* Unmounts, mounts again: checks the second mount writes nothing and repairs nothing, the view
 * is the same; leaves the volume mounted. Returns 0 when all held. */
int env_remount_check(env_t *e, const char *ctx);

/* Ops on the flash since a mark. */
typedef struct env_mark {
	long programs, erases, reads;
} env_mark_t;
env_mark_t env_mark(const env_t *e);
long env_writes_since(const env_t *e, env_mark_t m);

/* Sim rule breaks (NOR, regions) and D3 hazards since the env was made: checked and reset. */
int env_rules_ok(env_t *e, const char *ctx);
int env_rules_ok_quiet(env_t *e, char *why, size_t n);

/* A file written whole through the API. */
int env_put(env_t *e, const char *path, const uint8_t *data, uint32_t size);

#endif
