/* SPDX-License-Identifier: MIT */
/* Disposable, word-programmed NOR. Exercise the public API, then interrupt
 * each operation of a rename: a read-only mount shows the move as done or
 * not done without a write, and a writable one completes it. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "phones.h"
#include <string.h>
#include "nor_sim.h"
#include "sieffs_internal.h"

enum { BS = 16384, NB = 6 };
static nor_sim_t sim;
static sieffs_volume_t v;
static uint32_t keys[1024], vals[1024];
static sieffs_block_t blocks[1100];
static uint8_t scratch[8192], piece[2048];
static sieffs_config_t cfg = {
	.layout = SIEFFS_LAYOUT_SGOLD, .name = "FFS", .sgold_write = 1,
	.index = {.keys = keys, .vals = vals, .n = 1024}, .blocks = blocks,
	.scratch = scratch, .scratch_size = sizeof(scratch)
};

static void reopen(void) {
	assert(!sieffs_unmount(&v));
	long ops = sim.ops;
	assert(!sieffs_mount(&v, &sim.flash, &cfg));
	assert(!v.readonly && sim.ops == ops && !sim.failed);
}

static void put(const char *path, const void *buf, unsigned n) {
	sieffs_file_t f;
	assert(!sieffs_open(&v, path, SIEFFS_O_RDWR | SIEFFS_O_CREAT | SIEFFS_O_TRUNC, piece, &f));
	assert(sieffs_write(&f, buf, n) == (int)n);
	assert(!sieffs_close(&f));
}

static void check(const char *path, const void *buf, unsigned n) {
	sieffs_file_t f;
	uint8_t got[8192];
	assert(!sieffs_open(&v, path, 0, NULL, &f));
	assert(sieffs_read(&f, got, sizeof(got)) == (int)n && !memcmp(buf, got, n));
	for (uint32_t pos = 0, off, len; pos < n; pos += len) {
		if (v.cfg.readonly) {
			assert(sieffs_extent(&f, pos, &off, &len) == SIEFFS_ERR_INVAL);
			break;
		}
		assert(!sieffs_extent(&f, pos, &off, &len) && len && len <= n - pos);
		assert(off < sim.size && !memcmp((const uint8_t *)buf + pos, sim.data + off, len));
	}
	assert(!sieffs_close(&f));
}

static void cuts(const char *dest, unsigned off) {
	uint8_t *saved = malloc(sim.size);
	assert(saved);
	sieffs_stat_t st;
	sieffs_hdr_t h;
	uint32_t d;
	assert(!sg_lookup(&v, "keep", &h, &d));
	memcpy(saved, sim.data, sim.size);
	int prepared = 0, active = 0, projected = 0;
	long ops = sim.ops;
	assert(!sieffs_rename(&v, "keep", dest));
	long count = sim.ops - ops;
	rec_loc_t loc;
	uint8_t journal[80];
	assert(!st_locate(&v, 1, &loc) && !st_read_record(&v, &loc, 0, journal, 80));
	if (off == 76) {
		for (unsigned i = 0; i < 80; i++)
			assert(journal[i] == 0xff);
	} else {
		assert(journal[off] == 0 && journal[off + 1] == 0x0b);
	}
	for (long cut = 0; cut <= count; cut++) {
		memcpy(sim.data, saved, sim.size);
		assert(!sieffs_mount(&v, &sim.flash, &cfg) && !v.readonly);
		sim_cut(&sim, sim.ops + cut);
		int r = sieffs_rename(&v, "keep", dest);
		assert((cut == count) == !r);
		sim_cut(&sim, -1);
		ops = sim.ops;
		if (r) {
			assert(v.readonly && sieffs_format(&v) == SIEFFS_ERR_ROFS);
			assert(ops == sim.ops);
		}
		cfg.readonly = 1;
		assert(!sieffs_mount(&v, &sim.flash, &cfg) && v.readonly);
		cfg.readonly = 0;
		assert(!st_locate(&v, 1, &loc) && !st_read_record(&v, &loc, 0, journal, 80));
		int old = !sieffs_stat(&v, "keep", &st), pending = 0;
		assert(old != !sieffs_stat(&v, dest, &st));
		check(old ? "keep" : dest, "contents", 8);
		if (journal[off + 1] == 0x0b && journal[off]) {
			assert((journal[off + 2] | journal[off + 3] << 8) == (int)h.id);
			pending = 1;
			if (journal[off] == 0xff) {
				assert(old && !v.replay.child);
				prepared++;
			} else {
				assert(journal[off] == 0x55);
				active++;
				projected += v.replay.child == h.id;
			}
		}
		assert(sieffs_format(&v) == SIEFFS_ERR_ROFS);
		assert(sieffs_mkdir(&v, "z") == SIEFFS_ERR_ROFS && ops == sim.ops && !sim.failed);
		assert(!sieffs_mount(&v, &sim.flash, &cfg) && !v.readonly && !sim.failed);
		assert(!pending || (v.mended && sim.ops > ops));
		assert(!st_locate(&v, 1, &loc) && !st_read_record(&v, &loc, 0, journal, 80));
		assert(!journal[off] || journal[off + 1] == 0xff);
		assert(old == !sieffs_stat(&v, "keep", &st) && old != !sieffs_stat(&v, dest, &st));
		check(old ? "keep" : dest, "contents", 8);
		reopen();
	}
	assert(prepared && active && projected);
	memcpy(sim.data, saved, sim.size);
	free(saved);
	reopen();
	printf("SGOLD %u-byte pieces, %ld move cut points passed\n", cfg.chunk_size, count + 1);
}

static void refuse(void) {
	long ops = sim.ops;
	assert(!sieffs_mount(&v, &sim.flash, &cfg) && v.readonly);
	assert(sieffs_format(&v) == SIEFFS_ERR_ROFS);
	assert(sieffs_mkdir(&v, "z") == SIEFFS_ERR_ROFS);
	assert(sim.ops == ops);
}

static void check_name(const char *text, const char *expected, uint16_t hash) {
	sieffs_name_t name;
	uint8_t encoded[129];
	assert(!nm_from_utf8(text, &name));
	assert(sg_encode(&name, encoded) == (int)strlen(expected) + 1);
	assert(!memcmp(encoded, expected, strlen(expected) + 1));
	assert(sg_stored_hash(encoded) == hash);
}

/* Only a complete empty slot can host the read-only view of a pending
 * rename. A bad hash on an otherwise free slot must remain visible to
 * the tree check even if it is the first slot in the directory. */
static void pending_slot(unsigned bs) {
	sieffs_hdr_t h;
	rec_loc_t loc;
	uint32_t data, slot;
	sieffs_name_t name;
	assert(!nm_from_utf8("keep", &name));
	assert(sg_find(&v, 6, ID_NONE, &name, &data, &slot, &h, NULL) == 1);
	assert(!st_locate(&v, data, &loc));
	uint8_t *entry = sim.data + loc.block * bs + loc.data + slot * 4;
	assert(!st_locate(&v, 1, &loc));
	uint8_t *op = sim.data + loc.block * bs + loc.data;
	uint8_t *saved = malloc(sim.size), *left = malloc(sim.size);
	assert(saved && left);
	memcpy(saved, sim.data, sim.size);
	memcpy(op, (uint8_t[]){0x55, 0x0b, (uint8_t)h.id, (uint8_t)(h.id >> 8)}, 4);
	for (unsigned k = 0; k < 2; ++k) {
		memset(entry, k ? 0xff : 0, 4);
		memcpy(left, sim.data, sim.size);
		for (unsigned i = 0; i < 2; ++i) {
			sieffs_stat_t st;
			long ops = sim.ops;
			entry[2] ^= 1;
			cfg.readonly = i;
			assert(!sieffs_mount(&v, &sim.flash, &cfg) && v.readonly && !v.replay.child);
			assert(sieffs_stat(&v, "keep", &st) == SIEFFS_ERR_NOENT);
			assert(sieffs_format(&v) == SIEFFS_ERR_ROFS && sim.ops == ops);
			entry[2] ^= 1;
			assert(!sieffs_mount(&v, &sim.flash, &cfg) && v.readonly == i);
			assert(i ? v.replay.child == h.id && sim.ops == ops : v.mended && !op[0]);
			check("keep", "contents", 8);
			cfg.readonly = 0;
			memcpy(sim.data, left, sim.size);
		}
	}
	memcpy(sim.data, saved, sim.size);
	free(saved);
	free(left);
	reopen();
}

static uint8_t *raw(unsigned bs, uint32_t id) {
	rec_loc_t loc;
	assert(!st_locate(&v, id, &loc));
	return sim.data + loc.block * bs + loc.data;
}

static uint32_t unlist(unsigned bs, const char *path) {
	sieffs_hdr_t h;
	uint32_t data;
	assert(!sg_lookup(&v, path, &h, &data));
	sieffs_hdr_t parent;
	assert(!sg_hdr_read(&v, h.parent, &parent));
	for (uint32_t id = parent.id;;) {
		uint8_t *entries = raw(bs, id + 1);
		for (unsigned k = 0; k < 32; k++) {
			if ((entries[k * 4] | entries[k * 4 + 1] << 8) == (int)h.id) {
				memset(entries + k * 4, 0, 4);
				return h.id;
			}
		}
		uint32_t prev, next;
		if (id == parent.id)
			next = parent.next;
		else
			assert(!sg_part_read(&v, id, &prev, &next));
		id = next;
	}
}

/* What a stock phone's stopped deletion of several files leaves: the volume stays writable, whole
 * files are kept, and the parts of one whose header is gone are deleted. */
static void lost(unsigned bs) {
	uint8_t buf[8192];
	sieffs_stat_t st;
	sieffs_hdr_t h;
	rec_loc_t loc;
	uint32_t data;
	unsigned n = cfg.chunk_size * 2 + 9;
	memset(buf, 0x5a, sizeof(buf));
	uint8_t *saved = malloc(sim.size);
	assert(saved);
	memcpy(saved, sim.data, sim.size);
	assert(!sieffs_mkdir(&v, "lost"));
	put("lost/half", buf, n);
	put("lost/one", buf, n);
	put("lost/two", buf, n);
	put("lost/empty", "", 0);
	uint32_t half = unlist(bs, "lost/half"), one = unlist(bs, "lost/one");
	assert(!sg_hdr_read(&v, half, &h));
	uint32_t tail = h.next;
	assert(!st_locate(&v, half, &loc) && !st_delete_record(&v, &loc));
	/* One whole file: what one stopped deletion leaves. */
	uint8_t *left = malloc(sim.size);
	assert(left);
	memcpy(left, sim.data, sim.size);
	assert(!sieffs_mount(&v, &sim.flash, &cfg) && !v.readonly && v.mended);
	assert(st_locate(&v, one, &loc) == SIEFFS_ERR_NOENT);
	memcpy(sim.data, left, sim.size);
	uint32_t keys_of[3] = {one};
	cfg.readonly = 1;
	assert(!sieffs_mount(&v, &sim.flash, &cfg));
	cfg.readonly = 0;
	keys_of[1] = unlist(bs, "lost/two");
	keys_of[2] = unlist(bs, "lost/empty");
	memcpy(left, sim.data, sim.size);
	for (long cut = 0;; cut++) {
		memcpy(sim.data, left, sim.size);
		sim_cut(&sim, sim.ops + cut);
		int r = sieffs_mount(&v, &sim.flash, &cfg), whole = !r && !v.readonly;
		sim_cut(&sim, -1);
		assert(!sieffs_mount(&v, &sim.flash, &cfg) && !v.readonly);
		assert(st_locate(&v, tail, &loc) == SIEFFS_ERR_NOENT);
		assert(st_locate(&v, half + 1, &loc) == SIEFFS_ERR_NOENT);
		for (unsigned i = 0; i < 3; i++)
			assert(!sg_hdr_read(&v, keys_of[i], &h) && h.size == (i == 2 ? 0 : n));
		reopen();
		if (whole)
			break;
	}
	/* Work beside them, then an ordinary cut deletion and a cut append. */
	put("lost/new", buf, n);
	cuts("x/moved", 0);
	assert(!sieffs_unlink(&v, "lost/new"));
	assert(!sieffs_rmdir(&v, "lost"));
	put("tail", buf, cfg.chunk_size);
	assert(!sg_lookup(&v, "tail", &h, &data));
	put("other", buf, n);
	reopen();
	check("tail", buf, cfg.chunk_size);
	for (unsigned i = 0; i < 3; i++)
		assert(!sg_hdr_read(&v, keys_of[i], &h));
	assert(sieffs_stat(&v, "lost/one", &st) == SIEFFS_ERR_NOENT);

	/* A directory that lost its tail: the files in it are not leftovers. */
	memcpy(sim.data, saved, sim.size);
	assert(!sieffs_mount(&v, &sim.flash, &cfg));
	assert(!sieffs_mkdir(&v, "long"));
	for (unsigned i = 0; i < 36; i++) {
		char path[16];
		snprintf(path, sizeof(path), "long/%u", i);
		put(path, "", 0);
	}
	assert(!sg_lookup(&v, "long", &h, &data) && h.next != 0xffff);
	memset(raw(bs, h.id) + 14, 0xff, 2);
	refuse();
	memcpy(sim.data, saved, sim.size);
	free(left);
	free(saved);
	reopen();
}

static void run(unsigned chunk, unsigned bs, unsigned nb) {
	sim_init(&sim, bs, nb, 0);
	cfg.chunk_size = chunk;
	assert(!sieffs_mount(&v, &sim.flash, &cfg) && !sieffs_formatted(&v));
	assert(!sieffs_format(&v));
	reopen();
	assert(!sieffs_mkdir(&v, "x"));
	put("keep", "contents", 8);
	sieffs_dir_t dir;
	sieffs_dirent_t entry;
	assert(!sieffs_mkdir(&v, "temp"));
	assert(!sieffs_opendir(&v, "temp", &dir));
	put("temp/new", "123", 3);
	assert(sieffs_readdir(&dir, &entry) == 1 && !strcmp(entry.name, "new"));
	assert(!sieffs_unlink(&v, "temp/new"));
	assert(!sieffs_rmdir(&v, "temp"));
	assert(sieffs_readdir(&dir, &entry) == SIEFFS_ERR_NOENT);
	assert(!sieffs_closedir(&dir));
	char too_long[131];
	memset(too_long, 'x', 130);
	too_long[130] = 0;
	assert(sieffs_mkdir(&v, too_long) == SIEFFS_ERR_NAMETOOLONG);
	reopen();
	cuts("x/moved", 0);
	if (nb == NB) {
		lost(bs);
		pending_slot(bs);
		cuts("renamed", 0);
		for (unsigned i = 0; i < 19; i++)
			assert(!sieffs_rename(&v, i & 1 ? "X" : "x", i & 1 ? "x" : "X"));
		cuts("x/moved", 76);
		assert(!sieffs_rename(&v, "X", "x"));
		reopen();
	}

	rec_loc_t loc;
	assert(!st_locate(&v, 1, &loc));
	uint8_t *journal = sim.data + loc.block * bs + loc.data;
	journal[0] = 0x33;
	refuse();
	journal[0] = 0;
	journal[1] = 4;
	journal[2] = 12;
	journal[3] = 0;
	reopen();
	journal[5] = 0;
	refuse();
	journal[5] = 0xff;
	/* A prepared move whose program stopped after the high byte of its id. */
	journal[7] = 0;
	assert(!sieffs_mount(&v, &sim.flash, &cfg) && !v.readonly && v.mended);
	assert(!st_locate(&v, 1, &loc));
	journal = sim.data + loc.block * bs + loc.data;
	reopen();
	cfg.readonly = 1;
	refuse();
	cfg.readonly = 0;
	cfg.sgold_write = 0;
	refuse();
	cfg.sgold_write = 1;
	reopen();
	assert(!st_locate(&v, 7, &loc));
	uint8_t *entries = sim.data + loc.block * bs + loc.data;
	entries[2] ^= 1;
	refuse();
	entries[2] ^= 1;
	reopen();

	uint8_t buf[8192];
	for (unsigned i = 0; i < sizeof(buf); i++)
		buf[i] = (uint8_t)(i * 11 + i / chunk);
	unsigned n = chunk * 3 + 17;
	put("x/Файл", buf, n);
	reopen();
	check("x/Файл", buf, n);
	/* A stock S66 can put a trailing NUL on a non-header part.
	 * Grow and truncate through that padded link without losing it. */
	sieffs_hdr_t h;
	uint32_t data;
	assert(!sg_lookup(&v, "x/Файл", &h, &data));
	assert(!st_locate(&v, h.next, &loc) && loc.size == 16);
	uint8_t padded[17] = {0};
	assert(!st_read_record(&v, &loc, 0, padded, 16));
	assert(!st_write_record(&v, h.next, padded, sizeof(padded)));
	reopen();
	check("x/Файл", buf, n);
	sieffs_file_t f, reader;
	assert(!sieffs_open(&v, "x/Файл", 0, NULL, &reader));
	assert(!sieffs_open(&v, "x/Файл", SIEFFS_O_RDWR, piece, &f));
	assert(sieffs_seek(&f, chunk - 1, SIEFFS_SEEK_SET) >= 0);
	assert(sieffs_write(&f, "abc", 3) == 3);
	memcpy(buf + chunk - 1, "abc", 3);
	assert(!sieffs_flush(&f));
	check("x/Файл", buf, n);
	n = chunk + 5;
	assert(!sieffs_truncate(&f, n));
	assert(sieffs_seek(&reader, 0, SIEFFS_SEEK_END) == (int)n);
	assert(!sieffs_close(&reader));
	assert(!sieffs_close(&f));
	reopen();
	check("x/Файл", buf, n);
	assert(!st_locate(&v, h.next, &loc) && loc.size == 17);
	assert(!sieffs_rename(&v, "x/Файл", "x/test"));
	assert(!sieffs_rename(&v, "x/test", "x/Test"));
	assert(!sieffs_set_time(&v, "x/test", 123));
	assert(!sieffs_set_attr(&v, "x/test", 2));
	reopen();
	sieffs_stat_t st;
	assert(!sieffs_stat(&v, "X/TEST", &st) && st.time == 123 && st.attributes == 2);
	for (unsigned i = 0; i < 68; i++) {
		char path[16];
		snprintf(path, sizeof(path), "x/item%u", i);
		put(path, "", 0);
		if (nb == NB && i == 30)
			cuts("x/moved", 16);
	}
	reopen();
	assert(sieffs_rmdir(&v, "x") == SIEFFS_ERR_NOTEMPTY);
	assert(sieffs_rename(&v, "x", "x/sub") == SIEFFS_ERR_INVAL);
	assert(!sieffs_unlink(&v, "x/item3"));
	put("x/again", "", 0);
	assert(!sieffs_rename(&v, "x", "y"));
	reopen();
	check("y/item67", "", 0);
	check("y/test", buf, n);
	/* Exercise actual reclaim even on the largest SK65 volume. */
	unsigned rewrites = sim.size / n + 1;
	for (unsigned i = 0; i < 150 || i < rewrites; i++) {
		buf[0] = (uint8_t)i;
		put("y/test", buf, n);
	}
	assert(sim.erases > nb && !sim.failed);
	reopen();
	check("y/test", buf, n);
	check("keep", "contents", 8);
	assert(!sieffs_unmount(&v));
	sim_free(&sim);
}

int main(int argc, char **argv) {
	if (argc == 2 && !strcmp(argv[1], "phones")) {
		for (unsigned i = 0; i < PHONE_VOLUMES; i++) {
			const struct phone_volume *p = &phones[i];
			if (p->layout != SIEFFS_LAYOUT_SGOLD)
				continue;
			cfg.name = p->name;
			cfg.scan_first = p->first;
			printf("SGOLD write %s %s\n", p->phone, p->name);
			fflush(stdout);
			run(p->chunk, p->block_size, p->count);
		}
		return 0;
	}
	/* Hashes also checked against the independent node-sie-ffs reader.
	 * A UTF-8 prefix on Ärger.txt makes stock CX70 report Not found. */
	check_name("Ärger.txt", "\xc4rger.txt", 0x25bf);
	check_name("€.txt", "\x80.txt", 0xc8a8);
	check_name("файл.txt", "\x1f" "файл.txt", 0x1dfe);
	run(1024, BS, NB);
	run(2048, BS, NB);
	puts("SGOLD format, edits, reclamation, corruption and journal gates passed");
	return 0;
}
