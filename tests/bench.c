/* SPDX-License-Identifier: MIT
 * Host CPU time and flash traffic of complete file operations, including open/close.
 * RAM callbacks deliberately charge no simulated latency. make test checks NOR rules.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "sieffs.h"

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define SIZE 65536
static uint8_t scratch[16384], piece[4096], data[SIZE], got[SIZE];
static uint32_t keys[65536], vals[65536];
static sieffs_block_t blocks[317];
static sieffs_volume_t vol;
static int human, phone;
static unsigned long reads, programs, read_bytes, program_bytes, erases;
static int read_ram(sieffs_flash_t *f, uint32_t off, void *buf, uint32_t len) {
	reads++;
	read_bytes += len;
	memcpy(buf, (uint8_t *)f->ctx + off, len);
	return 0;
}
static int program_ram(sieffs_flash_t *f, uint32_t off, const void *buf, uint32_t len) {
	programs++;
	program_bytes += len;
	memcpy((uint8_t *)f->ctx + off, buf, len);
	return 0;
}
static int erase_ram(sieffs_flash_t *f, uint32_t block) {
	erases++;
	memset((uint8_t *)f->ctx + block * f->block_size, 255, f->block_size);
	return 0;
}

static void put(const char *path, unsigned n, unsigned step, int trunc) {
	sieffs_file_t f;
	int flags = SIEFFS_O_WRONLY | SIEFFS_O_CREAT | (trunc ? SIEFFS_O_TRUNC : 0);
	REQUIRE(!sieffs_open(&vol, path, flags, piece, &f));
	for (unsigned i = 0; i < n; i += step) {
		int len = n - i < step ? n - i : step;
		REQUIRE(sieffs_write(&f, data + i, len) == len);
	}
	REQUIRE(!sieffs_close(&f));
}

static void get(const char *path, unsigned n, unsigned step) {
	sieffs_file_t f;
	REQUIRE(!sieffs_open(&vol, path, SIEFFS_O_RDONLY, NULL, &f));
	for (unsigned i = 0; i < n; i += step) {
		int len = n - i < step ? n - i : step;
		REQUIRE(sieffs_read(&f, got + i, len) == len);
	}
	REQUIRE(!sieffs_read(&f, got, 1));
	REQUIRE(!sieffs_close(&f));
}

static long long now(void) {
	struct timespec t;
	REQUIRE(!clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t));
	return t.tv_sec * 1000000000LL + t.tv_nsec;
}

enum workload { READ, REPLACE, SAME, OVERWRITE, PATCH, SAME_PATCH, RANDOM_READ, METADATA, LIST, MOUNT, MISS, RENAME, ALTERNATE };
static void run(sieffs_layout_t layout, const char *label, const char *description, enum workload op, unsigned n, unsigned step, int count) {
	/* FW89's debug NOR data volumes start with 128 records per
	 * erase block, rounded up to a power of two at 75% occupancy. */
	unsigned nb = phone ? (layout ? 317 : 157) : 8;
	unsigned slots = phone ? (layout ? 65536 : 32768) : 16384;
	sieffs_flash_t flash = { NULL, read_ram, program_ram, erase_ram, 0, layout ? 131072 : 262144, nb, NULL };
	sieffs_config_t cfg = { .layout = layout, .name = "FFS_0", .chunk_size = 2048, .blocks = blocks,
		.scratch = scratch, .scratch_size = sizeof(scratch), .index = { .keys = keys, .vals = vals, .n = slots } };
	size_t bytes = (size_t)nb * flash.block_size;
	flash.ctx = malloc(bytes);
	REQUIRE(flash.ctx);
	memset(flash.ctx, 255, bytes);
	REQUIRE(!sieffs_mount(&vol, &flash, &cfg));
	REQUIRE(!sieffs_format(&vol));
	for (unsigned i = 0; i < SIZE; i++)
		data[i] = (uint8_t)(i * 31 + i / 251);
	REQUIRE(!sieffs_mkdir(&vol, "/d"));
	for (int i = 0; i < 96; i++) {
		char path[32];
		snprintf(path, sizeof(path), "/d/f%d", i);
		put(path, 32, 32, 1);
	}
	const char *path = "/d/target";
	put(path, n, n, 1);
	if (op == ALTERNATE)
		put("/d/other", n, n, 1);
	reads = programs = read_bytes = program_bytes = erases = 0;
	long long start = now();
	for (int i = 0; i < count; i++) {
		if (op == MISS) {
			sieffs_stat_t st;
			REQUIRE(sieffs_stat(&vol, "/d/absent", &st) == SIEFFS_ERR_NOENT);
		} else if (op == RENAME) {
			REQUIRE(!sieffs_rename(&vol, path, "/d/new"));
			REQUIRE(!sieffs_rename(&vol, "/d/new", path));
		} else if (op == ALTERNATE) {
			get(i % 2 ? path : "/d/other", n, step);
			REQUIRE(!memcmp(data, got, n));
		} else if (op == MOUNT) {
			REQUIRE(!sieffs_unmount(&vol));
			REQUIRE(!sieffs_mount(&vol, &flash, &cfg) && !vol.mended);
		} else if (op == LIST) {
			sieffs_dir_t dir;
			sieffs_dirent_t e;
			int r, files = 0;
			REQUIRE(!sieffs_opendir(&vol, "/d", &dir));
			while ((r = sieffs_readdir(&dir, &e)) > 0)
				files++;
			REQUIRE(!r && files == 97);
			REQUIRE(!sieffs_closedir(&dir));
		} else if (op == METADATA) {
			REQUIRE(!sieffs_set_attr(&vol, path, 0));
			REQUIRE(!sieffs_set_time(&vol, path, 0));
		} else if (op == READ) {
			get(path, n, step);
		} else if (op == RANDOM_READ || op == PATCH || op == SAME_PATCH) {
			sieffs_file_t f;
			int rd = op == RANDOM_READ;
			REQUIRE(!sieffs_open(&vol, path, rd ? SIEFFS_O_RDONLY : SIEFFS_O_WRONLY, piece, &f));
			for (unsigned j = 0; j < (rd ? 64u : 1u); j++) {
				int at = ((unsigned)i * 8191 + j * 15401) % (n - step + 1);
				REQUIRE(sieffs_seek(&f, at, SIEFFS_SEEK_SET) == at);
				if (rd) {
					REQUIRE(sieffs_read(&f, got + at, step) == (int)step);
					REQUIRE(!memcmp(data + at, got + at, step));
				} else {
					if (op == PATCH)
						data[at] ^= 1;
					REQUIRE(sieffs_write(&f, data + at, step) == (int)step);
				}
			}
			REQUIRE(!sieffs_close(&f));
		} else {
			if (op != SAME)
				for (unsigned j = 0; j < n; j += 2048)
					data[j] ^= 1;
			put(path, n, step, op != OVERWRITE);
		}
	}
	long long elapsed = now() - start;
	if (human) {
		printf("%-25s %5d %7.2f %6.1f %7.0f %6.1f %7.0f %6lu\n",
		       description, count, elapsed / (1000.0 * count), (double)reads / count,
		       (double)read_bytes / count, (double)programs / count, (double)program_bytes / count, erases);
	} else {
		printf("%s,%s,%u,%u,%d,%lld,%lu,%lu,%lu,%lu,%lu\n", layout ? "S75" : "EL71", label, n, step, count,
		       elapsed / count, reads, read_bytes, programs, program_bytes, erases);
	}
	if (op == READ)
		REQUIRE(!memcmp(data, got, n));
	REQUIRE(!sieffs_unmount(&vol));
	REQUIRE(!sieffs_mount(&vol, &flash, &cfg));
	get(path, n, n);
	REQUIRE(!memcmp(data, got, n));
	REQUIRE(!sieffs_unmount(&vol));
	free(flash.ctx);
}

/* Replay the same names, operation order and lengths as stock.mts. Use different
 * byte patterns for each phase so a replacement always changes the first byte. */
enum phase { FETCH, CREATE, REWRITE, PHASES };
typedef struct {
	unsigned size;
	enum phase phase;
	unsigned long stock, driver, stock_erases, driver_erases;
} sample_t;

static void replay(FILE *dump, sieffs_layout_t layout, sample_t *rows, int count) {
	static sieffs_block_t map[222];
	static uint32_t image_keys[131072], image_vals[131072];
	sieffs_flash_t flash = { NULL, read_ram, program_ram, erase_ram, 0,
		layout ? 131072 : 262144, layout ? 222 : 71, NULL };
	sieffs_config_t cfg = { .layout = layout, .name = "FFS_0", .chunk_size = 2048, .blocks = map,
		.scratch = scratch, .scratch_size = sizeof(scratch), .scan_first = layout ? 32 : 0,
		.id_limit = layout ? 0xfffa : 0xc400,
		.index = { .keys = image_keys, .vals = image_vals, .n = 131072 } };
	size_t bytes = flash.nblocks * flash.block_size;
	flash.ctx = malloc(bytes);
	REQUIRE(flash.ctx && !fseek(dump, layout ? 0x1c00000 : 0x2840000, SEEK_SET));
	REQUIRE(fread(flash.ctx, 1, bytes, dump) == bytes);
	for (int seed = 1; seed >= 0; seed--) {
		for (int i = 0; i < count; i++) {
			sample_t *s = &rows[i];
			if (seed && s->phase != FETCH)
				continue;
			char path[32];
			snprintf(path, sizeof(path), "/%c%u.bin", s->phase == FETCH ? 'r' : 'w', s->size);
			memset(data, 'A' + s->phase, s->size);
			REQUIRE(!sieffs_mount(&vol, &flash, &cfg));
			REQUIRE(sieffs_formatted(&vol));
			read_bytes = program_bytes = erases = 0;
			if (seed || s->phase != FETCH)
				put(path, s->size, s->size, 1);
			else
				get(path, s->size, s->size);
			if (!seed) {
				s->driver = s->phase == FETCH ? read_bytes : program_bytes;
				s->driver_erases = erases;
				if (s->phase != FETCH)
					get(path, s->size, s->size);
				REQUIRE(!memcmp(data, got, s->size));
			}
			REQUIRE(!sieffs_unmount(&vol));
		}
	}
	free(flash.ctx);
}

static void comparison(sieffs_layout_t layout) {
	const char *phone = layout ? "S75" : "EL71";
	const char *root = getenv("SIEFFS_STOCK_FULLFLASHES");
	char path[1024], line[256], profile[24] = "";
	int len = snprintf(path, sizeof(path), "%s/%s", root ? root : "../fullflashes",
	                   layout ? "S75v40lg1.bin" : "EL71v41lg91.bin");
	REQUIRE(len > 0 && (size_t)len < sizeof(path));
	FILE *dump = fopen(path, "rb");
	FILE *csv = fopen("tests/stock/io.csv", "r");
	REQUIRE(csv && fgets(line, sizeof(line), csv));
	sample_t rows[128];
	int count = 0, cases[PHASES] = {0};
	unsigned long stock[PHASES] = {0}, driver[PHASES] = {0}, se = 0, de = 0;
	while (1) {
		char model[16], group[24], op[16];
		unsigned n;
		unsigned long sr, dr, sw, dw, a, b;
		int end = !fgets(line, sizeof(line), csv);
		if (!end) {
			REQUIRE(sscanf(line, "%15[^,],%23[^,],%15[^,],%u,%lu,%lu,%lu,%lu,%lu,%lu",
			               model, group, op, &n, &sr, &dr, &sw, &dw, &a, &b) == 10);
			if (strcmp(phone, model))
				continue;
		}
		if (count && (end || strcmp(profile, group))) {
			if (dump)
				replay(dump, layout, rows, count);
			for (int i = 0; i < count; i++) {
				sample_t *s = &rows[i];
				cases[s->phase]++;
				stock[s->phase] += s->stock;
				driver[s->phase] += s->driver;
				se += s->stock_erases;
				de += s->driver_erases;
			}
			count = 0;
		}
		if (end)
			break;
		strcpy(profile, group);
		REQUIRE(n && n <= SIZE && count < (int)(sizeof(rows) / sizeof(rows[0])));
		REQUIRE(!strcmp(op, "read") || !strcmp(op, "create") || !strcmp(op, "replace"));
		enum phase phase = !strcmp(op, "read") ? FETCH : !strcmp(op, "create") ? CREATE : REWRITE;
		rows[count++] = (sample_t){ n, phase, phase == FETCH ? sr : sw, phase == FETCH ? dr : dw, a, b };
	}
	REQUIRE(!ferror(csv));
	fclose(csv);
	printf("\n%s flash traffic  |  Recorded stock vs %s\n", phone,
	       dump ? "current Sieffs" : "recorded Sieffs (dump unavailable)");
	if (dump)
		fclose(dump);
	puts("Operation                Files     Stock B    Sieffs B     Change");
	const char *labels[] = {"Read (bytes read)", "Create (programmed)", "Replace (programmed)"};
	for (int j = 0; j < PHASES; j++) {
		REQUIRE(stock[j] && cases[j]);
		printf("%-24s %5d %11lu %11lu %+9.1f%%\n", labels[j], cases[j], stock[j], driver[j],
		       100.0 * ((double)driver[j] / stock[j] - 1));
	}
	printf("Block erases across these files: %lu stock, %lu Sieffs\n", se, de);
}

int main(int argc, char **argv) {
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--human"))
			human = 1;
		else if (!strcmp(argv[i], "--phone"))
			phone = 1;
		else {
			fprintf(stderr, "Usage: %s [--human] [--phone]\n", argv[0]);
			return 2;
		}
	}
	if (human) {
		puts("Sieffs host benchmark  |  RAM-backed flash, file operations include open and close");
		puts(phone ? "FW89 volume sizes, 157 blocks on EL71 and 317 on S75." :
		             "Eight blocks per volume to exercise reclamation.");
		puts("CPU time, calls and bytes are averages per run. Erases are totals.");
		puts("Random reads use a 64 KiB file. Patches use a 16 KiB file.");
	} else {
		puts("phone,workload,size,step,iterations,cpu_ns_per_iteration,reads,read_bytes,programs,program_bytes,erases");
	}
	for (int l = 0; l <= 1; l++) {
		if (human) {
			printf("\n%-40s %14s %14s\n", l ? "S75  (SGOLD2)" : "EL71 (ELKA)", "Flash reads", "Flash programs");
			printf("%-25s %5s %7s %6s %7s %6s %7s %6s\n",
			       "Workload", "Runs", "CPU us", "Calls", "Bytes", "Calls", "Bytes", "Erases");
			puts("------------------------- ----- ------- ------ ------- ------ ------- ------");
		}
		run(l, "small-read", "Read 300 B", READ, 300, 300, 10000);
		run(l, "stream-read", "Read 64 KiB at once", READ, SIZE, SIZE, 1000);
		run(l, "alternate", "Read 64 KiB alternating", ALTERNATE, SIZE, SIZE, 1000);
		run(l, "short-read", "Read 64 KiB in 32 B calls", READ, SIZE, 32, 100);
		run(l, "random-read", "64 random reads of 64 B", RANDOM_READ, SIZE, 64, 500);
		run(l, "replace", "Replace 2 KiB at once", REPLACE, 2048, 2048, 2000);
		run(l, "split-replace", "Replace 2 KiB, 32 B calls", REPLACE, 2048, 32, 2000);
		run(l, "same", "Rewrite 300 B unchanged", SAME, 300, 300, 2000);
		run(l, "same-large", "Rewrite 16 KiB unchanged", SAME, 16384, 16384, 300);
		run(l, "overwrite", "Overwrite 16 KiB, 2 KiB", OVERWRITE, 16384, 2048, 300);
		run(l, "patch", "Patch 16 B", PATCH, 16384, 16, 2000);
		run(l, "same-patch", "Patch 16 B unchanged", SAME_PATCH, 16384, 16, 2000);
		run(l, "same-metadata", "Repeat attributes + time", METADATA, 300, 0, 2000);
		run(l, "miss", "Miss among 97 files", MISS, 300, 0, 2000);
		run(l, "rename", "Rename and rename back", RENAME, 300, 0, 500);
		run(l, "list", "List 97 files", LIST, 300, 0, 500);
		run(l, "remount", "Remount with 97 files", MOUNT, 300, 0, 100);
		if (human)
			comparison(l);
	}
	return 0;
}
