/* SPDX-License-Identifier: MIT */
/*
 * A model of the stock firmware's mount (FFS_ScanAndMountPartition, a0573218, in the EL71's
 * Ghidra program), written from its decompilation and kept apart from the driver's code: the
 * driver is checked against it, so it shares nothing with it but the layout's sizes.
 */
#include <stdio.h>
#include <string.h>
#include "fw_model.h"

#define ELKA_UNIT 32u

typedef struct {
	const uint8_t *flash;
	uint32_t bs;
	int elka;
	/* Per block, as memman_account_eit_entry sums it: the next free FIT slot, the end of the
	 * data area, the storage of the valid records. */
	uint32_t next_free[1024], data_end[1024], valid[1024];
	uint32_t id_limit;
} vol_t;

static uint32_t get32(const uint8_t *b) {
	return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

/* FUN_a0573020: a state word rounded to the state of its highest cleared bit's pair. */
static uint32_t fw_round(uint32_t v) {
	uint32_t c = ~v, h = 0;
	int level;
	if (!c)
		return 0xFFFFFFFFu;
	while (c >> 1) {
		c >>= 1;
		h++;
	}
	level = (int)(h | 1u);
	return level < 31 ? ~((1u << (level + 1)) - 1u) : 0;
}

static uint32_t head_size(const vol_t *v, uint32_t size) {
	uint32_t tail = size & 0x3FFu;
	if (!v->elka)
		return size;
	if (size <= 0x200u)
		return 0;
	if ((size & 0x1C00u) && tail && tail <= 0x200u)
		return size & ~0x3FFu;
	return size;
}

static uint32_t fit_size(const vol_t *v, uint32_t size) {
	uint32_t head = head_size(v, size);
	if (!v->elka)
		return 16;
	if (head == size)
		return ELKA_UNIT;
	return (1 + (size - head + 15) / 16) * ELKA_UNIT;
}

static uint32_t data_size(const vol_t *v, uint32_t size) {
	if (!v->elka)
		return size;   /* the firmware packs records byte by byte; the driver starts each on a word */
	return (head_size(v, size) + 0x3FFu) & ~0x3FFu;
}

/* memman_get_entry_storage_size: what a record takes of its block. */
static uint32_t storage(const vol_t *v, uint32_t size) {
	return v->elka ? fit_size(v, size) + data_size(v, size) : size + 16;
}

static int size_ok(const vol_t *v, uint32_t size) {
	return size <= (v->elka ? 0x1000u : 0xFFFFu);
}

static uint32_t unit(const vol_t *v) {
	return v->elka ? ELKA_UNIT : 16u;
}

static uint32_t top(const vol_t *v) {
	return v->elka ? v->bs - 2 * ELKA_UNIT : v->bs - 16;
}

static void fatal(fw_result_t *r, int code, const char *fmt, uint32_t a, uint32_t b) {
	if (r->fatal)
		return;
	r->fatal = code;
	snprintf(r->why, sizeof(r->why), fmt, a, b);
}

/* One block's FIT from its top entry down, as the firmware walks it. gc says it is the block
 * being reclaimed, walked last. */
static void walk(vol_t *v, uint32_t bi, int gc, uint32_t gc_block, int *dup_seen,
                 uint32_t *inc_block, uint32_t *inc_fit, uint32_t *inc_state, uint32_t *inc_size,
                 int *held, fw_result_t *r) {
	const uint8_t *b = v->flash + (size_t)bi * v->bs;
	uint32_t off = top(v), lowest = 0, data_end = v->elka ? 0 : 16;
	int any = 0;

	while (off >= unit(v) && off + 16 <= v->bs) {
		uint32_t raw = get32(b + off), st = fw_round(raw), m, id, size;
		if (st == 0xFFFFFFFFu)
			break;
		if (st != raw)
			r->roundings++;
		m = st & 0xAAAAAAAAu;
		id = get32(b + off + 4) & 0xFFFFFFu;
		size = get32(b + off + 8);
		any = 1;
		lowest = off;
		if (m == 0xAAAAAAA8u || m == 0xAAAAAAA0u) {
			/* A write a cut of power stopped. In the block being reclaimed it cannot be; anywhere
			 * else it must be the last entry of its block. */
			if (gc) {
				fatal(r, 0xb4, "an entry at FC or F0 in the block being reclaimed, %u at 0x%x", bi, off);
				return;
			}
			r->incomplete++;
			*inc_block = bi;
			*inc_fit = off;
			*inc_state = m;
			*inc_size = size;
			if (!size_ok(v, size)) {
				/* An entry with its state alone: what follows cannot be found from it; the
				 * firmware's own writes leave it last. */
				break;
			}
			{
				uint32_t next = off - fit_size(v, size);
				if (next >= unit(v) && fw_round(get32(b + next)) != 0xFFFFFFFFu)
					fatal(r, 0xb1, "an entry under one at FC or F0, block %u at 0x%x", bi, next);
			}
		} else if (m == 0xAAAAAA00u) {
			/* deleted */
		} else if (m == 0xAAAAAA80u) {
			if (!size_ok(v, size)) {
				fatal(r, 0x86, "a valid entry of size %u at 0x%x", size, off);
				return;
			}
			/* Its id is looked up in the volume's index, which holds the drive's ids (F11). */
			if (v->id_limit && id >= v->id_limit) {
				fatal(r, 0x5, "a valid record of id 0x%x past the drive's ids, block %u", id, bi);
				return;
			}
			if (gc && *inc_block != 0xFFFFFFFFu && !*held) {
				/* The record whose move the cut stopped: the firmware completes it. */
				*held = 1;
				if (*inc_state == 0xAAAAAAA0u && *inc_size != size)
					fatal(r, 0xa4, "the move a cut stopped has size %u, its record %u", *inc_size, size);
				if (id < FW_IDS) {
					r->block[id] = (uint16_t)*inc_block;
					r->fit[id] = *inc_fit;
				}
			} else if (id < FW_IDS && r->block[id] != 0xFFFF) {
				/* Found once already: this one is deleted on the flash. */
				if (!gc) {
					if (*dup_seen)
						fatal(r, 0xb2, "a second id found twice in one mount: %u (block %u)", id, bi);
					*dup_seen = 1;
					if (gc_block != 0xFFFFFFFFu)
						fatal(r, 0xb3, "an id found twice with a block being reclaimed: %u (block %u)", id, bi);
				}
				r->duplicates++;
				r->dup_id = id;
				r->dup_block = bi;
				r->dup_fit = off;
				if (r->block[id] != bi)
					r->cross++;
			} else {
				if (id < FW_IDS) {
					r->block[id] = (uint16_t)bi;
					r->fit[id] = off;
				}
				v->valid[bi] += storage(v, size);
			}
		} else {
			fatal(r, gc ? 0x87 : 0x86, "an entry in state 0x%08x at 0x%x", raw, off);
			return;
		}
		if (size) {
			uint32_t end = get32(b + off + 12) + data_size(v, size);
			if (end > data_end && end <= off)
				data_end = end;
		}
		off -= fit_size(v, size);
	}
	v->next_free[bi] = top(v);
	v->data_end[bi] = data_end;
	if (any) {
		/* The firmware keeps a free slot between its data and its FIT (M2). */
		uint32_t size = get32(b + lowest + 8);
		uint32_t bottom = size_ok(v, size) ? lowest - fit_size(v, size) + unit(v) : lowest;
		if (bottom < data_end + unit(v))
			r->full_blocks++;
		v->next_free[bi] = bottom - unit(v);
	}
}

/* FFS_RecalculateBlockStatistics, as the mount calls it at its end when no block is being
 * reclaimed: the block with the most free room must take the live records of the block the
 * firmware would reclaim next (the one with dead space holding the least, else the least full),
 * or the mount stops with 0x97. */
static void spare_check(vol_t *v, uint32_t nblocks, fw_result_t *r) {
	uint32_t best = 0, best_bi = 0xFFFFFFFFu, dead_min = 0xFFFFFFFFu, live_min = 0xFFFFFFFFu, need;
	for (uint32_t bi = 0; bi < nblocks; bi++) {
		uint32_t f = v->next_free[bi] - v->data_end[bi];
		if (f > best) {
			best = f;
			best_bi = bi;
		}
	}
	for (uint32_t bi = 0; bi < nblocks; bi++) {
		uint32_t used = v->bs - 2 * unit(v) - (v->next_free[bi] - v->data_end[bi]);
		if (bi == best_bi && v->valid[bi])
			continue;
		if (used == v->valid[bi]) {
			if (v->valid[bi] < live_min)
				live_min = v->valid[bi];
		} else if (v->valid[bi] < dead_min) {
			dead_min = v->valid[bi];
		}
	}
	need = dead_min != 0xFFFFFFFFu ? dead_min : live_min;
	r->spare_free = best;
	r->spare_need = need;
	if (best < need)
		fatal(r, 0x97, "no block can take another's live records: %u bytes free at most, %u needed", best, need);
}

void fw_mount(const uint8_t *flash, uint32_t block_size, uint32_t nblocks, sieffs_layout_t layout,
              const char *name, uint32_t scan_first, uint32_t id_limit, fw_result_t *r) {
	static vol_t v;
	memset(&v, 0, sizeof(v));
	v.flash = flash;
	v.bs = block_size;
	v.elka = layout == SIEFFS_LAYOUT_ELKA;
	v.id_limit = id_limit;
	uint8_t want[8] = {0};
	uint32_t gc_block = 0xFFFFFFFFu, inc_block = 0xFFFFFFFFu, inc_fit = 0, inc_state = 0, inc_size = 0;
	int dup_seen = 0, held = 0, formatted = 0;

	memset(r, 0, sizeof(*r));
	for (uint32_t i = 0; i < FW_IDS; i++)
		r->block[i] = 0xFFFF;
	for (uint32_t i = 0; i < nblocks && i < 1024; i++) {
		v.next_free[i] = top(&v);
		v.data_end[i] = v.elka ? 0 : 16;
	}
	for (uint32_t i = 0; i < 8 && name[i]; i++)
		want[i] = (uint8_t)name[i];

	/* The headers: a block not formatted for the volume is formatted; one being reclaimed is
	 * walked last. */
	for (uint32_t k = 0; k < nblocks; k++) {
		uint32_t bi = (scan_first + k) % nblocks;
		const uint8_t *h = flash + (size_t)bi * block_size + (v.elka ? block_size - ELKA_UNIT : 0);
		uint32_t raw = get32(h + 12), st = fw_round(raw), m = st & 0xAAAAAAAAu;
		if (memcmp(h, want, 8)) {
			r->formats++;
			continue;
		}
		if (st != raw)
			r->roundings++;
		if (m == 0xAAAAAA80u) {
			if (gc_block != 0xFFFFFFFFu)
				fatal(r, 0xb0, "two blocks being reclaimed: %u and %u", gc_block, bi);
			gc_block = bi;
			r->reclaim = 1;
			formatted++;
		} else if (m == 0xAAAAAAA0u) {
			formatted++;
		} else {
			r->formats++;
		}
	}
	if (!formatted)
		return;
	for (uint32_t k = 0; k < nblocks; k++) {
		uint32_t bi = (scan_first + k) % nblocks;
		const uint8_t *h = flash + (size_t)bi * block_size + (v.elka ? block_size - ELKA_UNIT : 0);
		uint32_t m = fw_round(get32(h + 12)) & 0xAAAAAAAAu;
		if (bi == gc_block || memcmp(h, want, 8) || m != 0xAAAAAAA0u)
			continue;
		walk(&v, bi, 0, gc_block, &dup_seen, &inc_block, &inc_fit, &inc_state, &inc_size, &held, r);
	}
	if (gc_block != 0xFFFFFFFFu) {
		walk(&v, gc_block, 1, gc_block, &dup_seen, &inc_block, &inc_fit, &inc_state, &inc_size, &held, r);
		return;
	}
	spare_check(&v, nblocks, r);
}

int fw_clean(const fw_result_t *r) {
	return !r->fatal && !r->formats && !r->roundings && !r->incomplete && !r->duplicates && !r->reclaim &&
	       !r->full_blocks;
}
