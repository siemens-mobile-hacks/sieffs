/* SPDX-License-Identifier: MIT */
/* An interrupted stock operation owns its object even between directory entries.
 * The stock EL71 v45 outcomes are recorded in doc/stock-journal.md, op 4. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "nor_sim.h"
#include "sieffs_internal.h"

static nor_sim_t nor;
static sieffs_volume_t vol;
static uint32_t keys[4096], vals[4096];
static sieffs_block_t blocks[8];
static uint8_t scratch[SCRATCH_SIZE], piece[2048];
static sieffs_config_t cfg = {
	.name = "FFS_0", .chunk_size = sizeof(piece), .id_limit = 0xc400,
	.index = { keys, vals, 4096 }, .blocks = blocks,
	.scratch = scratch, .scratch_size = sizeof(scratch)
};
static const char *const names[] = {"/d/old.txt", "/d/new.txt"};
static const char incoming[] = "/d/incoming.txt";
static const char original[] = "original file after reboot!";
static const char second[] = "second file\n";

static void mount_volume(void) {
	memset(&vol, 0, sizeof(vol));
	assert(!sieffs_mount(&vol, &nor.flash, &cfg));
}

static void put(const char *path, const char *bytes) {
	sieffs_file_t f;
	assert(!sieffs_open(&vol, path, SIEFFS_O_WRONLY | SIEFFS_O_CREAT | SIEFFS_O_EXCL, piece, &f));
	assert(sieffs_write(&f, bytes, strlen(bytes)) == (int)strlen(bytes));
	assert(!sieffs_close(&f));
}

static void verify_file(const char *path, const char *bytes) {
	sieffs_file_t f;
	char data[64];
	assert(!sieffs_open(&vol, path, SIEFFS_O_RDONLY, NULL, &f));
	assert(sieffs_read(&f, data, sizeof(data)) == (int)strlen(bytes));
	assert(!memcmp(data, bytes, strlen(bytes)));
	assert(!sieffs_close(&f));
}

static void get_record(uint32_t id, void *out, size_t n) {
	rec_loc_t loc;
	assert(!st_locate(&vol, id, &loc) && loc.size == n);
	assert(!st_read_record(&vol, &loc, 0, out, n));
}

static void setup(sieffs_layout_t layout) {
	cfg.layout = layout;
	cfg.readonly = 0;
	sim_init(&nor, 0x40000, 8, SIM_STRICT | (layout == SIEFFS_LAYOUT_ELKA ? SIM_REGION_RULES : 0));
	mount_volume();
	assert(!sieffs_format(&vol));
	assert(!sieffs_mkdir(&vol, "/d"));
	put(names[0], original);
	put(incoming, second);
}

/* Seed only the stock writes through the selected cut. An erased entry
 * after completed slots is the idle control. */
static uint32_t stage(unsigned slot, unsigned op, int after) {
	path_t p;
	sieffs_hdr_t h;
	uint32_t dir, index;
	uint8_t journal[160];
	assert(!resolve(&vol, names[0], &p));
	assert(!lookup(&vol, &p, &h, &dir, &index, NULL));
	memset(journal, 0xff, sizeof(journal));
	for (unsigned i = 0; i < slot; i++) {
		journal[8 * i] = journal[8 * i + 1] = 0;
		journal[8 * i + 2] = 1;
		journal[8 * i + 3] = 0;
	}
	if (op) {
		uint8_t *entry = journal + slot * 8;
		entry[0] = entry[1] = 0x33;
		entry[2] = op;
		entry[3] = 0;
		for (unsigned i = 0; i < 4; i++)
			entry[4 + i] = h.id >> (8 * i);
	}
	assert(!st_write_record(&vol, 1, journal, sizeof(journal)));
	if (op)
		assert(!remove_entry(&vol, dir, index));
	if (after) {
		assert(!resolve(&vol, names[1], &p));
		h.name = p.name;
		assert(!obj_hdr_write(&vol, &h));
	}
	return h.id;
}

static void protected_mount(int after) {
	long before = nor.ops;
	mount_volume();
	assert(vol.readonly);
	assert(sieffs_rename(&vol, incoming, names[after]) == SIEFFS_ERR_ROFS);
	assert(sieffs_unlink(&vol, incoming) == SIEFFS_ERR_ROFS);
	assert(sieffs_mkdir(&vol, "/other") == SIEFFS_ERR_ROFS);
	assert(sieffs_format(&vol) == SIEFFS_ERR_ROFS);
	verify_file(incoming, second);
	assert(!sieffs_unmount(&vol));
	assert(nor.ops == before && !nor.failed);
}

static void verify_replay(uint32_t id, int after, unsigned slot) {
	sieffs_hdr_t h;
	sieffs_stat_t st;
	sieffs_dir_t dir;
	sieffs_dirent_t e;
	uint8_t journal[160];
	int matches = 0, count = 0, r;
	path_t p;
	assert(!vol.readonly);
	assert(!resolve(&vol, names[after], &p));
	assert(!lookup(&vol, &p, &h, NULL, NULL, NULL) && h.id == id);
	assert(sieffs_stat(&vol, names[!after], &st) == SIEFFS_ERR_NOENT);
	verify_file(names[after], original);
	assert(sieffs_rename(&vol, incoming, names[after]) == SIEFFS_ERR_EXIST);
	verify_file(incoming, second);
	assert(!sieffs_opendir(&vol, "/d", &dir));
	while ((r = sieffs_readdir(&dir, &e)) > 0) {
		matches += !strcmp(e.name, names[after] + 3);
		count++;
	}
	assert(r == 0 && count == 2 && matches == 1);
	assert(!sieffs_closedir(&dir));
	get_record(1, journal, sizeof(journal));
	if (slot == 19) {
		for (size_t i = 0; i < sizeof(journal); i++)
			assert(journal[i] == 0xff);
	} else {
		assert(!journal[slot * 8] && !journal[slot * 8 + 1]);
	}
}

/* Count the writes of a clean replay, then lose power at every boundary. */
static long replay(unsigned slot, int after, long cut) {
	setup(SIEFFS_LAYOUT_ELKA);
	uint32_t id = stage(slot, 4, after);
	assert(!sieffs_unmount(&vol));
	cfg.readonly = 1;
	protected_mount(after);
	cfg.readonly = 0;
	long before = nor.ops;
	if (cut >= 0) {
		sim_cut(&nor, before + cut);
		memset(&vol, 0, sizeof(vol));
		(void)sieffs_mount(&vol, &nor.flash, &cfg);
		sim_cut(&nor, -1);
	}
	mount_volume();
	if (cut >= 0 && vol.readonly) {
		uint8_t journal[160], data[sizeof(original) - 1];
		get_record(1, journal, sizeof(journal));
		assert(journal[slot * 8] == 0x33 && journal[slot * 8 + 1] == 0x33);
		sieffs_hdr_t h;
		assert(!obj_hdr_read(&vol, id, &h) && h.id == id && h.size == sizeof(data));
		verify_file(incoming, second);
		get_record(id + 1, data, sizeof(data));
		assert(!memcmp(data, original, sizeof(data)));
		assert(sieffs_rename(&vol, incoming, names[after]) == SIEFFS_ERR_ROFS);
	} else {
		verify_replay(id, after, slot);
		if (cut < 0)
			assert(vol.mended == 1);
		assert(!sieffs_unmount(&vol));
		long done = nor.ops;
		mount_volume();
		verify_replay(id, after, slot);
		assert(nor.ops == done && !vol.mended);
	}
	assert(!sieffs_unmount(&vol) && !nor.failed);
	long writes = nor.ops - before;
	sim_free(&nor);
	return writes;
}

/* Interrupt the driver itself, including replacement of the journal,
 * directory records and object header. A read-only inspection must agree
 * with replay without programming a single byte. */
static long driver_cut(sieffs_layout_t layout, unsigned operation, long cut) {
	const char *from = operation == 2 ? "/d" : names[0];
	const char *to = operation == 2 ? "/moved" : operation == 1 ? "/new.txt" : names[1];
	const char *old_file = names[0], *new_file = operation == 2 ? "/moved/old.txt" : to;
	sieffs_hdr_t h;
	sieffs_stat_t st;
	path_t p;
	setup(layout);
	assert(!resolve(&vol, from, &p));
	assert(!lookup(&vol, &p, &h, NULL, NULL, NULL));
	uint32_t id = h.id;
	long before = nor.ops;
	if (cut >= 0)
		sim_cut(&nor, before + cut);
	int result = operation == 3 ? sieffs_unlink(&vol, from) : sieffs_rename(&vol, from, to);
	long writes = nor.ops - before;
	sim_cut(&nor, -1);
	assert(cut >= 0 || !result);
	long as_cut = nor.ops;
	int old = 0;
	for (int ro = 1; ro >= 0; --ro) {
		cfg.readonly = ro;
		mount_volume();
		assert(vol.readonly == ro);
		int exists = sieffs_stat(&vol, from, &st) == 0;
		if (ro)
			old = exists;
		assert(old == exists);
		if (operation != 3) {
			assert(sieffs_stat(&vol, to, &st) == (old ? SIEFFS_ERR_NOENT : 0));
			verify_file(old ? old_file : new_file, original);
		} else if (old) {
			verify_file(old_file, original);
		}
		if (old || operation != 3) {
			assert(!resolve(&vol, old ? from : to, &p));
			assert(!lookup(&vol, &p, &h, NULL, NULL, NULL) && h.id == id);
		}
		verify_file(!old && operation == 2 ? "/moved/incoming.txt" : incoming, second);
		assert(result || !old);
		if (ro)
			assert(nor.ops == as_cut);
		assert(!sieffs_unmount(&vol));
	}
	assert(!nor.failed);
	sim_free(&nor);
	return writes;
}

/* Stock snapshots may carry unrelated writers in record 4. Their
 * complete chains need no size repair and their list must survive. */
static void other_writer(sieffs_layout_t layout, int torn) {
	uint8_t list[100], after[100];
	sieffs_hdr_t h;
	path_t path;
	setup(layout);
	assert(!resolve(&vol, incoming, &path));
	assert(!lookup(&vol, &path, &h, NULL, NULL, NULL));
	memset(list, 0xff, sizeof(list));
	for (unsigned b = 0; b < 4; b++)
		list[96 + b] = h.id >> (8 * b);
	assert(!st_write_record(&vol, 4, list, sizeof(list)));
	if (torn) {
		h.size++;
		assert(!obj_hdr_write(&vol, &h));
		long before = nor.ops;
		assert(sieffs_rename(&vol, names[0], names[1]) == SIEFFS_ERR_IO);
		assert(nor.ops == before);
		verify_file(names[0], original);
	} else {
		stage(2, 4, 1);
		assert(!sieffs_unmount(&vol));
		mount_volume();
		assert(!vol.readonly);
		verify_file(names[1], original);
		assert(!sieffs_rename(&vol, names[1], names[0]));
		verify_file(names[0], original);
		verify_file(incoming, second);
	}
	get_record(4, after, sizeof(after));
	assert(!memcmp(after, list, sizeof(list)));
	assert(!sieffs_unmount(&vol));
	sim_free(&nor);
}

/* Dot names are ordinary files, but stock op 4 replay defers them.
 * Never begin such a transaction, regardless of which name is special. */
static void dot_moves(sieffs_layout_t layout) {
	setup(layout);
	const char *dots[] = {"/.", "/.."};
	for (unsigned i = 0; i < 2; ++i) {
		long before = nor.ops;
		assert(sieffs_rename(&vol, names[0], dots[i]) == SIEFFS_ERR_INVAL);
		assert(nor.ops == before && !vol.readonly);
		put(dots[i], second);
		before = nor.ops;
		assert(sieffs_rename(&vol, dots[i], names[1]) == SIEFFS_ERR_INVAL);
		assert(nor.ops == before && !vol.readonly);
		verify_file(dots[i], second);
		verify_file(names[0], original);
	}
	assert(!sieffs_unmount(&vol) && !nor.failed);
	sim_free(&nor);
}

int main(void) {
	for (int torn = 0; torn <= 1; torn++) {
		other_writer(SIEFFS_LAYOUT_ELKA, torn);
		other_writer(SIEFFS_LAYOUT_SGOLD2, torn);
	}
	for (unsigned layout = SIEFFS_LAYOUT_ELKA; layout <= SIEFFS_LAYOUT_SGOLD2; layout++) {
		dot_moves(layout);
		for (unsigned op = 0; op < 4; op++) {
			long writes = driver_cut(layout, op, -1);
			fprintf(stderr, "driver cuts layout %u operation %u: %ld writes\n", layout, op, writes);
			for (long cut = 0; cut < writes; ++cut)
				driver_cut(layout, op, cut);
		}
	}

	setup(SIEFFS_LAYOUT_ELKA);
	stage(2, 0, 0);
	assert(!sieffs_unmount(&vol));
	mount_volume();
	assert(!vol.readonly);
	assert(!sieffs_rename(&vol, names[0], names[1]));
	assert(!sieffs_unmount(&vol));
	sim_free(&nor);

	unsigned slots[] = {0, 2, 19};
	for (unsigned s = 0; s < 3; s++) {
		for (int after = 0; after <= 1; after++) {
			long writes = replay(slots[s], after, -1);
			assert(writes > 0);
			for (long cut = 0; cut < writes; cut++)
				replay(slots[s], after, cut);
		}
	}
	/* A valid entry published just before the interruption must not be added twice. */
	setup(SIEFFS_LAYOUT_ELKA);
	uint32_t existing = stage(2, 4, 1);
	sieffs_hdr_t file, parent;
	assert(!obj_hdr_read(&vol, existing, &file));
	assert(!obj_hdr_read(&vol, file.parent, &parent));
	assert(!dir_add(&vol, &parent, existing, &file.name));
	assert(!sieffs_unmount(&vol));
	mount_volume();
	verify_replay(existing, 1, 2);
	assert(!sieffs_unmount(&vol) && !nor.failed);
	sim_free(&nor);

	/* The E71 case: the entry is published, and an unrelated mkdir stopped before its entry.
	 * The replay writes nothing to the tree, so the orphan doesn't keep the volume read only:
	 * the journal ends and obj_check mends the orphan. */
	setup(SIEFFS_LAYOUT_ELKA);
	existing = stage(2, 4, 1);
	assert(!obj_hdr_read(&vol, existing, &file));
	assert(!obj_hdr_read(&vol, file.parent, &parent));
	assert(!dir_add(&vol, &parent, existing, &file.name));
	{
		path_t p;
		sieffs_hdr_t h;
		uint32_t dir, index;
		assert(!sieffs_mkdir(&vol, "/orphan"));
		assert(!resolve(&vol, "/orphan", &p));
		assert(!lookup(&vol, &p, &h, &dir, &index, NULL));
		assert(!remove_entry(&vol, dir, index));
	}
	assert(!sieffs_unmount(&vol));
	mount_volume();
	verify_replay(existing, 1, 2);
	assert(vol.mended >= 1);
	{
		sieffs_stat_t st;
		assert(sieffs_stat(&vol, "/orphan", &st) == SIEFFS_ERR_NOENT);
	}
	assert(!sieffs_mkdir(&vol, "/orphan"));
	assert(!sieffs_unmount(&vol));
	mount_volume();
	assert(!vol.readonly && !vol.mended);
	assert(!sieffs_unmount(&vol) && !nor.failed);
	sim_free(&nor);

	/* FW89's nor-data test: the entry is not published yet, and another thread was writing the
	 * system log. A new log's first pieces are on the flash ahead of its header, which nothing
	 * reaches; an append to an old log has linked parts past the size its header still gives.
	 * Neither touches the link: the replay links the entry, and obj_check deletes the new log's
	 * records or ends the old log's chain at its size. Also with a mkdir stopped before its entry. */
	for (int append = 0; append <= 1; append++) {
		for (int dir_too = 0; dir_too <= 1; dir_too++) {
			for (int after = 0; after <= 1; after++) {
				static char log[5000];
				sieffs_file_t f;
				sieffs_stat_t st;
				sieffs_hdr_t h;
				setup(SIEFFS_LAYOUT_ELKA);
				memset(log, 'L', sizeof(log));
				if (append) {
					assert(!sieffs_open(&vol, "/log.txt", SIEFFS_O_WRONLY | SIEFFS_O_CREAT, piece, &f));
					assert(sieffs_write(&f, log, 3000) == 3000);
					assert(!sieffs_close(&f));
				}
				assert(!sieffs_open(&vol, "/log.txt", SIEFFS_O_WRONLY | SIEFFS_O_CREAT, piece, &f));
				if (append)
					assert(sieffs_seek(&f, 0, SIEFFS_SEEK_END) == 3000);
				assert(sieffs_write(&f, log, sizeof(log)) == (int)sizeof(log));
				if (append) {
					assert(!obj_hdr_read(&vol, f.id, &h) && h.size == 3000);
				} else {
					rec_loc_t loc;
					assert(st_index_get(&vol, f.id + 1, &loc) && obj_hdr_read(&vol, f.id, &h));
				}
				if (dir_too) {
					path_t p;
					uint32_t dir, index;
					assert(!sieffs_mkdir(&vol, "/orphan"));
					assert(!resolve(&vol, "/orphan", &p));
					assert(!lookup(&vol, &p, &h, &dir, &index, NULL));
					assert(!remove_entry(&vol, dir, index));
				}
				existing = stage(2, 4, after);
				/* The power goes: the log is never closed. */
				mount_volume();
				verify_replay(existing, after, 2);
				assert(vol.mended >= 1);
				if (append)
					assert(!sieffs_stat(&vol, "/log.txt", &st) && st.size == 3000);
				else
					assert(sieffs_stat(&vol, "/log.txt", &st) == SIEFFS_ERR_NOENT);
				assert(sieffs_stat(&vol, "/orphan", &st) == SIEFFS_ERR_NOENT);
				assert(!sieffs_unmount(&vol));
				mount_volume();
				assert(!vol.readonly && !vol.mended);
				assert(!sieffs_unmount(&vol) && !nor.failed);
				sim_free(&nor);
			}
		}
	}

	enum { PLAIN, CONFLICT, RECORD2, OPEN_WRITER, MISSING_DATA, BAD_JOURNAL, GAP, DOT, DOTDOT, SLASH, SURROGATE };
	static const struct {
		unsigned op, reason;
		sieffs_layout_t layout;
	} defer[] = {
		{7, PLAIN, SIEFFS_LAYOUT_ELKA}, {10, PLAIN, SIEFFS_LAYOUT_ELKA},
		{99, PLAIN, SIEFFS_LAYOUT_ELKA}, {4, CONFLICT, SIEFFS_LAYOUT_SGOLD2},
		{4, CONFLICT, SIEFFS_LAYOUT_ELKA}, {4, RECORD2, SIEFFS_LAYOUT_ELKA},
		{4, OPEN_WRITER, SIEFFS_LAYOUT_ELKA}, {4, MISSING_DATA, SIEFFS_LAYOUT_ELKA},
		{4, BAD_JOURNAL, SIEFFS_LAYOUT_ELKA}, {4, GAP, SIEFFS_LAYOUT_ELKA},
		{4, DOT, SIEFFS_LAYOUT_ELKA}, {4, DOTDOT, SIEFFS_LAYOUT_ELKA},
		{4, SLASH, SIEFFS_LAYOUT_ELKA}, {4, SURROGATE, SIEFFS_LAYOUT_ELKA}
	};
	for (unsigned i = 0; i < sizeof(defer) / sizeof(defer[0]); i++) {
		unsigned reason = defer[i].reason;
		int after = defer[i].op == 4;
		setup(defer[i].layout);
		if (reason == CONFLICT)
			put(names[1], "conflict");
		uint32_t id = stage(2, defer[i].op, after);
		if (reason == RECORD2)
			assert(!st_write_record(&vol, 2, "data", 4));
		if (reason == OPEN_WRITER) {
			uint8_t list[100];
			memset(list, 0xff, sizeof(list));
			for (unsigned b = 0; b < 4; b++)
				list[b] = id >> (8 * b);
			assert(!st_write_record(&vol, 4, list, sizeof(list)));
		}
		if (reason == MISSING_DATA) {
			rec_loc_t loc;
			assert(!st_locate(&vol, id + 1, &loc));
			assert(!st_delete_record(&vol, &loc));
		}
		if (reason >= DOT) {
			assert(!obj_hdr_read(&vol, id, &file));
			file.name.len = reason == DOTDOT ? 2 : 1;
			file.name.units[0] = reason == SLASH ? '/' : reason == SURROGATE ? 0xD800 : '.';
			file.name.units[1] = '.';
			assert(!obj_hdr_write(&vol, &file));
		}
		if (reason == BAD_JOURNAL || reason == GAP) {
			uint8_t journal[160];
			get_record(1, journal, sizeof(journal));
			if (reason == GAP)
				memset(journal + 8, 0xFF, 8);
			else
				journal[3 * 8] = 0;  /* activity after the pending slot */
			assert(!st_write_record(&vol, 1, journal, sizeof(journal)));
		}
		assert(!sieffs_unmount(&vol));
		protected_mount(after);
		sim_free(&nor);
	}
	puts("Stock journal tests passed");
	return 0;
}
