/* SPDX-License-Identifier: MIT */
/* Independent SGOLD image, generated entirely in memory. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "nor_sim.h"

#define BS 131072u
#define END 0xffff
static nor_sim_t sim;
static uint32_t front = 16, back = BS;

static void half(uint8_t *p, uint32_t n) {
	p[0] = (uint8_t)n;
	p[1] = (uint8_t)(n >> 8);
}

static void word(uint8_t *p, uint32_t n) {
	half(p, n);
	half(p + 2, n >> 16);
}

static uint8_t *record(uint32_t id, uint32_t len) {
	uint8_t *p = sim.data + front;
	back -= 16;
	uint8_t *slot = sim.data + back;
	word(slot, 0xffffffc0);
	word(slot + 4, id);
	word(slot + 8, len);
	word(slot + 12, front);
	front += len;
	return p;
}

static uint8_t *part(uint32_t id, uint32_t prev, uint32_t next, const char *name) {
	uint32_t n = name ? (uint32_t)strlen(name) + 1 : 0;
	uint8_t *p = record(id, 16 + n);
	half(p, id);
	half(p + 2, 6);
	half(p + 8, id + 1);
	half(p + 10, id == 6 ? 0x8010 : 0);
	half(p + 12, prev);
	half(p + 14, next);
	if (n)
		memcpy(p + 16, name, n);
	return p;
}

int main(void) {
	static sieffs_volume_t vol;
	static uint32_t keys[256], vals[256];
	static sieffs_block_t blocks[2];
	static uint8_t scratch[16384];
	sieffs_config_t cfg = {
		.layout = SIEFFS_LAYOUT_SGOLD, .name = "FFS", .chunk_size = 1024,
		.index = {.keys = keys, .vals = vals, .n = 256}, .blocks = blocks,
		.scratch = scratch, .scratch_size = sizeof(scratch)
	};
	sim_init(&sim, BS, 2, 0);
	for (unsigned i = 0; i < 2; i++) {
		uint8_t *p = sim.data + BS * i;
		memcpy(p, "FFS\0\0\0\0\0", 8);
		word(p + 8, 0);
		word(p + 12, 0xfffffff0);
	}
	uint8_t *config = record(0, 16);
	uint16_t fields[] = {0x300, 1024, 32, 128, 16, 80, 128, 0x760};
	for (unsigned i = 0; i < 8; i++)
		half(config + 2 * i, fields[i]);
	part(6, END, 10, "/");
	uint8_t *first = record(7, 128);
	half(first, 0);
	half(first + 4, 12);
	part(10, 6, END, NULL);
	uint8_t *second = record(11, 128);
	half(second, 16);
	half(second + 4, 18);
	part(12, END, 14, "Mix");
	memset(record(13, 1024), 'a', 1024);
	uint8_t *tail = part(14, 12, END, NULL);
	memcpy(record(15, 3), "end", 3);
	part(16, END, END, "\x1f" "Файл");
	part(18, END, END, "caf\xe9");
	sieffs_file_t f;
	sieffs_stat_t st;
	sieffs_dir_t d;
	sieffs_dirent_t e;
	uint8_t buf[8];
	assert(!sieffs_mount(&vol, &sim.flash, &cfg));
	assert(vol.readonly && sieffs_formatted(&vol));
	assert(!sieffs_opendir(&vol, "/", &d));
	assert(sieffs_readdir(&d, &e) == 1 && !strcmp(e.name, "Mix") && e.size == 1027);
	assert(sieffs_readdir(&d, &e) == 1 && !strcmp(e.name, "Файл") && !e.size);
	assert(sieffs_readdir(&d, &e) == 1 && !strcmp(e.name, "café"));
	assert(!sieffs_readdir(&d, &e));
	assert(!sieffs_closedir(&d));
	assert(!sieffs_stat(&vol, "Файл", &st) && !st.size);
	assert(!sieffs_open(&vol, "/mix", SIEFFS_O_RDONLY, NULL, &f));
	assert(sieffs_seek(&f, -5, SIEFFS_SEEK_END) >= 0);
	assert(sieffs_read(&f, buf, sizeof(buf)) == 5 && !memcmp(buf, "aaend", 5));
	assert(sieffs_read(&f, buf, 1) == 0);
	assert(sieffs_seek(&f, 0, SIEFFS_SEEK_SET) >= 0);
	assert(sieffs_read(&f, buf, 2) == 2 && !memcmp(buf, "aa", 2));
	assert(!sieffs_close(&f));
	assert(sieffs_open(&vol, "Mix", SIEFFS_O_WRONLY, NULL, &f) == SIEFFS_ERR_ROFS);
	assert(sieffs_unlink(&vol, "Mix") == SIEFFS_ERR_ROFS);
	assert(sieffs_mkdir(&vol, "abc") == SIEFFS_ERR_ROFS);
	assert(sieffs_set_time(&vol, "Mix", 1) == SIEFFS_ERR_ROFS);
	assert(sieffs_rename(&vol, "Mix", "abc") == SIEFFS_ERR_ROFS);
	assert(sieffs_format(&vol) == SIEFFS_ERR_ROFS);
	assert(!sieffs_unmount(&vol) && !sim.ops);
	sim.flash.program = NULL;
	sim.flash.erase = NULL;
	config[14] ^= 1;
	assert(sieffs_mount(&vol, &sim.flash, &cfg) == SIEFFS_ERR_INVAL);
	config[14] ^= 1;
	half(tail + 12, 8);
	assert(!sieffs_mount(&vol, &sim.flash, &cfg));
	assert(sieffs_stat(&vol, "Mix", &st) == SIEFFS_ERR_INVAL);
	half(tail + 12, 12);
	half(tail + 14, 14);
	assert(sieffs_stat(&vol, "Mix", &st) == SIEFFS_ERR_INVAL);
	word(sim.data + BS - 16, 0xfffffffc);
	assert(sieffs_mount(&vol, &sim.flash, &cfg) < 0 && !sim.ops);
	sim_free(&sim);
	puts("SGOLD read-only mount, search, seek, malformed records and write refusal passed");
	return 0;
}
