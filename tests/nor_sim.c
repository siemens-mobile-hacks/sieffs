/* SPDX-License-Identifier: MIT */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nor_sim.h"

static nor_sim_t *self(sieffs_flash_t *f) {
	return (nor_sim_t *)f->ctx;
}

static int sim_read(sieffs_flash_t *f, uint32_t off, void *buf, uint32_t len) {
	nor_sim_t *s = self(f);
	if (off > s->size || len > s->size - off)
		return -1;
	s->reads++;
	memcpy(buf, s->data + off, len);
	return 0;
}

/* Whether a program keeps to the rules; says which it breaks. */
static int check(nor_sim_t *s, uint32_t off, const uint8_t *buf, uint32_t len) {
	uint32_t first = off, last = off + len;  /* the span's last byte + 1 */
	if (off > s->size || len > s->size - off) {
		snprintf(s->why, sizeof(s->why), "program outside the flash: %u + %u", off, len);
		return -1;
	}
	/* Programs have an even address and length (the word is the chip's unit). */
	if ((off & 1) || (len & 1)) {
		snprintf(s->why, sizeof(s->why), "program of %u bytes at 0x%x is not made of words", len, off);
		return -1;
	}
	for (uint32_t i = 0; i < len; i++) {
		if ((s->data[off + i] & buf[i]) != buf[i]) {
			snprintf(s->why, sizeof(s->why), "program sets a bit at 0x%x: %02x -> %02x", off + i, s->data[off + i], buf[i]);
			return -1;
		}
	}
	if (!(s->flags & SIM_REGION_RULES))
		return 0;
	{
		uint32_t region = first / SIM_REGION_SIZE, end = (last + SIM_REGION_SIZE - 1) / SIM_REGION_SIZE;
		int any_b = 0;
		for (; region < end; region++) {
			for (uint32_t a = region * SIM_REGION_SIZE; a < (region + 1) * SIM_REGION_SIZE; a++) {
				uint32_t i;
				if (a < first || a >= last)
					continue;
				i = a - first;
				if (s->data[a] == buf[i])
					continue;
				if (a % 32 >= 16)
					any_b = 1;
			}
		}
		region = first / SIM_REGION_SIZE;
		for (; region < end; region++) {
			uint32_t a;
			int touched = 0;
			for (a = region * SIM_REGION_SIZE; a < (region + 1) * SIM_REGION_SIZE; a++) {
				if (a >= first && a < last && s->data[a] != buf[a - first])
					touched = 1;
			}
			if (!touched)
				continue;
			if (any_b) {
				if (s->mode[region] != 0) {
					snprintf(s->why, sizeof(s->why), "object-mode program into region 0x%x in mode %d", (unsigned)(region * SIM_REGION_SIZE), s->mode[region]);
					return -1;
				}
				if (first != region * SIM_REGION_SIZE) {
					snprintf(s->why, sizeof(s->why), "object-mode program of region 0x%x does not start at its first byte (0x%x)", (unsigned)(region * SIM_REGION_SIZE), first);
					return -1;
				}
			} else if (s->mode[region] == 2) {
				snprintf(s->why, sizeof(s->why), "control-mode program into object-mode region 0x%x", (unsigned)(region * SIM_REGION_SIZE));
				return -1;
			}
		}
		region = first / SIM_REGION_SIZE;
		for (; region < end; region++) {
			uint32_t a;
			for (a = region * SIM_REGION_SIZE; a < (region + 1) * SIM_REGION_SIZE; a++) {
				if (a >= first && a < last && s->data[a] != buf[a - first]) {
					s->mode[region] = a % 32 >= 16 ? 2 : (s->mode[region] == 2 ? 2 : 1);
					s->bytes_programmed++;
				}
			}
		}
	}
	return 0;
}

void sim_tear_erase(uint8_t *b, uint32_t size, int tear) {
	uint32_t from = tear == 1 ? size / 2 : tear == 5 ? size - 24 : 0, to = tear == 2 ? size / 2 : tear == 6 ? size - 96 : size;
	uint32_t x = 2463534242u;
	memset(b + from, 0, to - from);
	for (uint32_t i = 0; tear == 4 && i < size; i++) {
		x ^= x << 13, x ^= x >> 17, x ^= x << 5;
		b[i] = (uint8_t)(x >> 11);
	}
}

static void modes(nor_sim_t *s, uint32_t from, uint32_t to);

static int sim_program(sieffs_flash_t *f, uint32_t off, const void *buf, uint32_t len) {
	nor_sim_t *s = self(f);
	const uint8_t *b = buf;
	if (s->cut_after >= 0 && s->ops >= s->cut_after) {
		s->refused++;
		return -1;
	}
	s->ops++;
	s->programs++;
	/* Bytes a NOR cell is programmed with again: nothing changes, and it is a waste. */
	for (uint32_t i = 0; i < len; i++)
		if (s->data[off + i] != 0xFF && s->data[off + i] == b[i]) {
			s->again++;
		}
	if (check(s, off, b, len)) {
		s->failed = 1;
		if (!s->silent)
			fprintf(stderr, "nor_sim: %s (program %u bytes at 0x%x)\n", s->why, len, off);
		return -1;
	}
	memcpy(s->data + off, b, len);
	return 0;
}

static int sim_erase(sieffs_flash_t *f, uint32_t block) {
	nor_sim_t *s = self(f);
	if (s->cut_after >= 0 && s->ops >= s->cut_after) {
		if (!s->refused++ && s->tear && block < s->nblocks) {
			sim_tear_erase(s->data + block * s->block_size, s->block_size, s->tear);
			modes(s, block * s->block_size, (block + 1) * s->block_size);
			s->torn = block + 1;
		}
		return -1;
	}
	s->ops++;
	if (block >= s->nblocks)
		return -1;
	s->erases++;
	memset(s->data + block * s->block_size, 0xFF, s->block_size);
	if (s->flags & SIM_REGION_RULES)
		memset(s->mode + block * s->block_size / SIM_REGION_SIZE, 0, s->block_size / SIM_REGION_SIZE);
	return 0;
}

void sim_init(nor_sim_t *sim, uint32_t block_size, uint32_t nblocks, uint32_t flags) {
	memset(sim, 0, sizeof(*sim));
	sim->size = block_size * nblocks;
	sim->data = malloc(sim->size);
	sim->mode = calloc(sim->size / SIM_REGION_SIZE + 1, 1);
	memset(sim->data, 0xFF, sim->size);
	sim->block_size = block_size;
	sim->nblocks = nblocks;
	sim->flags = flags;
	sim->cut_after = -1;
	sim->flash.ctx = sim;
	sim->flash.read = sim_read;
	sim->flash.program = sim_program;
	sim->flash.erase = sim_erase;
	sim->flash.base = 0;
	sim->flash.block_size = block_size;
	sim->flash.nblocks = nblocks;
}

void sim_free(nor_sim_t *sim) {
	free(sim->data);
	free(sim->mode);
	sim->data = NULL;
	sim->mode = NULL;
}

int sim_load(nor_sim_t *sim, const char *path) {
	FILE *f = fopen(path, "rb");
	size_t n;
	if (!f)
		return -1;
	n = fread(sim->data, 1, sim->size, f);
	fclose(f);
	if (n != sim->size)
		return -1;
	modes(sim, 0, sim->size);
	return 0;
}

/* The regions of a loaded image or a torn erase are in whatever mode their bytes say. */
static void modes(nor_sim_t *s, uint32_t from, uint32_t to) {
	if (!(s->flags & SIM_REGION_RULES))
		return;
	for (uint32_t r = from / SIM_REGION_SIZE; r < to / SIM_REGION_SIZE; r++) {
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

int sim_save(const nor_sim_t *sim, const char *path) {
	FILE *f = fopen(path, "wb");
	if (!f)
		return -1;
	fwrite(sim->data, 1, sim->size, f);
	return fclose(f) ? -1 : 0;
}

void sim_cut(nor_sim_t *sim, long after) {
	sim->cut_after = after;
	sim->refused = sim->torn = 0;
}
