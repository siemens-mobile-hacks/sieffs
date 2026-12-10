/* SPDX-License-Identifier: MIT */
/*
 * A simulated NOR flash for the tests: the NOR rule (a program may only clear bits) and, with
 * the EL71's rules switched on, its programming regions: a 1 KiB region is in control mode while
 * only the first 16 bytes of each of its 32 have been written, and takes any number of programs
 * there; a program that writes any other byte must be the region's first and start at its first
 * byte, and then the region takes nothing until it is erased (FW89 doc/hw/nor-flash.md, fact 16).
 * It can cut the power after any operation.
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
	long again;           /* bytes programmed again with what they held */
	long reads;           /* read calls so far */
	long cut_after;      /* the operation after which the power goes: -1 never */
	int failed;          /* an operation broke a rule */
	char why[160];
	int silent;
} nor_sim_t;

void sim_init(nor_sim_t *sim, uint32_t block_size, uint32_t nblocks, uint32_t flags);
void sim_free(nor_sim_t *sim);
/* Loads an image of exactly the flash's size. */
int sim_load(nor_sim_t *sim, const char *path);
int sim_save(const nor_sim_t *sim, const char *path);
void sim_cut(nor_sim_t *sim, long after);

#endif
