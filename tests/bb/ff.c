/* SPDX-License-Identifier: MIT */
#include <stdlib.h>
#include <string.h>
#include "ff.h"

static ff_t *self(sieffs_flash_t *f) {
	return (ff_t *)f->ctx;
}

static void logop(ff_t *ff, char type, uint32_t off, uint32_t len, const uint8_t *buf) {
	ff_logent_t *e = &ff->log[ff->log_pos++ % 32];
	e->type = type;
	e->off = off;
	e->len = len;
	memset(e->first, 0, sizeof(e->first));
	if (buf)
		memcpy(e->first, buf, len < 8 ? len : 8);
}

static uint64_t fnv(const uint8_t *b, uint32_t n) {
	uint64_t h = 0xcbf29ce484222325ull;
	for (uint32_t i = 0; i < n; i++) {
		h ^= b[i];
		h *= 0x100000001b3ull;
	}
	return h;
}

static void record(ff_t *ff, char type, uint32_t off, uint32_t len, const uint8_t *buf) {
	if (!ff->rec)
		return;
	if (ff->nrecs == ff->caprecs) {
		ff->caprecs = ff->caprecs ? ff->caprecs * 2 : 256;
		ff->recs = realloc(ff->recs, (size_t)ff->caprecs * sizeof(*ff->recs));
	}
	ff->recs[ff->nrecs].type = type;
	ff->recs[ff->nrecs].off = off;
	ff->recs[ff->nrecs].len = len;
	ff->recs[ff->nrecs].hash = buf ? fnv(buf, len) : 0;
	ff->nrecs++;
}

/* Whether this operation is the one the armed fault fires on. */
static int fires(ff_t *ff, char type, uint32_t off, uint32_t len, const uint8_t *buf) {
	int is_read = type == 'r';
	if (ff->kind == FF_NONE || ff->fired)
		return 0;
	if ((ff->kind == FF_READ_FAIL || ff->kind == FF_READ_FLIP) != is_read)
		return 0;
	if (ff->kind == FF_PROG_FAIL || ff->kind == FF_PROG_PARTIAL)
		if (type != 'p')
			return 0;
	if (ff->kind == FF_ERASE_FAIL || ff->kind == FF_ERASE_PARTIAL)
		if (type != 'e')
			return 0;
	if (ff->pred && !ff->pred(ff, type, off, len, buf))
		return 0;
	return ff->seen++ == ff->at;
}

void ff_recompute_modes(ff_t *ff, uint32_t from, uint32_t len) {
	nor_sim_t *s = &ff->sim;
	if (!(s->flags & SIM_REGION_RULES))
		return;
	for (uint32_t r = from / SIM_REGION_SIZE; r < (from + len + SIM_REGION_SIZE - 1) / SIM_REGION_SIZE && r < s->size / SIM_REGION_SIZE; r++) {
		int any = 0, any_b = 0;
		for (uint32_t a = r * SIM_REGION_SIZE; a < (r + 1) * SIM_REGION_SIZE; a++) {
			if (s->data[a] != 0xFF) {
				any = 1;
				if (a % 32 >= 16)
					any_b = 1;
			}
		}
		s->mode[r] = any ? (any_b ? 2 : 1) : 0;
	}
}

/* A program the power or the chip stopped part way: a prefix, or some of the bits. Only bits the
 * program clears are cleared. */
static void partial_program(ff_t *ff, uint32_t off, uint32_t len, const uint8_t *buf) {
	rng_t r;
	uint8_t *d = ff->sim.data + off;
	rng_seed(&r, ff->fault_seed);
	if (off > ff->sim.size || len > ff->sim.size - off)
		return;
	/* BB_TORN=1: a prefix of the bytes only; 2: a subset of the bits only; else either. */
	int mode = bb_env_int("BB_TORN", 0);
	int prefix = rng_chance(&r, 60);
	if (mode)
		prefix = mode == 1;
	if (prefix) {
		uint32_t n = len ? rng_below(&r, len) : 0;
		if (rng_chance(&r, 50))
			n &= ~1u;
		for (uint32_t i = 0; i < n; i++)
			d[i] &= buf[i];
	} else {
		for (uint32_t i = 0; i < len; i++)
			d[i] &= (uint8_t)(buf[i] | (uint8_t)rng_next(&r));
	}
	ff_recompute_modes(ff, off, len);
}

static void partial_erase(ff_t *ff, uint32_t block) {
	rng_t r;
	uint8_t *d = ff->sim.data + (size_t)block * ff->block_size;
	rng_seed(&r, ff->fault_seed);
	/* Half the time the cut comes while the chip still clears the cells, or has just done it. */
	if (rng_below(&r, 2)) {
		sim_tear_erase(d, ff->block_size, (int)rng_range(&r, 1, SIM_TEARS));
		ff_recompute_modes(ff, block * ff->block_size, ff->block_size);
		return;
	}
	uint32_t pct = rng_range(&r, 5, 95);
	for (uint32_t i = 0; i < ff->block_size; i++)
		if (rng_below(&r, 100) < pct)
			d[i] = 0xFF;
		else
			d[i] |= (uint8_t)rng_next(&r);
	ff_recompute_modes(ff, block * ff->block_size, ff->block_size);
}

static int ff_read(sieffs_flash_t *f, uint32_t off, void *buf, uint32_t len) {
	ff_t *ff = self(f);
	int fire = fires(ff, 'r', off, len, NULL);
	ff->reads++;
	logop(ff, 'r', off, len, NULL);
	if (fire && ff->kind == FF_READ_FAIL) {
		ff->fired = 1;
		if (ff->sticky) {
			ff->sticky_lo = off;
			ff->sticky_hi = off + (len ? len : 1);
		}
		return SIEFFS_ERR_IO;
	}
	if (ff->sticky && ff->fired && off < ff->sticky_hi && off + len > ff->sticky_lo)
		return SIEFFS_ERR_IO;
	if (ff->sim.flash.read(&ff->sim.flash, off, buf, len))
		return SIEFFS_ERR_IO;
	if (fire && ff->kind == FF_READ_FLIP && len) {
		rng_t r;
		rng_seed(&r, ff->fault_seed);
		ff->fired = 1;
		((uint8_t *)buf)[rng_below(&r, len)] ^= (uint8_t)(1u << rng_below(&r, 8));
	}
	return 0;
}

/* D3's hazard: a program that clears a live id word (neither erased nor 0) to 0 while the hash
 * word beside it stays live. old holds the bytes of [off, off + len) before the program. */
static void d3_scan(ff_t *ff, uint32_t off, uint32_t len, const uint8_t *old) {
	const uint8_t *d = ff->sim.data;
	for (uint32_t p = off & ~1u; p + 4 <= off + len && p + 8 <= ff->sim.size; p += 2) {
		const uint8_t *o = old + (p - off);
		if (p < off || (d[p] | d[p + 1] | d[p + 2] | d[p + 3]))
			continue;
		if ((o[0] & o[1] & o[2] & o[3]) == 0xFF || !(o[0] | o[1] | o[2] | o[3]))
			continue;
		uint16_t h = (uint16_t)(d[p + 4] | d[p + 5] << 8);
		if (d[p + 6] == 0xFF && d[p + 7] == 0xFF && h != 0 && h != 0xFFFF) {
			ff->d3_hazards++;
			ff->d3_where = p;
		}
	}
}

static int ff_program(sieffs_flash_t *f, uint32_t off, const void *buf, uint32_t len) {
	ff_t *ff = self(f);
	const uint8_t *b = buf;
	int fire;
	logop(ff, 'p', off, len, b);
	if (ff->cut)
		return SIEFFS_ERR_IO;
	fire = fires(ff, 'p', off, len, b);
	if (fire && ff->kind == FF_CUT) {
		ff->fired = 1;
		ff->cut = 1;
		return SIEFFS_ERR_IO;
	}
	ff->ops++;
	ff->programs++;
	record(ff, 'p', off, len, b);
	if (fire) {
		ff->fired = 1;
		switch (ff->kind) {
		case FF_PROG_FAIL:
			return SIEFFS_ERR_IO;
		case FF_PROG_PARTIAL:
			partial_program(ff, off, len, b);
			return SIEFFS_ERR_IO;
		case FF_TORN_CUT:
			partial_program(ff, off, len, b);
			ff->cut = 1;
			return SIEFFS_ERR_IO;
		default:
			break;
		}
	}
	uint8_t old[512];
	/* A directory entry is cleared in programs of at most 8 bytes (D3); a longer program clearing a
	 * word is something else (an entry a mount zeroes, W2). */
	int scan = len <= 8 && off <= ff->sim.size && len <= ff->sim.size - off;
	if (scan)
		memcpy(old, ff->sim.data + off, len);
	if (ff->sim.flash.program(&ff->sim.flash, off, buf, len))
		return SIEFFS_ERR_IO;
	ff->bytes_programmed += len;
	if (scan)
		d3_scan(ff, off, len, old);
	return 0;
}

static int ff_erase(sieffs_flash_t *f, uint32_t block) {
	ff_t *ff = self(f);
	int fire;
	logop(ff, 'e', block, 0, NULL);
	if (ff->cut)
		return SIEFFS_ERR_IO;
	fire = fires(ff, 'e', block * ff->block_size, ff->block_size, NULL);
	if (fire && ff->kind == FF_CUT) {
		ff->fired = 1;
		ff->cut = 1;
		return SIEFFS_ERR_IO;
	}
	ff->ops++;
	ff->erases++;
	record(ff, 'e', block, 0, NULL);
	if (fire && ff->sticky)
		ff->sticky_lo = block;
	/* A sticky erase fault: the block never erases again. */
	if (!fire && ff->sticky && ff->fired && (ff->kind == FF_ERASE_FAIL || ff->kind == FF_ERASE_PARTIAL) && block == ff->sticky_lo)
		fire = 1;
	if (fire) {
		ff->fired = 1;
		switch (ff->kind) {
		case FF_ERASE_FAIL:
			return SIEFFS_ERR_IO;
		case FF_ERASE_PARTIAL:
			partial_erase(ff, block);
			return SIEFFS_ERR_IO;
		case FF_TORN_CUT:
			partial_erase(ff, block);
			ff->cut = 1;
			return SIEFFS_ERR_IO;
		default:
			break;
		}
	}
	if (ff->sim.flash.erase(&ff->sim.flash, block))
		return SIEFFS_ERR_IO;
	if (block < ff->nblocks)
		ff->erase_count[block]++;
	return 0;
}

void ff_init(ff_t *ff, uint32_t block_size, uint32_t nblocks, int region_rules) {
	memset(ff, 0, sizeof(*ff));
	sim_init(&ff->sim, block_size, nblocks, region_rules ? SIM_REGION_RULES : 0);
	ff->sim.silent = 1;
	ff->block_size = block_size;
	ff->nblocks = nblocks;
	ff->erase_count = calloc(nblocks, sizeof(long));
	ff->flash = ff->sim.flash;
	ff->flash.ctx = ff;
	ff->flash.read = ff_read;
	ff->flash.program = ff_program;
	ff->flash.erase = ff_erase;
}

void ff_free(ff_t *ff) {
	sim_free(&ff->sim);
	free(ff->erase_count);
	free(ff->recs);
	ff->erase_count = NULL;
	ff->recs = NULL;
}

void ff_arm(ff_t *ff, ff_kind_t kind, long at, uint64_t seed) {
	ff->kind = kind;
	ff->at = at;
	ff->seen = 0;
	ff->fault_seed = seed;
	ff->fired = 0;
	ff->pred = NULL;
	ff->sticky = 0;
}

void ff_disarm(ff_t *ff) {
	ff->kind = FF_NONE;
	ff->pred = NULL;
	ff->sticky = 0;
	ff->fired = 0;
}

void ff_power_on(ff_t *ff) {
	ff->cut = 0;
	ff_disarm(ff);
}

void ff_print_log(ff_t *ff, FILE *out) {
	int n = ff->log_pos < 32 ? ff->log_pos : 32;
	for (int i = 0; i < n; i++) {
		const ff_logent_t *e = &ff->log[(ff->log_pos - n + i) % 32];
		if (e->type == 'e')
			fprintf(out, "    erase block %u\n", e->off);
		else
			fprintf(out, "    %s 0x%x+%u %02x%02x%02x%02x %02x%02x%02x%02x\n", e->type == 'r' ? "read" : "prog", e->off, e->len,
			        e->first[0], e->first[1], e->first[2], e->first[3], e->first[4], e->first[5], e->first[6], e->first[7]);
	}
}

void ff_rec_start(ff_t *ff) {
	ff->rec = 1;
	ff->nrecs = 0;
}

void ff_rec_stop(ff_t *ff) {
	ff->rec = 0;
}

void ff_snap_take(ff_t *ff, ff_snap_t *s) {
	uint32_t modes = ff->sim.size / SIM_REGION_SIZE + 1;
	if (!s->data || s->size != ff->sim.size) {
		ff_snap_free(s);
		s->data = malloc(ff->sim.size);
		s->mode = malloc(modes);
		s->erase_count = malloc(ff->nblocks * sizeof(long));
		s->size = ff->sim.size;
		s->nblocks = ff->nblocks;
	}
	memcpy(s->data, ff->sim.data, ff->sim.size);
	memcpy(s->mode, ff->sim.mode, modes);
	memcpy(s->erase_count, ff->erase_count, ff->nblocks * sizeof(long));
}

void ff_snap_restore(ff_t *ff, const ff_snap_t *s) {
	memcpy(ff->sim.data, s->data, ff->sim.size);
	memcpy(ff->sim.mode, s->mode, ff->sim.size / SIM_REGION_SIZE + 1);
	memcpy(ff->erase_count, s->erase_count, ff->nblocks * sizeof(long));
}

void ff_snap_free(ff_snap_t *s) {
	free(s->data);
	free(s->mode);
	free(s->erase_count);
	memset(s, 0, sizeof(*s));
}

void ff_load(ff_t *ff, const uint8_t *img) {
	memcpy(ff->sim.data, img, ff->sim.size);
	if (ff->sim.flags & SIM_REGION_RULES)
		ff_recompute_modes(ff, 0, ff->sim.size);
}
