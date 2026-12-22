/* SPDX-License-Identifier: MIT */
/* What the phones' own backups hold and a fresh volume does not: files with an empty last piece,
 * names with control characters, writes the firmware had not finished, lost records, records at
 * odd addresses and volumes with no room left for a deletion. Each is mounted, used, and mended
 * with the power cut after every flash operation. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nor_sim.h"
#include "sieffs_internal.h"

enum { SLOTS = 65536, OP_WRITE_SGOLD = 0x05, OP_WRITE = 0x000B3333 };
static nor_sim_t sim;
static sieffs_volume_t v;
static uint32_t keys[SLOTS], vals[SLOTS];
static sieffs_block_t blocks[32];
static uint8_t scratch[16384], piece[4096], data[20000], got[20000];
static sieffs_config_t cfg;

static int sgold(void) {
	return cfg.layout == SIEFFS_LAYOUT_SGOLD;
}

static void mount(int readonly) {
	cfg.readonly = readonly;
	assert(!sieffs_mount(&v, &sim.flash, &cfg));
	sieffs_set_clock(&v, 1);
}

/* A writable mount that finds nothing to do. */
static void clean(void) {
	long ops = sim.ops;
	mount(0);
	assert(!v.readonly && !v.mended && sim.ops == ops && !sim.failed);
}

static void fresh(sieffs_layout_t layout, uint32_t chunk, uint32_t nblocks) {
	sim_free(&sim);
	sim_init(&sim, 0x20000, nblocks, layout == SIEFFS_LAYOUT_ELKA ? SIM_REGION_RULES : 0);
	cfg = (sieffs_config_t){.layout = layout, .name = "FFS", .chunk_size = chunk, .blocks = blocks,
	                        .scratch = scratch, .scratch_size = sizeof(scratch), .sgold_write = 1,
	                        .index = {.keys = keys, .vals = vals, .n = SLOTS}};
	mount(0);
	assert(!sieffs_format(&v));
}

static int put(const char *path, uint32_t n, int flags) {
	sieffs_file_t f;
	int r = sieffs_open(&v, path, SIEFFS_O_WRONLY | SIEFFS_O_CREAT | flags, piece, &f), c;
	if (r)
		return r;
	r = sieffs_write(&f, data, n);
	c = sieffs_close(&f);
	return r < 0 ? r : c;
}

static int get(const char *path) {
	sieffs_file_t f;
	int r = sieffs_open(&v, path, 0, NULL, &f);
	if (r)
		return r;
	r = sieffs_read(&f, got, sizeof(got));
	assert(!sieffs_close(&f));
	return r;
}

static void check(const char *path, uint32_t n) {
	assert(get(path) == (int)n && !memcmp(got, data, n));
}

static int entries(const char *path) {
	sieffs_dir_t d;
	sieffs_dirent_t e;
	int n = 0, r;
	assert(!sieffs_opendir(&v, path, &d));
	while ((r = sieffs_readdir(&d, &e)) > 0)
		n++;
	assert(!r && !sieffs_closedir(&d));
	return n;
}

static void header(const char *name, sieffs_hdr_t *h) {
	sieffs_name_t want;
	assert(!nm_from_utf8(name, &want));
	for (uint32_t id = 8; id < 4000; id += 2)
		if (!obj_hdr_read(&v, id, h) && nm_identical(&h->name, &want))
			return;
	assert(!"no such header");
}

static int there(uint32_t id) {
	rec_loc_t loc;
	return !st_locate(&v, id, &loc);
}

static uint8_t *raw(uint32_t id) {
	rec_loc_t loc;
	assert(!st_locate(&v, id, &loc));
	return sim.data + loc.block * sim.block_size + loc.data;
}

static void drop(uint32_t id) {
	rec_loc_t loc;
	assert(!st_locate(&v, id, &loc) && !st_delete_record(&v, &loc));
}

/* The entry of a header in the root's first record. */
static void unlist(uint32_t id) {
	rec_loc_t loc;
	uint32_t root = sgold() ? 7 : 11, size = sgold() ? 4 : 8, n = sgold() ? 2 : 4;
	uint8_t b[256];
	assert(!st_locate(&v, root, &loc) && !st_read_record(&v, &loc, 0, b, loc.size));
	for (uint32_t at = 0; at < loc.size; at += size)
		if (!memcmp(b + at, &id, n)) {
			memset(b + at, 0xFF, size);
			assert(!st_write_record(&v, root, b, loc.size));
			return;
		}
	assert(!"not listed");
}

/* Mounts the volume with the power cut after each operation of the mount; the next mount has to
 * complete it. */
static void cut_mounts(void (*verify)(void)) {
	uint8_t *was = malloc(sim.size);
	assert(was);
	memcpy(was, sim.data, sim.size);
	for (long cut = 0, done = 0; !done; cut++) {
		memcpy(sim.data, was, sim.size);
		sim_cut(&sim, sim.ops + cut);
		cfg.readonly = 0;
		int r = sieffs_mount(&v, &sim.flash, &cfg);
		done = !r && !v.readonly && sim.ops < sim.cut_after;
		sim_cut(&sim, -1);
		mount(0);
		assert(!v.readonly && !sim.failed);
		verify();
		clean();
		verify();
	}
	free(was);
}

static void empty_tail(uint32_t chunk) {
	sieffs_hdr_t h;
	sieffs_file_t f;
	uint32_t prev, next;
	for (int how = 0; how < 6; how++) {
		fresh(SIEFFS_LAYOUT_SGOLD, chunk, 8);
		assert(!put("one", 100, 0) && !put("two", 2 * chunk + 1, 0) && !put("three", 100, 0));
		header("two", &h);
		assert(!sg_part_read(&v, h.next, &prev, &next) && next != ID_NONE);
		uint32_t last = next;
		drop(last + 1);
		clean();
		assert(entries("/") == 3);
		check("two", 2 * chunk);
		uint32_t size = 2 * chunk;
		if (how == 1 || how == 2) {
			/* The empty piece takes what is appended, with no second part for it. */
			size += how == 1 ? 10 : chunk + 10;
			assert(!sieffs_open(&v, "two", SIEFFS_O_RDWR, piece, &f));
			assert(sieffs_seek(&f, 0, SIEFFS_SEEK_END) == (int)(2 * chunk));
			assert(sieffs_write(&f, data + 2 * chunk, size - 2 * chunk) == (int)(size - 2 * chunk));
			assert(!sieffs_close(&f) && there(last + 1));
		} else if (how == 3) {
			size = chunk;
			assert(!sieffs_open(&v, "two", SIEFFS_O_RDWR, piece, &f));
			assert(!sieffs_truncate(&f, size) && !sieffs_close(&f) && !there(last));
		} else if (how == 4) {
			size = 50;
			assert(!put("two", size, SIEFFS_O_TRUNC) && !there(last));
		} else if (how == 5) {
			assert(!sieffs_rename(&v, "two", "four") && !sieffs_rename(&v, "four", "two"));
		}
		clean();
		check("two", size);
		assert(!sieffs_unlink(&v, "two") && !there(last) && !there(h.id));
		clean();
		assert(entries("/") == 2);
	}
}

static void control_name(void) {
	static const uint8_t now[] = {'a', 0x7F, 'b', 0};
	sieffs_hdr_t h;
	fresh(SIEFFS_LAYOUT_SGOLD, 1024, 8);
	assert(!put("one", 100, 0) && !put("a_b", 200, 0) && !put("three", 100, 0));
	header("a_b", &h);
	uint16_t hash = sg_stored_hash(now), id = (uint16_t)h.id;
	raw(h.id)[17] = 0x7F;
	uint8_t *e = raw(7);
	while (memcmp(e, &id, 2))
		e += 4;
	memcpy(e + 2, &hash, 2);
	clean();
	assert(entries("/") == 3);
	check("a\x7F" "b", 200);
	assert(put("n\x7F", 1, 0) == SIEFFS_ERR_INVAL && sieffs_mkdir(&v, "n\x01") == SIEFFS_ERR_INVAL);
	assert(sieffs_rename(&v, "one", "n\x7F") == SIEFFS_ERR_INVAL);
	assert(!sieffs_rename(&v, "a\x7F" "b", "ab"));
	check("ab", 200);
	clean();
	assert(!sieffs_unlink(&v, "ab"));
	clean();
}

/* ---- a write the firmware had not finished */

static uint32_t new_node, old_id;
static uint32_t old_size;

static void undone(void) {
	sieffs_hdr_t h;
	assert(entries("/") == 2 && !there(new_node) && !there(new_node + 1) && !there(2));
	check("keep", 3000);
	check("idx", old_size);
	header("idx", &h);
	assert(h.id == old_id && h.size == old_size);
}

/* COPY: the whole file under a copy of its header. Else: its second piece under a new part. */
static void begin_write(sieffs_layout_t layout, int copy, int mark) {
	sieffs_hdr_t h, n;
	uint32_t chunk = layout == SIEFFS_LAYOUT_SGOLD ? 1024 : 2048;
	uint8_t b[160];
	fresh(layout, chunk, 8);
	old_size = copy ? 6 : chunk + 100;
	assert(!put("keep", 3000, 0) && !put("idx", old_size, 0));
	header("idx", &h);
	old_id = h.id;
	if (copy) {
		assert(!put("new", 3 * chunk + 7, 0));
		header("new", &n);
		unlist(n.id);
		n.name = h.name;
		if (!sgold())
			h.size = n.size = 9 * chunk;
		assert(!obj_hdr_write(&v, &n) && !obj_hdr_write(&v, &h));
		new_node = n.id;
	} else {
		new_node = obj_new_id(&v);
		assert(!st_write_record(&v, new_node + 1, data, chunk));
		if (sgold()) {
			assert(!sg_part_write(&v, new_node, h.id, h.parent, h.attr));
		} else {
			uint32_t part[3] = {new_node, h.id, ID_NONE};
			assert(!st_write_record(&v, new_node, part, 12));
		}
	}
	memset(b, 0xFF, sizeof(b));
	if (sgold()) {
		b[0] = 0x55;
		b[1] = OP_WRITE_SGOLD;
		memcpy(b + 2, &old_id, 2);
		assert(!st_write_record(&v, 1, b, 80));
		memset(b, 0xFF, sizeof(b));
		memcpy(b, &old_id, 2);
		memcpy(b + 6, &new_node, 2);
		b[10] = 0x20;
		if (mark)
			b[11] = 0;
		assert(!st_write_record(&v, 2, b, 12));
	} else {
		uint32_t op[2] = {OP_WRITE, old_id}, list[3] = {0, old_id, new_node};
		memcpy(b, op, 8);
		assert(!st_write_record(&v, 1, b, 160));
		memset(b, 0xFF, sizeof(b));
		memcpy(b, list, 12);
		assert(!st_write_record(&v, 4, b, 100));
		memset(b, 0xFF, sizeof(b));
		memcpy(b, &old_id, 4);
		memcpy(b + 12, &new_node, 4);
		b[20] = copy ? 0x20 : 3;
		b[21] = 0;
		if (mark) {
			b[22] = 0xCC;
			b[23] = 0x33;
		}
		assert(!st_write_record(&v, 2, b, 24));
	}
}

static void refused(void) {
	long ops = sim.ops;
	mount(0);
	assert(v.readonly && sim.ops == ops);
}

static void unfinished_write(sieffs_layout_t layout) {
	for (int copy = 0; copy < 2; copy++) {
		begin_write(layout, copy, 0);
		long ops = sim.ops;
		mount(1);
		assert(v.readonly && sim.ops == ops && entries("/") == 2);
		cut_mounts(undone);
		assert(!sieffs_mkdir(&v, "d"));
		assert(!sieffs_rename(&v, "keep", "d/moved"));
		assert(!put("idx", 10, SIEFFS_O_TRUNC));
		clean();

		begin_write(layout, copy, 1);   /* all written: what is left to do is the firmware's */
		refused();
		begin_write(layout, copy, 0);   /* the new piece is another file's */
		sieffs_hdr_t keep;
		header("keep", &keep);
		rec_loc_t loc;
		uint8_t b[24];
		assert(!st_locate(&v, 2, &loc) && !st_read_record(&v, &loc, 0, b, loc.size));
		memcpy(b + (sgold() ? 6 : 12), &keep.next, sgold() ? 2 : 4);
		assert(!st_write_record(&v, 2, b, loc.size));
		refused();
	}
}

static void lost_data(sieffs_layout_t layout) {
	sieffs_hdr_t h;
	sieffs_file_t f;
	fresh(layout, 2048, 8);
	assert(!put("big", 6000, 0));
	header("big", &h);
	drop(h.next + 1);
	mount(0);
	assert(!v.readonly && get("big") == SIEFFS_ERR_IO);
	assert(!sieffs_open(&v, "big", SIEFFS_O_RDWR, piece, &f));
	assert(sieffs_read(&f, got, 2048) == 2048 && !memcmp(got, data, 2048));
	assert(sieffs_read(&f, got, 1) == SIEFFS_ERR_IO);
	assert(sieffs_seek(&f, 4096, SIEFFS_SEEK_SET) == 4096);
	assert(sieffs_read(&f, got, 2048) == 1904 && !memcmp(got, data + 4096, 1904));
	/* Part of the lost piece would leave zeros for the rest. */
	assert(sieffs_seek(&f, 2048, SIEFFS_SEEK_SET) == 2048);
	assert(sieffs_write(&f, data, 10) == 10 && sieffs_flush(&f) == SIEFFS_ERR_IO);
	/* Writing the lost piece again is how the file gets whole. */
	assert(sieffs_seek(&f, 2048, SIEFFS_SEEK_SET) == 2048);
	assert(sieffs_write(&f, data + 2048, 2048) == 2048 && !sieffs_close(&f));
	clean();
	check("big", 6000);
}

static void odd_moved(void) {
	check("a", 3000);
}

static void odd_move(sieffs_layout_t layout) {
	uint32_t src = 0, bs, e[4] = {0xFFFFFF00, 900, 2, 17}, torn = 0xFFFFFFFC, gc = 0xFFFFFFC0;
	fresh(layout, 1024, 8);
	assert(!put("a", 3000, 0));
	bs = sim.block_size;
	while (!blocks[src].nentries)
		src++;
	uint8_t *to = sim.data + (src + 1) % 8 * bs;
	memcpy(to + bs - 16, e, 16);   /* its data ends at 19 */
	memcpy(to + bs - 32, &torn, 4);
	memcpy(sim.data + src * bs + 12, &gc, 4);
	cut_mounts(odd_moved);
}

/* ---- no room for a deletion */

/* Packs each block as the stock firmware does: only live records, byte after byte. */
static void pack(void) {
	static uint8_t was[0x20000];
	uint32_t bs = sim.block_size;
	for (uint32_t b = 0; b < sim.nblocks; b++) {
		uint8_t *d = sim.data + b * bs;
		uint32_t at = 16, to = bs - 16, e[4];
		memcpy(was, d, bs);
		memset(d + 16, 0xFF, bs - 16);
		for (uint32_t f = bs - 16; f > 16; f -= 16) {
			memcpy(e, was + f, 16);
			if (e[0] == 0xFFFFFFFF)
				break;
			if (e[0] != 0xFFFFFFC0)
				continue;
			memcpy(d + at, was + e[3], e[2]);
			e[3] = at;
			at += e[2];
			memcpy(d + to, e, 16);
			to -= 16;
		}
	}
}

static uint32_t seed;
static uint32_t rnd(void) {
	return (seed = seed * 1664525u + 1013904223u) >> 8;
}

/* Whether the filled volume has no room for a new directory record. */
static int fill(uint32_t s) {
	char p[60];
	uint32_t total, avail, size, pct;
	seed = s;
	fresh(SIEFFS_LAYOUT_SGOLD, 1024, 8);
	pct = 80 + rnd() % 19;
	for (int i = 0;; i++) {
		sieffs_statvfs(&v, &total, &avail);
		if (avail < total / 100 * (100 - pct))
			break;
		snprintf(p, sizeof(p), "s%d%.*s", i, (int)(rnd() % 9), "abcdefghi");
		if (put(p, 1 + rnd() % 3000, 0))
			break;
	}
	pack();
	mount(0);
	sieffs_statvfs(&v, &total, &avail);
	size = avail / 12 + 1;
	for (int k = 0; size >= 100;) {
		snprintf(p, sizeof(p), "f%d", k);
		if (put(p, size, 0) == SIEFFS_ERR_NOSPC)
			(void)sieffs_unlink(&v, p), size /= 3;
		else
			k++;
	}
	clean();
	rec_loc_t loc;
	uint8_t b[128];
	assert(!st_locate(&v, 7, &loc) && !st_read_record(&v, &loc, 0, b, 128));
	uint8_t *was = malloc(sim.size);
	assert(was);
	memcpy(was, sim.data, sim.size);
	v.deleting = 1;
	int r = st_write_record(&v, 7, b, 128);
	memcpy(sim.data, was, sim.size);
	free(was);
	clean();
	return r == SIEFFS_ERR_NOSPC;
}

static void full_deletion(void) {
	uint32_t s = 1;
	while (!fill(s))
		assert(++s <= 100);
	uint8_t *was = malloc(sim.size);
	assert(was);
	memcpy(was, sim.data, sim.size);
	int n = entries("/"), gone = 0, kept = 0;
	sieffs_dir_t d;
	sieffs_dirent_t e, file = {.size = 0xFFFFFFFF};
	assert(!sieffs_opendir(&v, "/", &d));
	while (sieffs_readdir(&d, &e) > 0)
		if (e.size < file.size)
			file = e;
	sieffs_closedir(&d);
	/* It tries to reclaim a block first: a sample of that, then every operation of the deletion. */
	long total = sim.ops, done = 0;
	assert(!sieffs_unlink(&v, file.name));
	total = sim.ops - total;
	for (long cut = 0, step = total / 24 + 1, last = total - 12; !done;
	     cut = cut >= last ? cut + 1 : cut + step < last ? cut + step : last) {
		memcpy(sim.data, was, sim.size);
		clean();
		sim_cut(&sim, sim.ops + cut);
		done = !sieffs_unlink(&v, file.name);
		sim_cut(&sim, -1);
		mount(1);
		int left = entries("/");
		mount(0);
		assert(!v.readonly && !sim.failed && entries("/") == left);
		if (get(file.name) < 0) {
			assert(left == n - 1);
			gone++;
		} else {
			assert(left == n && !done);
			kept++;
		}
		clean();
	}
	assert(gone > 1 && kept);
	/* With that room back every other file goes too. */
	for (;;) {
		assert(!sieffs_opendir(&v, "/", &d));
		int r = sieffs_readdir(&d, &e);
		sieffs_closedir(&d);
		if (!r)
			break;
		assert(r == 1 && !sieffs_unlink(&v, e.name));
	}
	clean();
	free(was);
}

int main(void) {
	for (uint32_t i = 0; i < sizeof(data); i++)
		data[i] = (uint8_t)(i * 7 + i / 251 + 1);
	empty_tail(1024);
	empty_tail(2048);
	control_name();
	puts("empty last pieces and control characters in names passed");
	unfinished_write(SIEFFS_LAYOUT_SGOLD);
	unfinished_write(SIEFFS_LAYOUT_SGOLD2);
	unfinished_write(SIEFFS_LAYOUT_ELKA);
	puts("unfinished writes of the firmware passed");
	lost_data(SIEFFS_LAYOUT_SGOLD2);
	lost_data(SIEFFS_LAYOUT_ELKA);
	odd_move(SIEFFS_LAYOUT_SGOLD);
	odd_move(SIEFFS_LAYOUT_SGOLD2);
	puts("lost data and odd addresses passed");
	full_deletion();
	puts("deletion without room passed");
	sim_free(&sim);
	return 0;
}
