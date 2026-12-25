/* SPDX-License-Identifier: MIT */
/*
 * A simulated NOR flash for the tests: the NOR rule (a program may only clear bits) and, with
 * the EL71's rules switched on, its programming regions: a 1 KiB region is in control mode while
 * only the first 16 bytes of each of its 32 have been written, and takes any number of programs
 * there; a program that writes any other byte must be the region's first and start at its first
 * byte, and then the region takes nothing until it is erased (FW89 doc/hw/nor-flash.md, fact 16).
 * It can cut the power after any operation, and in an erase (tear).
 */
#ifndef NOR_SIM_H
#define NOR_SIM_H

#include "sieffs.h"

#define SIM_REGION_RULES 1u
#define SIM_STRICT       2u
#define SIM_REGION_SIZE  1024u

typedef struct nor_sim {
	sieffs_flash_t flash;
	uint8_t *data;
	uint32_t size;
	uint32_t block_size;
	uint32_t nblocks;
	uint32_t flags;
	/* 0: erased, never programmed; 1: control mode; 2: object mode. */
	uint8_t *mode;
	long ops;            /* operations so far, erases and programs */
	long programs, erases, bytes_programmed;
	long reads;          /* read calls so far */
	long again;           /* bytes programmed again with what they held */
	long cut_after;      /* the operation after which the power goes: -1 never */
	int tear;            /* a cut that falls on an erase leaves this of it (SIM_TEARS), 0 none */
	uint32_t torn;       /* the block the last cut did it to, plus 1 */
	int refused;         /* operations since the cut */
	int failed;          /* an operation broke a rule */
	char why[160];
	int silent;
} nor_sim_t;

void sim_init(nor_sim_t *sim, uint32_t block_size, uint32_t nblocks, uint32_t flags);
void sim_free(nor_sim_t *sim);
/* Loads an image of exactly the flash's size. */
int sim_load(nor_sim_t *sim, const char *path);
int sim_save(const nor_sim_t *sim, const char *path);
/* What a cut leaves of an erase. The chip first clears every cell, in an order of its own, then
 * sets them: 1 the upper half of the block cleared, 2 its lower half, 3 all of it, 4 all cleared
 * and about half the cells set, 5 cleared from its end to the middle of an entry of the FIT,
 * 6 cleared from its start, all but the last 96 bytes. */
#define SIM_TEARS 6
void sim_tear_erase(uint8_t *block, uint32_t size, int tear);
void sim_cut(nor_sim_t *sim, long after);

#endif
