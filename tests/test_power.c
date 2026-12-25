/* SPDX-License-Identifier: MIT */
/*
 * Power cuts and full volumes on the three layouts, through the public API.
 *   test_power cuts LAYOUT PIECE SHARD SHARDS  a cut after every flash operation of every step
 *   test_power full LAYOUT FIRST SEEDS         random work on nearly full volumes
 *   test_power damage                          what an SGOLD mount must mend, and what it must not
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nor_sim.h"
#include "sieffs_internal.h"

static nor_sim_t sim;
static sieffs_volume_t v;
static uint32_t keys[4096], vals[4096];
static sieffs_block_t blocks[16];
static uint8_t scratch[8192], piece[4096];
static sieffs_config_t cfg = {
	.name = "FFS", .sgold_write = 1, .index = {.keys = keys, .vals = vals, .n = 4096},
	.blocks = blocks, .scratch = scratch, .scratch_size = sizeof(scratch)
};
static const char *const layouts[] = {"ELKA", "SGOLD2", "SGOLD"};
static uint8_t data[40000], got[40000];
static char context[200];

#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s: %s\n", __FILE__, __LINE__, context, #c); exit(1); } } while (0)

typedef struct {
	uint8_t *data, *mode;
} image_t;

static image_t save(void) {
	uint32_t regions = sim.size / SIM_REGION_SIZE + 1;
	image_t s = {malloc(sim.size), malloc(regions)};
	assert(s.data && s.mode);
	memcpy(s.data, sim.data, sim.size);
	memcpy(s.mode, sim.mode, regions);
	return s;
}

static void load(const image_t *s) {
	memcpy(sim.data, s->data, sim.size);
	memcpy(sim.mode, s->mode, sim.size / SIM_REGION_SIZE + 1);
	sim_cut(&sim, -1);
}

static void drop(image_t *s) {
	free(s->data);
	free(s->mode);
}

static int mount(int readonly) {
	cfg.readonly = (uint8_t)readonly;
	int r = sieffs_mount(&v, &sim.flash, &cfg);
	cfg.readonly = 0;
	return r;
}

/* Every path, kind, size and byte, whatever the order of the entries. */
static uint64_t tree(const char *path) {
	sieffs_dir_t dir;
	sieffs_dirent_t e;
	uint64_t sum = 0;
	int r;
	CHECK(!sieffs_opendir(&v, path, &dir));
	while ((r = sieffs_readdir(&dir, &e)) == 1) {
		char name[SIEFFS_PATH_MAX];
		uint64_t h = 1469598103934665603u;
		CHECK((size_t)snprintf(name, sizeof(name), "%s/%s", path, e.name) < sizeof(name));
		for (const char *c = name; *c; c++)
			h = (h ^ (uint8_t)*c) * 1099511628211u;
		if (e.is_dir) {
			h += tree(name) * 31;
		} else {
			sieffs_file_t f;
			sieffs_stat_t st;
			CHECK(!sieffs_stat(&v, name, &st) && st.size == e.size);
			CHECK(!sieffs_open(&v, name, 0, NULL, &f));
			int n = sieffs_read(&f, got, sizeof(got));
			CHECK(n == (int)e.size);
			CHECK(!sieffs_close(&f));
			h = (h ^ e.size) * 1099511628211u;
			for (int i = 0; i < n; i++)
				h = (h ^ got[i]) * 1099511628211u;
		}
		sum += h * (h | 1);
	}
	CHECK(!r);
	return sum;
}

/* The states between the calls of a step: what a cut may leave. */
static uint64_t states[64];
static int nstates, recording;

static void mark(void) {
	if (recording) {
		CHECK(nstates < 64);
		states[nstates++] = tree("");
	}
}

static int put(const char *path, unsigned seed, unsigned n) {
	sieffs_file_t f;
	int r = sieffs_open(&v, path, SIEFFS_O_RDWR | SIEFFS_O_CREAT | SIEFFS_O_TRUNC, piece, &f);
	if (r)
		return r;
	int w = n ? sieffs_write(&f, data + seed, n) : 0;
	r = sieffs_close(&f);
	return w < 0 ? w : r;
}

/* As FW89's lib/safefile: a new file, then the old one goes, then the name. */
static int replace(const char *path, unsigned seed, unsigned n) {
	char tmp[64];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	int r = put(tmp, seed, n);
	mark();
	if (r) {
		sieffs_unlink(&v, tmp);
		return r;
	}
	r = sieffs_unlink(&v, path);
	mark();
	if (r && r != SIEFFS_ERR_NOENT)
		return r;
	r = sieffs_rename(&v, tmp, path);
	mark();
	return r;
}

static int to(int r) {
	mark();
	return r;
}

/* Appends N bytes, a call for every piece, as each becomes the file's at once on SGOLD. */
static int append(const char *path, unsigned n) {
	sieffs_file_t f;
	int r = sieffs_open(&v, path, SIEFFS_O_RDWR, piece, &f);
	if (r)
		return r;
	int pos = sieffs_seek(&f, 0, SIEFFS_SEEK_END);
	while (n && r >= 0) {
		unsigned take = cfg.chunk_size - (unsigned)pos % cfg.chunk_size;
		if (take > n)
			take = n;
		r = sieffs_write(&f, data + pos % 97, take);
		pos += (int)take;
		n -= take;
		mark();
	}
	int c = sieffs_close(&f);
	mark();
	return r < 0 ? r : c;
}

static int cut_to(const char *path, unsigned n) {
	sieffs_file_t f;
	int r = sieffs_open(&v, path, SIEFFS_O_RDWR, piece, &f);
	if (r)
		return r;
	r = sieffs_truncate(&f, n);
	int c = sieffs_close(&f);
	mark();
	return r ? r : c;
}

static int rewrite(const char *path) {
	sieffs_file_t f;
	int r = sieffs_open(&v, path, SIEFFS_O_RDWR | SIEFFS_O_TRUNC, piece, &f);
	if (r)
		return r;
	r = to(sieffs_flush(&f));
	int c = sieffs_close(&f);
	return r ? r : c ? c : append(path, 2 * cfg.chunk_size + 9);
}

static int move_open(void) {
	sieffs_file_t f;
	int r = sieffs_open(&v, "d/big", SIEFFS_O_RDWR, piece, &f);
	if (r)
		return r;
	sieffs_seek(&f, 0, SIEFFS_SEEK_END);
	for (unsigned i = 0; i < 3 && r >= 0; i++) {
		r = sieffs_write(&f, data, cfg.chunk_size);
		mark();
	}
	if (r < 0)
		return r;
	/* The move flushes first. */
	if (recording) {
		CHECK(!sieffs_flush(&f));
		mark();
	}
	r = to(sieffs_rename(&v, "d/big", "e/moved"));
	int c = sieffs_close(&f);
	mark();
	return r ? r : c;
}

enum { STEPS = 25 };

/* Mounts what an erase of the stock's left. Its header's region on ELKA may have object data for the
 * chip, which then refuses to clear the state; the driver erases the block all the same. */
static int mount_torn(int tear) {
	int r = mount(0);
	if (tear > SIM_TEARS && cfg.layout == SIEFFS_LAYOUT_ELKA)
		sim.failed = 0;
	return r;
}

static int step(int i) {
	unsigned c = cfg.chunk_size;
	switch (i) {
		case 0: return replace("d/set", 5, 200);
		case 1: return replace("d/set", 5, 2 * c + 500);
		case 2: return to(put("d/empty", 0, 0));
		case 3: return to(put("d/new", 1, 3 * c + 7));
		case 4: return append("d/set", 3 * c + 50);
		case 5: return append("d/big", 10);
		case 6: return cut_to("d/big", c + 100);
		case 7: return cut_to("d/big", 2 * c);
		case 8: return cut_to("d/big", 33);
		case 9: return cut_to("d/big", 0);
		case 10: return cut_to("d/big", 3 * c + 1);
		case 11: return rewrite("d/big");
		case 12: return to(sieffs_unlink(&v, "d/big"));
		case 13: return to(sieffs_mkdir(&v, "d/dir"));
		case 14: return to(sieffs_rmdir(&v, "e/none"));
		case 15: return to(sieffs_rename(&v, "d/big", "d/other"));
		case 16: return to(sieffs_rename(&v, "d/big", "e/a much longer name than the file had before"));
		case 17: return to(sieffs_rename(&v, "d/sub", "e/moved"));
		case 18: return to(sieffs_rename(&v, "d/sub", "d/SUB"));
		case 19: return to(sieffs_rename(&v, "d/big", "full/big"));
		case 20: return to(put("full/new", 0, 30));
		case 21: return to(sieffs_mkdir(&v, "full/dir"));
		case 22: return move_open();
		case 23: return to(sieffs_unlink(&v, "full/f3"));
		case 24:
			for (unsigned k = 0; k < 21; k++) {
				int r = to(sieffs_rename(&v, k & 1 ? "e/m" : "d/big", k & 1 ? "d/big" : "e/m"));
				if (r)
					return r;
			}
			return 0;
	}
	return -1;
}

static void prepare(void) {
	char path[32];
	unsigned c = cfg.chunk_size;
	CHECK(!mount(0) && !sieffs_format(&v));
	CHECK(!sieffs_mkdir(&v, "d") && !sieffs_mkdir(&v, "e") && !sieffs_mkdir(&v, "full"));
	CHECK(!sieffs_mkdir(&v, "d/sub") && !sieffs_mkdir(&v, "e/none"));
	CHECK(!put("d/sub/child", 3, c + 5) && !put("d/set", 1, 300) && !put("d/big", 2, 4 * c + 400));
	for (unsigned i = 0; i < DIR_ENTRIES; i++) {
		snprintf(path, sizeof(path), "full/f%u", i);
		CHECK(!put(path, i, i));
	}
}

/* The volume is writable and whole, holds a state a cut may leave, and works. */
static void recovered(uint64_t before) {
	CHECK(!v.readonly && sieffs_formatted(&v) && !sim.failed);
	uint64_t now = tree("");
	int known = now == before;
	for (int i = 0; i < nstates; i++)
		known |= now == states[i];
	CHECK(known);
	long ops = sim.ops;
	CHECK(!mount(0) && !v.readonly && !v.repairs && !v.mended && sim.ops == ops);
	CHECK(tree("") == now);
}

static void sweep(int s, const image_t *start, int reclaims) {
	load(start);
	CHECK(!mount(0) && !v.readonly);
	uint64_t before = tree("");
	nstates = 0;
	recording = 1;
	CHECK(!step(s));
	recording = 0;
	/* The run to be cut makes no more calls than this one. */
	load(start);
	CHECK(!mount(0));
	long ops = sim.ops;
	CHECK(!step(s));
	long count = sim.ops - ops, again = 0, mended = 0, torn = 0;
	for (long cut = 0; cut <= count; cut++)
		for (int tear = 0; tear <= 2 * SIM_TEARS; tear++) {
			snprintf(context, sizeof(context), "%s piece %u step %d%s cut %ld of %ld tear %d", layouts[cfg.layout],
			         (unsigned)cfg.chunk_size, s, reclaims ? " reclaiming" : "", cut, count, tear);
			load(start);
			CHECK(!mount(0) && !v.readonly);
			sim_cut(&sim, sim.ops + cut);
			sim.tear = tear > SIM_TEARS ? tear - SIM_TEARS : tear;
			(void)step(s);
			uint32_t in_erase = sim.torn;
			sim_cut(&sim, -1);
			if (tear && !in_erase)
				break;
			torn += in_erase != 0;
			/* The stock firmware leaves the state C0 before the erase, where the driver clears it. */
			if (tear > SIM_TEARS) {
				uint8_t *h = sim.data + in_erase * sim.block_size - (cfg.layout == SIEFFS_LAYOUT_ELKA ? 32 : sim.block_size);
				if (!memcmp(h, "FFS\0\0\0\0", 8))
					memcpy(h + 12, "\xC0\xFF\xFF\xFF", 4);
			}
			image_t left = save();
			ops = sim.ops;
			CHECK(!mount(1) && v.readonly);
			(void)tree("");
			CHECK(sim.ops == ops);
			CHECK(!mount_torn(tear));
			long repair = sim.ops - ops;
			recovered(before);
			CHECK(!put("after", 9, 700));
			CHECK(!sieffs_unlink(&v, "after"));
			mended += repair != 0;
			/* The mount that repairs is cut in turn. */
			for (long k = 0; k < repair; k += 1 + (reclaims ? repair / 6 : 0), again++) {
				load(&left);
				sim_cut(&sim, sim.ops + k);
				sim.tear = (int)(k + cut) % (SIM_TEARS + 1);
				(void)mount(0);
				sim_cut(&sim, -1);
				CHECK(!mount_torn(tear));
				recovered(before);
			}
			drop(&left);
		}
	sim.tear = 0;
	printf("%s piece %u step %2d%s: %ld cuts, %ld of an erase, %ld repaired, %ld repairs cut\n", layouts[cfg.layout],
	       (unsigned)cfg.chunk_size, s, reclaims ? " reclaiming" : "", count + 1, torn, mended, again);
}

static void cuts(unsigned shard, unsigned shards) {
	int elka = cfg.layout == SIEFFS_LAYOUT_ELKA, reclaimed = 0;
	for (int s = 0; s < STEPS; s++) {
		if ((unsigned)s % shards != shard)
			continue;
		snprintf(context, sizeof(context), "%s step %d", layouts[cfg.layout], s);
		sim_init(&sim, elka ? 65536 : 32768, 5, elka ? SIM_REGION_RULES : 0);
		prepare();
		CHECK(!sieffs_unmount(&v));
		image_t start = save();
		sweep(s, &start, 0);
		drop(&start);
		/* Again from a volume so worn that the step has to reclaim a block. */
		memset(sim.data, 0xff, sim.size);
		memset(sim.mode, 0, sim.size / SIM_REGION_SIZE + 1);
		prepare();
		for (unsigned i = 0; i < 400; i++) {
			CHECK(!put("filler", i % 90, 100 + i * 37 % 1200));
			CHECK(!sieffs_unmount(&v));
			start = save();
			long erases = sim.erases;
			CHECK(!mount(0));
			int r = step(s);
			CHECK(!r);
			erases = sim.erases - erases;
			(void)sieffs_unmount(&v);
			load(&start);
			if (erases) {
				sweep(s, &start, 1);
				reclaimed = 1;
				drop(&start);
				break;
			}
			drop(&start);
			CHECK(!mount(0));
		}
		sim_free(&sim);
	}
	CHECK(reclaimed);
}

/* A rename does all of its work or none. */
static int move(const char *from, const char *to_path) {
	uint64_t before = tree("");
	int r = sieffs_rename(&v, from, to_path);
	CHECK(!v.readonly);
	if (r)
		CHECK((r == SIEFFS_ERR_NOSPC || r == SIEFFS_ERR_NOENT || r == SIEFFS_ERR_EXIST) && tree("") == before);
	return r;
}

/* The same rename with the power cut in it: the replay has no more room than the rename had. */
static void move_cut(const char *from, const char *to_path, long after) {
	uint64_t before = tree("");
	CHECK(!sieffs_unmount(&v));
	image_t start = save();
	CHECK(!mount(0));
	long ops = sim.ops;
	int r = sieffs_rename(&v, from, to_path);
	uint64_t done = tree("");
	ops = sim.ops - ops;
	CHECK(!r || done == before);
	load(&start);
	CHECK(!mount(0));
	sim_cut(&sim, sim.ops + (ops ? after % ops : 0));
	(void)sieffs_rename(&v, from, to_path);
	sim_cut(&sim, -1);
	CHECK(!mount(0) && !v.readonly);
	uint64_t now = tree("");
	CHECK(now == before || now == done);
	drop(&start);
}

/* A rename as an earlier version did it, each write taking what room there is: 1 when one was
 * refused and the volume left with an active journal. */
static int move_unreserved(unsigned dir, const char *from, const char *to_name) {
	char parent[16];
	path_t p = {.dir = cfg.layout == SIEFFS_LAYOUT_SGOLD ? 6 : ROOT_ID};
	sieffs_hdr_t h;
	uint32_t d, slot;
	snprintf(parent, sizeof(parent), "dir%u", dir);
	CHECK(!nm_from_utf8(parent, &p.name) && !lookup(&v, &p, &h, &d, &slot, NULL));
	p.dir = h.id;
	CHECK(!nm_from_utf8(from, &p.name));
	if (lookup(&v, &p, &h, &d, &slot, NULL))
		return 0;
	CHECK(!nm_from_utf8(to_name, &p.name));
	uint8_t j[160];
	memset(j, 0xff, sizeof(j));
	int r;
	if (cfg.layout == SIEFFS_LAYOUT_SGOLD) {
		rec_loc_t loc;
		uint32_t off = 0;
		CHECK(!st_locate(&v, 1, &loc) && !st_read_record(&v, &loc, 0, j, 80));
		while (!j[off])
			off += 4;
		j[off] = 0x55, j[off + 1] = 0x0b, j[off + 2] = (uint8_t)h.id, j[off + 3] = (uint8_t)(h.id >> 8);
		r = st_patch_record(&v, &loc, off, j + off, 4);
	} else {
		j[0] = j[1] = 0x33, j[2] = 4, j[3] = 0;
		j[4] = (uint8_t)h.id, j[5] = (uint8_t)(h.id >> 8), j[6] = j[7] = 0;
		r = st_write_record(&v, 1, j, sizeof(j));
		if (r)
			return 0;
	}
	h.name = p.name;
	if (!r)
		r = cfg.layout == SIEFFS_LAYOUT_SGOLD ? sg_entry(&v, d, slot, 0, NULL) : dir_replace(&v, d, slot, h.id, 0, NULL);
	if (!r)
		r = cfg.layout == SIEFFS_LAYOUT_SGOLD ? sg_hdr_write(&v, &h) : obj_hdr_write(&v, &h);
	if (!r)
		r = cfg.layout == SIEFFS_LAYOUT_SGOLD ? sg_entry(&v, d, slot, h.id, &h.name) : dir_replace(&v, d, slot, 0, h.id, &h.name);
	CHECK(!r || r == SIEFFS_ERR_NOSPC);
	return r != 0;
}

static uint32_t state;
static unsigned rnd(unsigned n) {
	state = state * 1103515245u + 12345;
	return (state >> 16) % n;
}

static void full(unsigned first, unsigned seeds) {
	int elka = cfg.layout == SIEFFS_LAYOUT_ELKA;
	long moves = 0, refused = 0, cut = 0, stuck = 0;
	for (unsigned seed = first; seed < first + seeds; seed++) {
		char p[SIEFFS_PATH_MAX], q[SIEFFS_PATH_MAX], name[120];
		static uint8_t have[400];
		memset(have, 0, sizeof(have));
		state = seed;
		sim_init(&sim, elka ? 65536 : 32768, 5, elka ? SIM_REGION_RULES : 0);
		CHECK(!mount(0) && !sieffs_format(&v));
		for (unsigned i = 0; i < 4; i++) {
			snprintf(p, sizeof(p), "dir%u", i);
			CHECK(!sieffs_mkdir(&v, p));
		}
		for (unsigned i = 0; i < 1200; i++) {
			unsigned op = rnd(12), k = rnd(12);
			snprintf(context, sizeof(context), "%s seed %u step %u op %u", layouts[cfg.layout], seed, i, op);
			snprintf(p, sizeof(p), "dir%u/set%u", k % 4, k);
			if (op < 4) {
				unsigned n = rnd(400);
				snprintf(q, sizeof(q), "dir%u/f%u", n % 4, n);
				if (!put(q, n % 90, rnd(3) ? rnd(600) : rnd(9000))) {
					have[n] = 1;
				} else {
					/* Full: a little goes. */
					have[n] = have[n] && sieffs_unlink(&v, q);
					for (unsigned j = 0; j < 2; j++) {
						n = rnd(400);
						for (unsigned t = 0; t < 400 && !have[n]; t++)
							n = (n + 1) % 400;
						snprintf(q, sizeof(q), "dir%u/f%u", n % 4, n);
						if (have[n] && !sieffs_unlink(&v, q))
							have[n] = 0;
					}
				}
			} else if (op < 8) {
				/* A failed one keeps its new contents under the other name until the next. */
				(void)replace(p, k, 1 + rnd(1200));
			} else {
				unsigned len = 10 + rnd(109);
				memset(name, 'n', len);
				name[len] = 0;
				snprintf(q, sizeof(q), "dir%u/%s", rnd(4), name);
				if (op == 11) {
					move_cut(p, q, rnd(1000));
					cut++;
					(void)sieffs_rename(&v, q, p);
				} else if (op == 10) {
					/* Take the last of the room, for the rename to run out of it. */
					for (unsigned j = 0; j < 40; j++) {
						snprintf(q, sizeof(q), "dir%u/x%u", j % 4, j);
						if (put(q, j, 1 + rnd(200)))
							break;
					}
					(void)replace(p, k, 1 + rnd(300));
					snprintf(q, sizeof(q), "dir%u/%s", k % 4, name);
					stuck += move_unreserved(k % 4, strchr(p, '/') + 1, name);
					CHECK(!mount(0) && !v.readonly);
					(void)sieffs_rename(&v, q, p);
					for (unsigned j = rnd(2); j < 40; j += 2) {
						char x[16];
						snprintf(x, sizeof(x), "dir%u/x%u", j % 4, j);
						(void)sieffs_unlink(&v, x);
					}
				} else {
					int r = move(p, q);
					moves++;
					refused += r == SIEFFS_ERR_NOSPC;
					if (!r && move(q, p))
						(void)sieffs_unlink(&v, q);
				}
				(void)sieffs_unlink(&v, q);
			}
			CHECK(!v.readonly && !sim.failed);
		}
		uint64_t now = tree("");
		CHECK(!mount(0) && !v.readonly && tree("") == now);
		sim_free(&sim);
	}
	printf("%s: %u nearly full volumes from seed %u, %ld moves (%ld refused), %ld cut, %ld stuck before\n",
	       layouts[cfg.layout], seeds, first, moves, refused, cut, stuck);
}

/* ---------------------------------------------------------------- SGOLD images edited by hand */

static uint8_t *record(uint32_t id) {
	rec_loc_t loc;
	CHECK(!st_locate(&v, id, &loc));
	return sim.data + loc.block * sim.block_size + loc.data;
}

static void delete(uint32_t id) {
	rec_loc_t loc;
	CHECK(!st_locate(&v, id, &loc));
	sim.data[loc.block * sim.block_size + loc.fit] = 0;
}

static uint32_t file_id(const char *path, uint32_t *next) {
	sieffs_hdr_t h;
	uint32_t d;
	CHECK(!sg_lookup(&v, path, &h, &d));
	if (next)
		*next = h.next;
	return h.id;
}

/* The slot of a name in the root's first record of entries. */
static uint8_t *slot_of(const char *path) {
	uint32_t id = file_id(path, NULL);
	uint8_t *e = record(7);
	while ((uint32_t)(e[0] | e[1] << 8) != id)
		e += 4;
	return e;
}

enum { DAMAGES = 15, MENDS = 15 };

static void damage(int i) {
	uint32_t next, id = file_id("long", &next);
	uint8_t *b;
	switch (i) {
		case 0: slot_of("a")[2] ^= 1; break;                            /* a wrong hash */
		case 1: delete(file_id("a", NULL)); break;                      /* an entry without its header */
		case 2: memset(slot_of("a"), 0, 4); memset(slot_of("long"), 0, 4); delete(next); break; /* two lost files, one not whole */
		case 3: record(id)[14] = 2; record(id)[15] = 0; break;          /* a link no part answers */
		case 4: delete(next); break;                                    /* a part that is gone */
		case 5: delete(next + 1); break;                                /* its data */
		case 6: record(next)[12] ^= 2; break;                           /* a back link */
		case 7: memset(sim.data + 2 * sim.block_size, 0xff, 2 * sim.block_size); break;
		case 8: memcpy(sim.data + 3 * sim.block_size, "OTHER\0\0", 8); break;
		case 9: record(1)[0] = 0x55; record(1)[1] = 5; record(1)[2] = 8; record(1)[3] = 0; break; /* stock's */
		case 10: record(1)[0] = 0x33; record(1)[1] = 0x0b; record(1)[2] = (uint8_t)id; record(1)[3] = 0; break;
		case 11: delete(1); break;
		case 12: b = slot_of("dir"); memset(b, 0, 4); break;            /* a lost directory with a file */
		case 13:                                                        /* a move over a taken name */
			b = record(1);
			b[0] = 0x55, b[1] = 0x0b, b[2] = (uint8_t)file_id("a", NULL), b[3] = 0;
			memset(slot_of("a"), 0, 4);
			record(file_id("b", NULL))[16] = 'a';
			break;
		case 14: delete(id + 1); break;                                 /* a first piece that is gone */
	}
}

/* What a cut leaves that stops half way through an operation of the flash, or that an earlier
 * version of the driver left. */
static void torn(int i) {
	uint32_t next, id = file_id("long", &next);
	uint8_t *j = record(1), *h = record(id);
	switch (i) {
		case 0: h[14] |= 0x40; break;                          /* a link not all programmed */
		case 1: h[15] = 0xff; break;
		case 2: j[1] = 0x0b; break;                            /* a move prepared, not all of it */
		case 3: j[1] = 0x4b; break;
		case 4: j[1] = 0x0b; j[2] = 8; j[3] = 0; break;
		case 5: j[0] = 0x75; j[1] = 0x0b; j[2] = (uint8_t)id; j[3] = 0; break; /* its state on the way to 55 */
		case 6: j[0] = 0x15; j[1] = 0x0b; j[2] = (uint8_t)id; j[3] = 0; break; /* and to 0 */
		case 7: case 8: memset(sim.data + (sim.nblocks - 1) * sim.block_size, i == 7 ? 0xff : 0, 64); break; /* an erase */
		case 9: memset(slot_of("a"), 0, 4); break;             /* a deletion after its entry */
		case 10: h[14] = h[15] = 0xff; break;                  /* a truncation that ended the chain */
		case 11: j[0] = 0x55; j[1] = 0x0b; j[2] = (uint8_t)id; j[3] = 0; memset(slot_of("long"), 0, 4); break;
		case 12: memset(j, 0, 76); j[76] = 0x55; j[77] = 0x0b; j[78] = (uint8_t)id; j[79] = 0; break;
		case 13: j[3] = 0; break;
		case 14: h[14] = h[15] = 0xff; delete(next + 1); break; /* and began to delete the rest */
	}
}

static void damages(void) {
	cfg.layout = SIEFFS_LAYOUT_SGOLD;
	cfg.chunk_size = 1024;
	sim_init(&sim, 32768, 6, 0);
	CHECK(!mount(0) && !sieffs_format(&v));
	CHECK(!put("a", 1, 50) && !put("b", 2, 60) && !put("long", 3, 3000));
	CHECK(!sieffs_mkdir(&v, "dir") && !put("dir/in", 4, 70));
	CHECK(!sieffs_unmount(&v));
	image_t start = save();
	for (int i = 0; i < DAMAGES; i++) {
		snprintf(context, sizeof(context), "damage %d", i);
		load(&start);
		CHECK(!mount(0));
		damage(i);
		long ops = sim.ops;
		for (int readonly = 0; readonly < 2; readonly++) {
			int r = mount(readonly);
			CHECK(r || v.readonly);
			CHECK(sieffs_format(&v) && sieffs_mkdir(&v, "z") && sim.ops == ops);
		}
	}
	for (int i = 0; i < MENDS; i++) {
		snprintf(context, sizeof(context), "mend %d", i);
		load(&start);
		CHECK(!mount(0));
		uint64_t whole = tree("");
		torn(i);
		long ops = sim.ops;
		CHECK(!mount(1) && v.readonly && sim.ops == ops);
		/* A flash that takes nothing, such as FW89's before every volume is checked. */
		sim_cut(&sim, 0);
		CHECK(!mount(0) && v.readonly && (v.mended || v.repairs) && sim.ops == ops);
		sim_cut(&sim, -1);
		CHECK(!mount(0) && !v.readonly && v.mended && sim.ops > ops && !sim.failed);
		sieffs_stat_t st;
		if (i == 9)
			CHECK(sieffs_stat(&v, "a", &st) == SIEFFS_ERR_NOENT);
		else if (i == 14)
			CHECK(!sieffs_stat(&v, "long", &st) && st.size == cfg.chunk_size);
		else
			CHECK(tree("") == whole);
		whole = tree("");
		ops = sim.ops;
		CHECK(!mount(0) && !v.readonly && !v.mended && !v.repairs && sim.ops == ops && tree("") == whole);
		CHECK(!sieffs_rename(&v, "b", "dir/b") && !put("more", 5, 5000));
	}
	drop(&start);
	sim_free(&sim);
	printf("SGOLD: %d damaged volumes refused, %d interrupted ones mended\n", DAMAGES, MENDS);
}

/* A move prepared in part, whose closing by the mount stops in turn between the bits of a program. */
static void closings(void) {
	static const uint8_t half[4] = {0xff, 0x5f, 0xdf, 0x57}, none[4] = {0xff, 0x0b, 0, 0};
	long n = 0;
	cfg.layout = SIEFFS_LAYOUT_SGOLD;
	cfg.chunk_size = 1024;
	sim_init(&sim, 32768, 6, 0);
	CHECK(!mount(0) && !sieffs_format(&v) && !put("a", 1, 50) && !sieffs_unmount(&v));
	image_t start = save();
	for (int entry = 0; entry < 20; entry += 9)
		for (int step = 0; step < 4; step++)
			for (int bits = 0; bits < 256; bits++) {
				snprintf(context, sizeof(context), "closing entry %d step %d bits %02x", entry, step, bits);
				load(&start);
				CHECK(!mount(0));
				uint8_t *j = record(1);
				memset(j, 0, 4 * (size_t)entry);
				j += 4 * entry;
				memcpy(j, half, 4);
				if (step < 3) {
					/* on the way to FF 0B 00 00 */
					j[1 + step] = (uint8_t)((half[1 + step] & bits) | none[1 + step]);
				} else {
					memcpy(j, none, 4);
					j[0] = (uint8_t)bits;
				}
				CHECK(!mount(0) && !v.readonly && !sim.failed);
				CHECK(!mount(0) && !v.readonly && !v.mended);
				CHECK(!sieffs_rename(&v, "a", "b") && !mount(0) && !v.readonly && !v.mended);
				n++;
			}
	/* The mount takes those steps in that order. */
	load(&start);
	CHECK(!mount(0));
	memcpy(record(1), half, 4);
	sim_cut(&sim, sim.ops + 1);
	CHECK(!mount(0) && v.readonly);
	sim_cut(&sim, -1);
	CHECK(!mount(1) && !memcmp(record(1), none, 4));
	drop(&start);
	sim_free(&sim);
	printf("SGOLD: %ld stopped closings of a journal entry mended\n", n);
}

int main(int argc, char **argv) {
	for (unsigned i = 0; i < sizeof(data); i++)
		data[i] = (uint8_t)(i * 7 + i / 251);
	if (argc == 2 && !strcmp(argv[1], "damage")) {
		damages();
		closings();
		return 0;
	}
	if (argc < 5 || atoi(argv[2]) < 0 || atoi(argv[2]) > 2)
		return 2;
	cfg.layout = (sieffs_layout_t)atoi(argv[2]);
	if (!strcmp(argv[1], "cuts") && argc == 6) {
		cfg.chunk_size = (uint32_t)atoi(argv[3]);
		cuts((unsigned)atoi(argv[4]), (unsigned)atoi(argv[5]));
	} else if (!strcmp(argv[1], "full")) {
		cfg.chunk_size = cfg.layout == SIEFFS_LAYOUT_SGOLD ? 1024 : 2048;
		full((unsigned)atoi(argv[3]), (unsigned)atoi(argv[4]));
	} else {
		return 2;
	}
	return 0;
}
