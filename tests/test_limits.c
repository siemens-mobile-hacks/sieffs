/* SPDX-License-Identifier: MIT */
/* Runs as three separate programs so the public structs always match the library. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nor_sim.h"
#include "sieffs_internal.h"

static sieffs_volume_t vol;
static nor_sim_t sim;
static uint32_t keys[4096], vals[4096];
static sieffs_block_t blocks[8];
static uint8_t scratch[SCRATCH_SIZE], piece[2048], data[5000], copy[5000];
static sieffs_config_t cfg = {
	.name = "FFS_0", .chunk_size = sizeof(piece), .id_limit = 0xc400,
	.index = {keys, vals, 4096}, .blocks = blocks,
	.scratch = scratch, .scratch_size = sizeof(scratch)
};

static void remount(void) {
	assert(!sieffs_unmount(&vol));
	long before = sim.ops;
	assert(!sieffs_mount(&vol, &sim.flash, &cfg));
	assert(!vol.readonly && !vol.repairs && !vol.mended && before == sim.ops);
}

static void check_file(const char *path) {
	sieffs_file_t f;
	sieffs_stat_t st;
	assert(!sieffs_stat(&vol, path, &st));
	assert(!strcmp(st.name, path + 1) && st.size == sizeof(data));
	assert(!sieffs_open(&vol, path, SIEFFS_O_RDONLY, NULL, &f));
	assert(sieffs_read(&f, copy, sizeof(copy)) == (int)sizeof(copy));
	assert(!memcmp(data, copy, sizeof(copy)));
	assert(!sieffs_close(&f));
}

static void grow(const char *path) {
	sieffs_file_t f;
	assert(!sieffs_open(&vol, path, SIEFFS_O_CREAT | SIEFFS_O_EXCL | SIEFFS_O_WRONLY, piece, &f));
	assert(sieffs_write(&f, data, 64) == 64);
	assert(!sieffs_close(&f));
	/* The first link must be added to an already published header. */
	assert(!sieffs_open(&vol, path, SIEFFS_O_WRONLY, piece, &f));
	assert(sieffs_seek(&f, 64, SIEFFS_SEEK_SET) == 64);
	assert(sieffs_write(&f, data + 64, sizeof(data) - 64) == (int)sizeof(data) - 64);
	assert(!sieffs_close(&f));
	remount();
	check_file(path);
}

static void relocate(const char *path) {
	sieffs_hdr_t h;
	rec_loc_t old, fresh;
	path_t p;
	assert(!resolve(&vol, path, &p));
	assert(!lookup(&vol, &p, &h, NULL, NULL, NULL));
	assert(!st_locate(&vol, h.id, &old));
	assert(old.size == HDR_SIZE + 2 * strlen(path + 1));
	assert(sieffs_gc(&vol, 0) > 0);
	assert(!st_locate(&vol, h.id, &fresh) && fresh.block != old.block);
	remount();
	check_file(path);
}

static void exercise(char *path) {
	sieffs_stat_t st;
	sieffs_dir_t dir;
	sieffs_dirent_t ent;
	assert(!sieffs_opendir(&vol, "/", &dir));
	assert(sieffs_readdir(&dir, &ent) == 1 && !strcmp(ent.name, path + 1));
	assert(!sieffs_readdir(&dir, &ent));
	assert(!sieffs_closedir(&dir));
	assert(!sieffs_rename(&vol, path, "/tmp"));
	assert(!sieffs_rename(&vol, "/tmp", path));
	remount();
	check_file(path);
	assert(!sieffs_unlink(&vol, path));
	assert(!sieffs_mkdir(&vol, path));
	char child[SIEFFS_PATH_MAX];
	for (unsigned i = 0; i < 34; i++) {
		int n = snprintf(child, sizeof(child), "%s/%u", path, i);
		assert(n > 0 && n < (int)sizeof(child));
		assert(!sieffs_mkdir(&vol, child));
	}
	remount();
	assert(!sieffs_stat(&vol, child, &st) && (st.attributes & SIEFFS_ATTR_DIR));
	/* A pair takes two UTF-16 units. The limit counts neither glyphs nor bytes. */
	strcpy(path, "/");
	for (unsigned i = 0; i < SIEFFS_NAME_MAX / 2; i++)
		strcat(path, "\xF0\x9F\x98\x80");
	if (SIEFFS_NAME_MAX & 1)
		strcat(path, "a");
	assert(!sieffs_mkdir(&vol, path));
	strcat(path, "b");
	long before = sim.ops;
	assert(sieffs_mkdir(&vol, path) == SIEFFS_ERR_NAMETOOLONG);
	assert(sim.ops == before);
	/* Construct real components up to the last byte before the NUL. */
	size_t used = 0;
	while (used < SIEFFS_PATH_MAX - 1) {
		unsigned left = SIEFFS_PATH_MAX - 1 - used;
		unsigned len = left <= SIEFFS_NAME_MAX + 1 ? left - 1 : SIEFFS_NAME_MAX / 2;
		path[used++] = '/';
		memset(path + used, 'p', len);
		used += len;
		path[used] = 0;
		assert(!sieffs_mkdir(&vol, path));
	}
	remount();
	assert(!sieffs_stat(&vol, path, &st));
	strcat(path, "q");
	assert(sieffs_stat(&vol, path, &st) == SIEFFS_ERR_NAMETOOLONG);
}

int main(int argc, char **argv) {
	assert(argc == 5);
	cfg.layout = atoi(argv[1]) ? SIEFFS_LAYOUT_SGOLD2 : SIEFFS_LAYOUT_ELKA;
	unsigned len = (unsigned)atoi(argv[2]);
	assert(len && len <= 256);
	char path[1026] = "/";
	memset(path + 1, 'x', len);
	path[len + 1] = 0;
	for (size_t i = 0; i < sizeof(data); i++)
		data[i] = (uint8_t)i;
	sim_init(&sim, 0x40000, 8, SIM_STRICT | (cfg.layout == SIEFFS_LAYOUT_ELKA ? SIM_REGION_RULES : 0));
	if (!strcmp(argv[3], "create")) {
		assert(!sieffs_mount(&vol, &sim.flash, &cfg));
		assert(!sieffs_format(&vol));
		/* Two maximum headers, four parts and one directory replacement. */
		uint32_t reserve = cfg.layout == SIEFFS_LAYOUT_ELKA ?
		        (SIEFFS_NAME_MAX == 64 ? 960 : SIEFFS_NAME_MAX == 126 ? 1472 : 2368) :
		        (SIEFFS_NAME_MAX == 64 ? 456 : SIEFFS_NAME_MAX == 126 ? 704 : 1224);
		reserve += cfg.layout == SIEFFS_LAYOUT_ELKA ? 544 : 272;
		assert(vol.capacity_usable - st_data_limit(&vol) == reserve);
		grow(path);
		relocate(path);
		assert(!sim_save(&sim, argv[4]));
		if (len == SIEFFS_NAME_MAX)
			exercise(path);
	} else {
		assert(!sim_load(&sim, argv[4]));
		for (int ro = 0; ro <= 1; ro++) {
			cfg.readonly = ro;
			int r = sieffs_mount(&vol, &sim.flash, &cfg);
			if (len > SIEFFS_NAME_MAX) {
				assert(r == SIEFFS_ERR_NAMETOOLONG && !vol.flash);
				assert(sieffs_format(&vol) == SIEFFS_ERR_INVAL);
			} else {
				assert(!r && vol.readonly == ro);
				check_file(path);
			}
			assert(!sim.ops && !sieffs_unmount(&vol));
		}
	}
	assert(!sieffs_unmount(&vol) && !sim.failed);
	sim_free(&sim);
	return 0;
}
