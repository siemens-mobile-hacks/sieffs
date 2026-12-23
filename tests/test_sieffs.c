/* SPDX-License-Identifier: MIT */
/* The driver on the simulated NOR flash. Run by `make test`. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sieffs.h"
#include "nor_sim.h"
#include "phones.h"
#include "fw_model.h"
#include "sieffs_internal.h"

#define BS     (256u * 1024u)
#define NB     8u
#define NSLOTS 4096u
#define CHUNK  2048u
#define SIEFFS_PIECE_MAX 4096u   /* what sieffs_piece_size() asks of the largest piece */

static int failures, checks, layout_under_test;
static int script_failures(void);
static int script_ok;   /* what the last run of script() left, read before it unmounts */
static uint32_t sim_flags;   /* the EL71's program region rules, on the ELKA layout only */
#define RULES sim_flags
/* An operation that must not fail; a positive result is fine. */
#define OKP(expr) do { int _r = (expr); checks++; if (_r < 0) { failures++; printf("FAIL %s:%d %s -> %d\n", group, __LINE__, #expr, _r); return -1; } } while (0)
static const char *group;

#define OK(expr) do { int _r = (expr); checks++; if (_r && !quiet) { failures++; printf("FAIL %s:%d %s -> %d\n", group, __LINE__, #expr, _r); return -1; } } while (0)
#define EQ(a, b) do { long _a = (long)(a), _b = (long)(b); checks++; if (_a != _b && !quiet) { failures++; printf("FAIL %s:%d %s == %s (%ld != %ld)\n", group, __LINE__, #a, #b, _a, _b); return -1; } } while (0)

static uint32_t keys[NSLOTS], vals[NSLOTS];
static sieffs_block_t blocks[NB], phone_blocks[1100];
static const struct phone_volume *phone;
static uint8_t scratch[SCRATCH_SIZE], piece[SIEFFS_PIECE_MAX];
static sieffs_volume_t vol;

static void cfg_of(sieffs_config_t *cfg, sieffs_layout_t layout, uint32_t chunk) {
	memset(cfg, 0, sizeof(*cfg));
	cfg->layout = layout;
	cfg->name = "FFS_0";
	cfg->chunk_size = chunk;
	cfg->index.keys = keys;
	cfg->index.vals = vals;
	cfg->index.n = NSLOTS;
	cfg->blocks = blocks;
	cfg->scratch = scratch;
	cfg->scratch_size = sizeof(scratch);
	if (phone) {
		cfg->name = phone->name;
		cfg->chunk_size = phone->chunk;
		cfg->blocks = phone_blocks;
		cfg->scan_first = phone->first;
		cfg->sgold_write = phone->layout == SIEFFS_LAYOUT_SGOLD;
	}
}

static int mount_sim(nor_sim_t *sim, sieffs_config_t *cfg, uint32_t flags) {
	sim_init(sim, phone ? phone->block_size : BS, phone ? phone->count : NB, flags);
	return sieffs_mount(&vol, &sim->flash, cfg);
}

static int format_sim(nor_sim_t *sim, sieffs_config_t *cfg, uint32_t flags) {
	int r = mount_sim(sim, cfg, flags);
	if (r)
		return r;
	return sieffs_format(&vol);
}

/* The pattern a test file of path is filled with. */
static void fill(char *buf, const char *path, uint32_t len) {
	unsigned seed = 0;
	for (const char *p = path; *p; p++)
		seed = seed * 131u + (unsigned char)*p;
	for (uint32_t i = 0; i < len; i++) {
		seed = seed * 1103515245u + 12345u;
		buf[i] = (char)(seed >> 16);
	}
}

/* The files put() wrote literally (data of exactly len bytes), to compare them again. */
static struct { const char *path; char data[16]; uint32_t len; } literals[24];
static int nliterals, quiet;

/* Creates a file of len bytes: the pattern (fill()) when data is NULL, else exactly data. */
static void put(const char *path, const void *data, uint32_t len) {
	sieffs_file_t f;
	static char pat[720000];
	const void *in = data;
	uint32_t done = 0;
	int r = sieffs_open(&vol, path, SIEFFS_O_WRONLY | SIEFFS_O_CREAT | SIEFFS_O_TRUNC, piece, &f), opened = !r;
	if (!in) {
		if (len > sizeof(pat)) {
			failures++;
			printf("   put %s: too big for the test\n", path);
			return;
		}
		fill(pat, path, len);
		in = pat;
	} else if (len <= 16 && nliterals < (int)(sizeof(literals) / sizeof(literals[0]))) {
		literals[nliterals].path = path;
		memcpy(literals[nliterals].data, data, len);
		literals[nliterals].len = len;
		nliterals++;
	}
	while (!r && done < len) {
		uint32_t n = len - done < 60000 ? len - done : 60000;
		r = sieffs_write(&f, (const char *)in + done, n);
		if (r > 0)
			done += r, r = SIEFFS_OK;
	}
	if (!r)
		r = sieffs_close(&f);
	else if (opened)
		sieffs_close(&f);   /* a writing handle is always closed */
	if (r && !quiet)
		printf("   put %s -> %d\n", path, r), failures++;
}

/* 1 when the file holds exactly the given bytes. */
static void put_lit_reset(void) {
	nliterals = 0;
}

/* A literal file after a cut: right when it is gone, still empty, or as it was written. */
static int verify_lit_q(const char *path, const char *data, uint32_t len) {
	char got[32];
	sieffs_stat_t st;
	sieffs_file_t f;
	int n;
	if (sieffs_stat(&vol, path, &st))
		return 1;
	if (!st.size)
		return 1;
	if (sieffs_open(&vol, path, SIEFFS_O_RDONLY, NULL, &f))
		return 0;
	n = sieffs_read(&f, got, sizeof(got));
	sieffs_close(&f);
	return n == (int)len && !memcmp(got, data, len);
}

static int verify_lit(const char *path, const char *data, uint32_t len) {
	char got[32];
	sieffs_file_t f;
	int n, same;
	if (sieffs_open(&vol, path, SIEFFS_O_RDONLY, NULL, &f))
		return 0;
	n = sieffs_read(&f, got, sizeof(got));
	sieffs_close(&f);
	same = n == (int)len && !memcmp(got, data, len);
	if (!same)
		failures++;
	return same;
}

static int verify(const char *path, uint32_t len) {
	static char want[720000], got[720000];
	sieffs_stat_t st;
	sieffs_file_t f;
	int r = sieffs_stat(&vol, path, &st), lit = 0;
	checks++;
	if (r || st.size != len) {
		failures++;
		printf("FAIL %s: stat %s -> %d size %u want %u\n", group, path, r, st.size, len);
		return 0;
	}
	for (int i = 0; i < nliterals; i++)
		if (!strcmp(literals[i].path, path) && literals[i].len == len)
			memcpy(want, literals[i].data, len), lit = 1;
	if (!lit)
		fill(want, path, len);
	r = sieffs_open(&vol, path, SIEFFS_O_RDONLY, NULL, &f);
	if (r || sieffs_read(&f, got, len) != (int)len || memcmp(got, want, len)) {
		failures++;
		printf("FAIL %s: content of %s (%d)\n", group, path, r);
		sieffs_close(&f);
		return 0;
	}
	sieffs_close(&f);
	return 1;
}

static uint32_t get32le(const uint8_t *b) {
	return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

/* 1 when the file is the len bytes of want. */
static int verify_prefix(const char *path, const char *want, uint32_t len) {
	static char got[8192];
	sieffs_file_t f;
	int n;
	if (sieffs_open(&vol, path, SIEFFS_O_RDONLY, NULL, &f))
		return 0;
	n = sieffs_read(&f, got, sizeof(got));
	sieffs_close(&f);
	return n == (int)len && !memcmp(got, want, len);
}

static int exists(const char *path) {
	sieffs_stat_t st;
	return sieffs_stat(&vol, path, &st) == SIEFFS_OK;
}

/* The entries of a directory, -1 when it cannot be read. */
static int count(const char *path) {
	sieffs_dir_t d;
	sieffs_dirent_t e;
	int n = 0, r;
	if (sieffs_opendir(&vol, path, &d))
		return -1;
	while ((r = sieffs_readdir(&d, &e)) > 0)
		n++;
	if (r)
		n = -1;
	sieffs_closedir(&d);
	return n;
}

/* A file a cut may have left as it was created, empty, or as the script leaves it. */
static int cut_ok(const char *path, uint32_t len) {
	sieffs_stat_t st;
	if (sieffs_stat(&vol, path, &st))
		return 1;
	if (!st.size) {
		checks++;
		return 1;
	}
	return verify(path, len);
}

/*
 * What the stock firmware's mount makes of the simulated flash (fw_model.c). NULL when it would
 * boot, and, with clean, leave the volume as it is; else why not.
 */
static fw_result_t fw;   /* what the last firmware_takes() found */

static const char *firmware_takes(const nor_sim_t *sim, const sieffs_config_t *cfg, int clean) {
	static char why[200];
	fw_mount(sim->data, sim->block_size, sim->nblocks, cfg->layout, cfg->name, cfg->scan_first, cfg->id_limit, &fw);
	if (fw.fatal) {
		snprintf(why, sizeof(why), "firmware error 0x%x: %s", fw.fatal, fw.why);
		return why;
	}
	if (clean && !fw_clean(&fw)) {
		snprintf(why, sizeof(why), "firmware's boot would change it: formats %d roundings %d incomplete %d duplicates %d (id 0x%x) reclaim %d full %d",
		         fw.formats, fw.roundings, fw.incomplete, fw.duplicates, fw.dup_id, fw.reclaim, fw.full_blocks);
		return why;
	}
	return NULL;
}

/* The independent parser only models ELKA and SGOLD2. */
#define FIRMWARE_TAKES(sim, cfg, clean) do { if ((cfg)->layout == SIEFFS_LAYOUT_SGOLD) break; \
	const char *_w = firmware_takes((sim), (cfg), (clean)); checks++; \
	if (_w) { failures++; printf("FAIL %s:%d %s\n", group, __LINE__, _w); return -1; } } while (0)

/* Writes len bytes through a handle, in one call that must take them all. */
static int wr(sieffs_file_t *f, const void *buf, uint32_t len) {
	int r = sieffs_write(f, buf, len);
	return r == (int)len ? SIEFFS_OK : r;
}

/* The flash's program, and a program that refuses the first call made through it. */
static int (*first_program)(sieffs_flash_t *f, uint32_t off, const void *buf, uint32_t len);
static int refuse_first(sieffs_flash_t *f, uint32_t off, const void *buf, uint32_t len) {
	static void *refused;
	if (refused != f->ctx) {
		refused = f->ctx;
		return SIEFFS_ERR_IO;
	}
	return first_program(f, off, buf, len);
}

/* A chip's blank check that finds block weak_block not completely erased (an erase cut late: the
 * block reads all FF), and every other block that reads all FF blank. */
static uint32_t weak_block = UINT32_MAX;
static long blank_checks;
static int chip_blank(sieffs_flash_t *f, uint32_t i) {
	nor_sim_t *s = f->ctx;
	blank_checks++;
	if (i == weak_block)
		return 0;
	for (uint32_t k = 0; k < s->block_size; k++)
		if (s->data[i * s->block_size + k] != 0xFF)
			return 0;
	return 1;
}

/* ---------------------------------------------------------------- the tests, on one layout */

static int t_empty(void) {
	sieffs_config_t cfg;
	const uint32_t chunk = phone ? phone->chunk : CHUNK;
	nor_sim_t sim;
	sieffs_dir_t d;
	sieffs_dirent_t e;
	sieffs_stat_t st;
	sieffs_file_t f;
	group = "empty";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, chunk);
	/* A never formatted volume: empty and read only. */
	sim_init(&sim, phone ? phone->block_size : BS, phone ? phone->count : NB, RULES);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(sieffs_formatted(&vol), 0);
	EQ(sieffs_mkdir(&vol, "/a"), SIEFFS_ERR_ROFS);
	EQ(sim.ops, 0);
	OK(sieffs_format(&vol));
	EQ(sieffs_formatted(&vol), 1);
	/* Every block is erased before its format, as the firmware does. */
	EQ(sim.erases, (long)sim.nblocks);
	EQ(sieffs_stat(&vol, "/", &st), SIEFFS_OK);
	EQ(st.attributes & 0x10, 0x10);
	OK(sieffs_opendir(&vol, "/", &d));
	EQ(sieffs_readdir(&d, &e), 0);
	OK(sieffs_closedir(&d));
	EQ(sieffs_open(&vol, "/none", SIEFFS_O_RDONLY, NULL, &f), SIEFFS_ERR_NOENT);
	/* Remounted, it is still a volume, with the piece size of its record 0. */
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(sieffs_formatted(&vol), 1);
	EQ(vol.readonly, 0);
	EQ(vol.chunk_size, chunk);
	/* And a formatted volume takes the piece size of its record 0, not the configuration's: one
	 * of larger pieces than the configuration's buffers hold does not mount. */
	cfg.chunk_size = 4096;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.chunk_size, chunk);
	cfg.chunk_size = 512;
	EQ(sieffs_mount(&vol, &sim.flash, &cfg), SIEFFS_ERR_OVERFLOW);
	EQ(sieffs_mkdir(&vol, "/a"), SIEFFS_ERR_INVAL);
	cfg.chunk_size = chunk;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	/* With cfg.trust_blank an erased block is formatted without an erase; a block with any byte
	 * not erased is erased, wherever the byte is. */
	cfg.trust_blank = 1;
	sim_init(&sim, phone ? phone->block_size : BS, phone ? phone->count : NB, RULES);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	OK(sieffs_format(&vol));
	EQ(sim.erases, 0);
	sim_free(&sim);
	sim_init(&sim, phone ? phone->block_size : BS, phone ? phone->count : NB, RULES);
	sim.data[sim.block_size + sim.block_size / 2] = 0xFE;
	sim.data[3 * sim.block_size - 1] = 0x00;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	OK(sieffs_format(&vol));
	EQ(sim.erases, 2);
	EQ(sim.data[sim.block_size + sim.block_size / 2], 0xFF);
	cfg.trust_blank = 0;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(sieffs_formatted(&vol), 1);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	/* A header program the flash refuses is tried again after an erase, trusted blank or not. */
	cfg.trust_blank = 1;
	sim_init(&sim, phone ? phone->block_size : BS, phone ? phone->count : NB, RULES);
	first_program = sim.flash.program;
	sim.flash.program = refuse_first;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	OK(sieffs_format(&vol));
	EQ(sim.erases, 1);
	sim.flash.program = first_program;
	cfg.trust_blank = 0;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(sieffs_formatted(&vol), 1);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	/* A chip with a blank check: a block that reads all FF and passes it is formatted without
	 * an erase; one that reads all FF but fails it (an erase cut late) is erased, and so is one
	 * with any byte not erased, which is not checked. The same blocks as the default's. */
	sim_init(&sim, phone ? phone->block_size : BS, phone ? phone->count : NB, RULES);
	sim.flash.blank = chip_blank;
	weak_block = 1;
	blank_checks = 0;
	sim.data[3 * sim.block_size - 1] = 0x00;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	OK(sieffs_format(&vol));
	EQ(sim.erases, 2);
	EQ(blank_checks, (long)sim.nblocks - 1);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(sieffs_formatted(&vol), 1);
	EQ(vol.repairs, 0);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	{
		/* Byte for byte what the format that erases every block writes. */
		nor_sim_t ref;
		sim_init(&ref, sim.block_size, sim.nblocks, RULES);
		OK(sieffs_mount(&vol, &ref.flash, &cfg));
		OK(sieffs_format(&vol));
		EQ(ref.erases, (long)ref.nblocks);
		EQ(memcmp(ref.data, sim.data, sim.size), 0);
		sim_free(&ref);
	}
	weak_block = UINT32_MAX;
	sim_free(&sim);
	return 0;
}

static int t_files(void) {
	sieffs_config_t cfg;
	const uint32_t chunk = phone ? phone->chunk : CHUNK;
	nor_sim_t sim;
	sieffs_file_t f;
	sieffs_stat_t st;
	static char buf[20000], want[4096 * 5 + 123], got[4096 * 5 + 123];
	group = "files";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, chunk);
	OK(format_sim(&sim, &cfg, RULES));
	/* An empty file. */
	OK(sieffs_open(&vol, "/empty", SIEFFS_O_WRONLY | SIEFFS_O_CREAT, piece, &f));
	OK(sieffs_close(&f));
	EQ(exists("/empty"), 1);
	EQ(verify("/empty", 0), 1);
	/* Files of a byte, under, at, and over the piece size, and one of many pieces. */
	put("/one", "x", 1);
	put("/under", NULL, chunk - 1);
	put("/a_piece", NULL, chunk);
	put("/piece+1", NULL, chunk + 1);
	put("/big", NULL, chunk * 5 + 123);
	EQ(verify("/one", 1), 1);
	EQ(verify("/under", chunk - 1), 1);
	EQ(verify("/a_piece", chunk), 1);
	EQ(verify("/piece+1", chunk + 1), 1);
	EQ(verify("/big", chunk * 5 + 123), 1);
	/* Writing over what is there, through an O_RDWR handle, from a byte before a piece's end. */
	OK(sieffs_open(&vol, "/big", SIEFFS_O_RDWR, piece, &f));
	EQ(sieffs_seek(&f, (int32_t)(chunk * 2 - 1), SIEFFS_SEEK_SET), (int)chunk * 2 - 1);
	memset(buf, 0xA5, 300);
	OK(wr(&f, buf, 300));
	EQ(sieffs_seek(&f, 0, SIEFFS_SEEK_CUR), (int)chunk * 2 + 299);
	OK(sieffs_close(&f));
	fill(want, "/big", sizeof(want));
	memset(want + chunk * 2 - 1, 0xA5, 300);
	OK(sieffs_open(&vol, "/big", SIEFFS_O_RDONLY, NULL, &f));
	EQ(sieffs_seek(&f, chunk * 2 - 1, SIEFFS_SEEK_SET), (int)chunk * 2 - 1);
	EQ(sieffs_read(&f, got, 300), 300);
	checks++;
	if (memcmp(got, want + chunk * 2 - 1, 300)) {
		failures++;
		printf("FAIL files: the overwritten piece's bytes\n");
	}
	/* Past the end a read gives nothing. */
	EQ(sieffs_seek(&f, 0, SIEFFS_SEEK_END), (int)chunk * 5 + 123);
	EQ(sieffs_read(&f, buf, 10), 0);
	OK(sieffs_close(&f));
	/* Shrinking, to the end of a piece and into one. */
	OK(sieffs_open(&vol, "/big", SIEFFS_O_WRONLY, piece, &f));
	OK(sieffs_truncate(&f, chunk * 3));
	EQ(sieffs_seek(&f, 0, SIEFFS_SEEK_END), (int)chunk * 3);
	OK(sieffs_close(&f));
	OK(sieffs_open(&vol, "/big", SIEFFS_O_RDONLY, NULL, &f));
	EQ(sieffs_read(&f, got, chunk * 3), (int)chunk * 3);
	checks++;
	if (memcmp(got, want, chunk * 3)) {
		failures++;
		printf("FAIL files: content after shrinking\n");
	}
	OK(sieffs_close(&f));
	OK(sieffs_open(&vol, "/big", SIEFFS_O_WRONLY, piece, &f));
	OK(sieffs_truncate(&f, chunk * 2 - 1));
	OK(sieffs_close(&f));
	OK(sieffs_stat(&vol, "/big", &st));
	EQ(st.size, chunk * 2 - 1);
	OK(sieffs_open(&vol, "/big", SIEFFS_O_RDONLY, NULL, &f));
	EQ(sieffs_read(&f, got, sizeof(got)), (int)chunk * 2 - 1);
	checks++;
	if (memcmp(got, want, chunk * 2 - 1)) {
		failures++;
		printf("FAIL files: content after shrinking into a piece\n");
	}
	OK(sieffs_close(&f));
	/* O_TRUNC empties it, then it takes new contents. */
	OK(sieffs_open(&vol, "/big", SIEFFS_O_WRONLY | SIEFFS_O_TRUNC, piece, &f));
	EQ(f.size, 0);
	OK(wr(&f, "ab", 2));
	OK(sieffs_close(&f));
	OK(sieffs_stat(&vol, "/big", &st));
	EQ(st.size, 2);
	checks++;
	if (!verify_lit("/big", "ab", 2))
		printf("FAIL files: content after O_TRUNC\n");
	/* Growing by truncate fills with zeros. */
	OK(sieffs_open(&vol, "/grow", SIEFFS_O_WRONLY | SIEFFS_O_CREAT | SIEFFS_O_TRUNC, piece, &f));
	OK(sieffs_truncate(&f, chunk + 100));
	EQ(f.size, chunk + 100);
	OK(sieffs_close(&f));
	OK(sieffs_open(&vol, "/grow", SIEFFS_O_RDONLY, NULL, &f));
	EQ(sieffs_read(&f, buf, 20000), (int)chunk + 100);
	checks++;
	for (int i = 0; i < (int)chunk + 100; i++)
		if (buf[i]) {
			failures++;
			printf("FAIL files: truncate did not give zeros\n");
			break;
		}
	OK(sieffs_close(&f));
	/* The same again after a remount. */
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(exists("/one"), 1);
	EQ(verify("/under", chunk - 1), 1);
	EQ(verify("/a_piece", chunk), 1);
	EQ(verify("/piece+1", chunk + 1), 1);
	EQ(verify_lit("/big", "ab", 2), 1);
	EQ(exists("/none"), 0);
	EQ(sim.failed, 0);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

static int t_dirs(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_dir_t d;
	sieffs_dirent_t e;
	sieffs_stat_t st;
	sieffs_file_t f;
	group = "dirs";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	OK(sieffs_mkdir(&vol, "/A"));
	EQ(sieffs_mkdir(&vol, "/a"), SIEFFS_ERR_EXIST);      /* found without regard to case */
	EQ(sieffs_mkdir(&vol, "/A/B/C"), SIEFFS_ERR_NOENT);
	OK(sieffs_mkdir(&vol, "/A/B"));
	OK(sieffs_mkdir(&vol, "/A/B/C"));
	put("/A/B/C/f.txt", "hello", 5);
	put("/A/f.TXT", "upper", 5);
	EQ(exists("/a/b/c/F.txt"), 1);
	EQ(verify_lit("/a/b/c/F.txt", "hello", 5), 1);
	EQ(exists("/A/b/c/F.TxT"), 1);
	EQ(exists("/A/f.txt"), 1);
	EQ(verify_lit("/A/f.txt", "upper", 5), 1);
	EQ(exists("/A/b"), 1);
	/* A directory is not opened as a file, a file not read as a directory. */
	EQ(sieffs_open(&vol, "/A", SIEFFS_O_RDONLY, NULL, &f), SIEFFS_ERR_ISDIR);
	EQ(sieffs_opendir(&vol, "/A/f.TXT", &d), SIEFFS_ERR_NOTDIR);
	EQ(sieffs_open(&vol, "/A/B/C/f.txt", SIEFFS_O_WRONLY | SIEFFS_O_EXCL, piece, &f), SIEFFS_ERR_EXIST);
	/* Listing. */
	OK(sieffs_opendir(&vol, "/a", &d));
	{
		int others = 0, b = 0, ftxt = 0;
		while (sieffs_readdir(&d, &e) > 0) {
			checks++;
			if (!strcmp(e.name, "B") && e.is_dir)
				b++;
			else if (!strcmp(e.name, "f.TXT") && !e.is_dir && e.size == 5)
				ftxt++;
			else
				others++;
		}
		checks++;
		if (b != 1 || ftxt != 1 || others) {
			failures++;
			printf("FAIL dirs: listing of /A: B %d, f.TXT %d, others %d\n", b, ftxt, others);
		}
	}
	OK(sieffs_closedir(&d));
	EQ(count("/A"), 2);
	EQ(count("/A/B/C"), 1);
	/* Removing: a directory that is not empty stays. */
	EQ(sieffs_rmdir(&vol, "/A"), SIEFFS_ERR_NOTEMPTY);
	EQ(sieffs_unlink(&vol, "/A"), SIEFFS_ERR_ISDIR);
	EQ(sieffs_unlink(&vol, "/A/B"), SIEFFS_ERR_ISDIR);
	OK(sieffs_unlink(&vol, "/A/B/C/f.txt"));
	EQ(exists("/A/B/C/F.txt"), 0);
	OK(sieffs_rmdir(&vol, "/A/B/C"));
	EQ(exists("/A/B/C"), 0);
	EQ(count("/A/B"), 0);
	EQ(sieffs_rmdir(&vol, "/"), SIEFFS_ERR_INVAL);
	OK(sieffs_mkdir(&vol, "/A/B/C"));
	put("/A/B/C/g", "gg", 2);
	/* Renaming a file into another directory; onto a name that is taken it is refused (D1), and
	 * once that name is free it goes. */
	OK(sieffs_rename(&vol, "/A/f.TXT", "/A/B/renamed"));
	EQ(exists("/A/f.txt"), 0);
	EQ(verify_lit("/A/B/renamed", "upper", 5), 1);
	EQ(sieffs_rename(&vol, "/A/B/renamed", "/A/B/C/g"), SIEFFS_ERR_EXIST);
	EQ(verify_lit("/A/B/renamed", "upper", 5), 1);
	EQ(verify_lit("/A/B/C/g", "gg", 2), 1);
	OK(sieffs_unlink(&vol, "/A/B/C/g"));
	OK(sieffs_rename(&vol, "/A/B/renamed", "/A/B/C/g"));
	EQ(exists("/A/B/renamed"), 0);
	EQ(verify_lit("/A/B/C/G", "upper", 5), 1);
	EQ(count("/A/B/C"), 1);
	/* A directory moves. */
	OK(sieffs_mkdir(&vol, "/X"));
	OK(sieffs_rename(&vol, "/A/B/C", "/X/c"));
	EQ(exists("/A/B/C"), 0);
	EQ(verify_lit("/X/C/G", "upper", 5), 1);
	EQ(count("/X/C"), 1);
	EQ(count("/A/B"), 0);
	OK(sieffs_rename(&vol, "/X", "/A/B/X"));
	EQ(verify_lit("/A/B/X/c/G", "upper", 5), 1);
	/* Renaming onto itself changes nothing. */
	OK(sieffs_rename(&vol, "/A/B/X/c/G", "/A/B/X/c/G"));
	EQ(verify_lit("/A/B/X/c/G", "upper", 5), 1);
	/* Another case of its own name renames it, in place; stat gives the name as it is kept. */
	OK(sieffs_rename(&vol, "/A/B/X/c/G", "/A/B/X/c/g"));
	EQ(verify_lit("/A/B/X/c/G", "upper", 5), 1);
	EQ(count("/A/B/X/c"), 1);
	{
		sieffs_stat_t st;
		OK(sieffs_stat(&vol, "/A/B/X/C/G", &st));
		EQ(strcmp(st.name, "g"), 0);
		OK(sieffs_rename(&vol, "/A/B/X/c", "/A/B/X/C"));
		OK(sieffs_stat(&vol, "/a/b/x/c", &st));
		EQ(strcmp(st.name, "C"), 0);
		OK(sieffs_stat(&vol, "/", &st));
		EQ(st.name[0], 0);
	}
	/* A file onto a directory and a directory into its own subtree: refused, all stays. */
	EQ(sieffs_rename(&vol, "/A/B/X/c/G", "/A/B/X"), SIEFFS_ERR_ISDIR);
	EQ(verify_lit("/A/B/X/c/G", "upper", 5), 1);
	EQ(sieffs_rename(&vol, "/A/B/X", "/A/B/X/c"), SIEFFS_ERR_INVAL);
	EQ(verify_lit("/A/B/X/c/G", "upper", 5), 1);
	/* Names: too long, empty, and the separators. */
	{
		char longname[SIEFFS_NAME_MAX + 2];
		memset(longname, 'L', sizeof(longname) - 1);
		longname[sizeof(longname) - 1] = 0;
		EQ(sieffs_mkdir(&vol, longname), SIEFFS_ERR_NAMETOOLONG);
	}
	EQ(sieffs_mkdir(&vol, "/A/"), SIEFFS_ERR_EXIST);   /* the trailing separator is the directory's */
	OK(sieffs_stat(&vol, "/A//B", &st));   /* empty names are skipped */
	EQ(sieffs_stat(&vol, "/A/..", &st), SIEFFS_ERR_NOENT);   /* a name like any other */
	EQ(sieffs_stat(&vol, "/A/B/../B", &st), SIEFFS_ERR_NOENT);
	OK(sieffs_mkdir(&vol, "/A/B/X/c/D\xC3\xA9j\xC3\xA0-vu"));   /* Déjà-vu */
	EQ(sieffs_mkdir(&vol, "/A/B/X/c/d\xC3\xA9J\xC3\xA0-VU"), SIEFFS_ERR_EXIST);   /* DÉJÀ-VU's case */
	EQ(exists("/A/B/X/c/d\xC3\x89J\xC3\x80-VU"), layout_under_test != SIEFFS_LAYOUT_SGOLD); /* SGOLD folds ASCII only. */
	OK(sieffs_mkdir(&vol, "/A/B/X/c/\xD0\x9F\xD0\xB0\xD0\xBF\xD0\xBA\xD0\xB0"));  /* Папка */
	EQ(exists("/A/B/X/c/\xD0\x9F\xD0\x90\xD0\x9F\xD0\x9A\xD0\x90"), layout_under_test != SIEFFS_LAYOUT_SGOLD); /* ПАПКА */
	EQ(sieffs_mkdir(&vol, "/bad\x01"), SIEFFS_ERR_INVAL);
	{
		sieffs_dir_t dd;
		sieffs_dirent_t ee;
		int seen = 0;
		OK(sieffs_opendir(&vol, "/A/B/X/c", &dd));
		while (sieffs_readdir(&dd, &ee) > 0)
			seen += !strcmp(ee.name, "\xD0\x9F\xD0\xB0\xD0\xBF\xD0\xBA\xD0\xB0");
		OK(sieffs_closedir(&dd));
		EQ(seen, 1);
	}
	EQ(count("/A/B/X/c"), 3);
	/* Time and attributes. */
	sieffs_set_clock(&vol, sieffs_fat_time(2025, 3, 4, 5, 6, 8));
	put("/timed", "t", 1);
	OK(sieffs_stat(&vol, "/timed", &st));
	EQ(st.time, sieffs_fat_time(2025, 3, 4, 5, 6, 8));
	OK(sieffs_set_time(&vol, "/timed", 0x50000000u));
	OK(sieffs_stat(&vol, "/timed", &st));
	EQ(st.time, 0x50000000u);
	OK(sieffs_set_attr(&vol, "/timed", 0x0021));
	OK(sieffs_stat(&vol, "/timed", &st));
	EQ(st.attributes, 0x0021);
	long ops = sim.ops;
	OK(sieffs_set_time(&vol, "/timed", st.time));
	OK(sieffs_set_attr(&vol, "/timed", st.attributes | ATTR_DIR | 0x8000));
	EQ(sim.ops, ops);
	/* After a remount. */
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.readonly, 0);
	EQ(count("/A/B/X/c"), 3);
	EQ(verify_lit("/A/B/X/c/G", "upper", 5), 1);
	EQ(verify_lit("/timed", "t", 1), 1);
	OK(sieffs_stat(&vol, "/timed", &st));
	EQ(st.time, 0x50000000u);
	EQ(st.attributes, 0x0021);
	EQ(sim.failed, 0);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

static int t_many(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	char path[32];
	group = "many";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	/* More entries than one record of entries holds: the directory grows. */
	for (int i = 0; i < 100; i++) {
		snprintf(path, sizeof(path), "/f%03d", i);
		put(path, path, 5);
	}
	EQ(count("/"), 100);
	for (int i = 0; i < 100; i += 7) {
		snprintf(path, sizeof(path), "/f%03d", i);
		EQ(exists(path), 1);
	}
	for (int i = 1; i < 100; i += 3) {
		snprintf(path, sizeof(path), "/f%03d", i);
		OK(sieffs_unlink(&vol, path));
	}
	EQ(count("/"), 67);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(count("/"), 67);
	OKP(sieffs_gc(&vol, 0));
	EQ(count("/"), 67);
	for (int i = 0; i < 100; i++) {
		snprintf(path, sizeof(path), "/f%03d", i);
		if (i % 3 != 1)
			EQ(verify_lit(path, path, 5), 1);
		else
			EQ(exists(path), 0);
	}
	/* A file larger than a block. */
	uint32_t huge = sim.size < 700000 ? sim.size / 2 : 700000;
	put("/huge", NULL, huge);
	EQ(verify("/huge", huge), 1);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(verify("/huge", huge), 1);
	EQ(sim.failed, 0);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

static int t_full(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_file_t f;
	static char data[50000];
	char path[32];
	int live_first = 0;
	group = "full";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	/*
	 * Writes 50 KB files, the oldest removed as the twenty-first is in: 20 of them stay, 1 MB,
	 * where the volume keeps about 1.7 MiB. Over 200 files the blocks are worn out and reclaimed
	 * as the driver needs room, without the caller running sieffs_gc(): a reclaim always has an
	 * empty block to move to (B2), so the volume does not refuse a file while room is to be had.
	 */
	{
		int n = 0, r = 0, live = 0, first = 0;
		for (n = 0; n < 400; n++) {
			snprintf(path, sizeof(path), "/w%03d", n);
			fill(data, path, sizeof(data));
			r = sieffs_open(&vol, path, SIEFFS_O_WRONLY | SIEFFS_O_CREAT | SIEFFS_O_TRUNC, piece, &f);
			if (!r)
				r = sieffs_write(&f, data, sizeof(data));
			if (r > 0)
				r = sieffs_close(&f);
			if (r == SIEFFS_ERR_NOSPC)
				break;
			OK(r);
			live++;
			if (n >= 200)
				break;   /* enough wear on the volume */
			if (live > 20) {
				snprintf(path, sizeof(path), "/w%03d", first++);
				OK(sieffs_unlink(&vol, path));
				live--;
			}
		}
		/* FIRST is the oldest file not removed; the last one written may be the twenty-first. */
		live_first = first;
		checks++;
		if (n < 100) {
			failures++;
			printf("FAIL full: stopped at %d files (%d)\n", n, r);
		}
		/* What is there is whole, before and after a remount and a reclaim of everything dead. */
		for (int pass = 0; pass < 3; pass++) {
			if (pass == 1)
				OK(sieffs_mount(&vol, &sim.flash, &cfg));
			if (pass == 2)
				OKP(sieffs_gc(&vol, 0));
			for (int i = 0; i <= n; i++) {
				snprintf(path, sizeof(path), "/w%03d", i);
				if (i < live_first)
					EQ(exists(path), 0);
				else
					EQ(verify(path, sizeof(data)), 1);
			}
		}
	}
	EQ(sim.failed, 0);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

static int t_small(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	group = "small";
	/* A volume of two blocks: not much fits, but small files do. */
	sim_init(&sim, BS, 2, RULES);
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	OK(sieffs_format(&vol));
	put("/a", "aaa", 3);
	EQ(verify_lit("/a", "aaa", 3), 1);
	put("/b", NULL, 40000);
	EQ(verify("/b", 40000), 1);
	EQ(sim.failed, 0);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

/* Whether a file being renamed is openable under one of its two names. WHAT is the number
 * of bytes to read from it when it is under OLD (the new name may have it empty a moment). */
static int renamed_ok(const char *old, const char *new_, uint32_t what) {
	sieffs_stat_t st;
	sieffs_file_t f;
	if (!sieffs_stat(&vol, new_, &st))
		return 1;
	if (sieffs_stat(&vol, old, &st) || st.size < what)
		return 0;
	if (sieffs_open(&vol, old, SIEFFS_O_RDONLY, NULL, &f))
		return 0;
	{
		char got[16];
		int n = sieffs_read(&f, got, sizeof(got));
		sieffs_close(&f);
		return n >= 0;
	}
}

/*
 * A cut after every operation of a script: the volume must mount again with every file either
 * as it was, as the script leaves it, or gone.
 */
static int script(nor_sim_t *sim, const sieffs_config_t *cfg) {
	sieffs_file_t f;
	OK(sieffs_mount(&vol, &sim->flash, cfg));
	OK(sieffs_format(&vol));
	put_lit_reset();
	put("/keep", "kept whole", 10);
	put("/old", "old contents", 12);
	if (!sieffs_open(&vol, "/old", SIEFFS_O_RDWR, piece, &f)) {
		sieffs_write(&f, "NEW!", 4);
		sieffs_close(&f);
	}
	put("/cut", NULL, 5000);
	sieffs_mkdir(&vol, "/d");
	put("/d/moved", "move me", 7);
	put("/after-d", NULL, 100);   /* there once "move me" is whole */
	sieffs_rename(&vol, "/d/moved", "/moved");
	/* The safe update of a file: a new version written beside it, then renamed over it. */
	sieffs_rename(&vol, "/old", "/renamed");
	sieffs_unlink(&vol, "/keep");
	sieffs_rmdir(&vol, "/d");
	sieffs_gc(&vol, 0);
	script_ok = !script_failures();
	sieffs_unmount(&vol);
	return 0;
}

/*
 * Whether the driver, mounting read only, takes for every id the record the stock firmware's
 * mount takes (W4). A record whose move a cut stopped the firmware completes where the move
 * went, the driver reads where it was: the same bytes, not compared. NULL when it does.
 */
static const char *same_choice(nor_sim_t *sim, const sieffs_config_t *cfg) {
	static fw_result_t fw;
	static char why[160];
	sieffs_config_t ro = *cfg;
	int r;
	fw_mount(sim->data, sim->block_size, sim->nblocks, cfg->layout, cfg->name, cfg->scan_first, cfg->id_limit, &fw);
	if (fw.fatal)
		return NULL;
	ro.readonly = 1;
	r = sieffs_mount(&vol, &sim->flash, &ro);
	if (r)
		return "read only mount fails";
	why[0] = 0;
	for (uint32_t id = 0; id <= ID_MAX && !why[0]; id++) {
		rec_loc_t loc;
		int have = st_locate(&vol, id, &loc) == SIEFFS_OK;
		if (fw.block[id] == 0xFFFF) {
			if (have)
				snprintf(why, sizeof(why), "id %u: the driver has it, the firmware not", id);
			continue;
		}
		if (!have) {
			snprintf(why, sizeof(why), "id %u: the firmware has it, the driver not", id);
			continue;
		}
		{
			const uint8_t *e = sim->data + (size_t)fw.block[id] * sim->block_size + fw.fit[id];
			uint32_t st = (uint32_t)e[0] | (uint32_t)e[1] << 8 | (uint32_t)e[2] << 16 | (uint32_t)e[3] << 24;
			if (st != F_VALID)
				continue;   /* the move the firmware completes */
		}
		if (loc.block != fw.block[id] || loc.fit != fw.fit[id])
			snprintf(why, sizeof(why), "id %u: the driver takes block %u at 0x%x, the firmware block %u at 0x%x",
			         id, loc.block, loc.fit, fw.block[id], fw.fit[id]);
	}
	sieffs_unmount(&vol);
	return why[0] ? why : NULL;
}

static void sim_copy(nor_sim_t *to, const nor_sim_t *from) {
	memcpy(to->data, from->data, from->size);
	memcpy(to->mode, from->mode, from->size / SIM_REGION_SIZE + 1);
}

/* What the driver does after a cut and its mount, for a second cut: a write into the middle of
 * a file, a new file renamed, a file removed, and a reclaim. */
static void go_on(void) {
	sieffs_file_t f;
	if (!sieffs_open(&vol, "/cut", SIEFFS_O_RDWR, piece, &f)) {
		sieffs_seek(&f, 2100, SIEFFS_SEEK_SET);
		sieffs_write(&f, "second", 6);
		sieffs_close(&f);
	}
	put("/two", NULL, 700);
	sieffs_rename(&vol, "/two", "/three");
	sieffs_unlink(&vol, "/keep");
	sieffs_gc(&vol, 0);
}

/*
 * A second cut, after every operation of go_on() on the volume a first cut and the driver's
 * mount left: the firmware boots on what it leaves, and after the driver's mount again its
 * boot changes nothing. NULL when so.
 */
static const char *second_cuts(nor_sim_t *first, const sieffs_config_t *cfg) {
	static nor_sim_t sim;
	static char why[240];
	long total;
	sim_init(&sim, first->block_size, first->nblocks, first->flags);
	sim.silent = 1;
	sim_copy(&sim, first);
	quiet = 1;
	if (sieffs_mount(&vol, &sim.flash, cfg)) {
		quiet = 0;
		sim_free(&sim);
		return "the second mount fails";
	}
	sim.ops = 0;
	go_on();
	total = sim.ops;
	why[0] = 0;
	for (long j = 0; j < total && !why[0]; j++) {
		const char *w;
		int r;
		sim_copy(&sim, first);
		sim.ops = 0;
		sim_cut(&sim, -1);
		sieffs_mount(&vol, &sim.flash, cfg);
		sim.ops = 0;
		sim_cut(&sim, j);
		go_on();
		sim_cut(&sim, -1);
		w = firmware_takes(&sim, cfg, 0);
		if (w) {
			snprintf(why, sizeof(why), "second cut at %ld of %ld, before the driver: %s", j, total, w);
			break;
		}
		w = same_choice(&sim, cfg);
		if (w) {
			snprintf(why, sizeof(why), "second cut at %ld of %ld: %s", j, total, w);
			break;
		}
		r = sieffs_mount(&vol, &sim.flash, cfg);
		if (r || vol.readonly) {
			snprintf(why, sizeof(why), "second cut at %ld of %ld: mount %d, read only %d", j, total, r, vol.readonly);
			break;
		}
		w = firmware_takes(&sim, cfg, 1);
		if (w)
			snprintf(why, sizeof(why), "second cut at %ld of %ld, after the driver's mount: %s", j, total, w);
	}
	quiet = 0;
	sim_free(&sim);
	return why[0] ? why : NULL;
}

static int t_power(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	long total, k, bad = 0;
	int kept;
	static char before_driver[300];
	/* Second cuts after every first one take long: SIEFFS_TEST_QUICK runs them after one in 8. */
	int quick = getenv("SIEFFS_TEST_QUICK") != NULL, second;
	long seen_reclaim = 0, seen_dup = 0, seen_incomplete = 0;
	group = "power";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	nliterals = 0;
	sim_init(&sim, BS, NB, RULES);
	script(&sim, &cfg);
	total = sim.ops;
	EQ(sim.failed, 0);
	if (!script_ok) {
		printf("FAIL power: the script itself fails\n");
		sim_free(&sim);
		return -1;
	}
	sim_free(&sim);
	kept = failures;
	for (k = 0; k < total; k++) {
		int r;
		second = !quick || k % 8 == 0;
		sim_init(&sim, BS, NB, RULES);
		sim.silent = 1;
		sim_cut(&sim, k);
		nliterals = 2;   /* the first two literals are the script's */
		quiet = 1;
		script(&sim, &cfg);   /* its failures are the cut's */
		quiet = 0;
		failures = kept;
		sim_cut(&sim, -1);
		/* The stock firmware boots on what the cut left, before the driver has seen it: judged
		 * below, where a cut in the format itself is told apart. */
		{
			const char *w = firmware_takes(&sim, &cfg, 0);
			seen_reclaim += fw.reclaim;
			seen_dup += fw.duplicates;
			seen_incomplete += fw.incomplete;
			if (!w)
				w = same_choice(&sim, &cfg);
			snprintf(before_driver, sizeof(before_driver), "%s", w ? w : "");
		}
		r = sieffs_mount(&vol, &sim.flash, &cfg);
		checks++;
		if (!r && sieffs_formatted(&vol) && before_driver[0]) {
			bad++;
			if (bad < 8)
				printf("FAIL power: cut at %ld of %ld, before the driver: %s\n", k, total, before_driver);
		}
		if (r) {
			bad++;
			if (bad < 8)
				printf("FAIL power: cut at %ld of %ld: mount -> %d\n", k, total, r);
		} else if (!sieffs_formatted(&vol)) {
			/* A cut in the format itself: nothing is promised. */
		} else if (vol.readonly) {
			bad++;
			if (bad < 8)
				printf("FAIL power: cut at %ld of %ld: mounted read only\n", k, total);
		} else {
			/* Every file is as it was, as the script leaves it, or gone. */
			const char *why = NULL;
			int nmoved = exists("/moved"), dmoved = exists("/d/moved");
			if (!verify_lit_q("/keep", "kept whole", 10))
				why = "/keep";
			if (!cut_ok("/cut", 5000))
				why = why ? why : "/cut";
			if (nmoved && !verify_lit_q("/moved", "move me", 7))
				why = why ? why : "/moved";
			if (dmoved && !verify_lit_q("/d/moved", "move me", 7))
				why = why ? why : "/d/moved";
			/* A cut inside the rename leaves it in both directories, as with the firmware. */
			if (exists("/d") && count("/d") > 1)
				why = why ? why : "/d";
			/* A file being renamed is under its old or its new name, never under neither: /old,
			 * which the script renames over "renamed" once /cut exists, and "move me", which
			 * it moves out of /d once /after-d exists. */
			if (!renamed_ok("/old", "/renamed", 12) && exists("/cut"))
				why = why ? why : "/old under no name";
			if (!renamed_ok("/d/moved", "/moved", 7) && exists("/after-d"))
				why = why ? why : "moved under no name";
			/* The driver's mount left the volume as the firmware's boot would. */
			if (!why)
				why = firmware_takes(&sim, &cfg, 1);
			/* A second cut, in what the driver does next. */
			if (!why && second)
				why = second_cuts(&sim, &cfg);
			if (!why) {
				sieffs_unmount(&vol);
				sieffs_mount(&vol, &sim.flash, &cfg);
			}
			/* The driver writes on, and the stock firmware still boots on the volume. */
			if (!why) {
				quiet = 1;
				put("/later", NULL, 3000);
				quiet = 0;
				why = firmware_takes(&sim, &cfg, 0);
			}
			/* What is on the volume stays readable after a reclaim. */
			{ int g = sieffs_gc(&vol, 0);
			  if (g < 0) {
				static char w[16];
				snprintf(w, sizeof(w), "gc %d", g);
				why = why ? why : w;
			  } }
			if (!cut_ok("/cut", 5000))
				why = why ? why : "/cut after gc";
			if (!verify_lit_q("/moved", "move me", 7) && nmoved)
				why = why ? why : "/moved after gc";
			if (why) {
				bad++;
				{ static int shown; if (shown < 14) { printf("FAIL power: cut at %ld of %ld: %s\n", k, total, why); shown++; } }
			}
		}
		sim_free(&sim);
	}
	EQ(bad, 0);
	/* The cuts left what the mount repairs: a reclaim, two records of one id, a write in its
	 * data. */
	EQ(seen_reclaim > 0, 1);
	EQ(seen_dup > 0, 1);
	EQ(seen_incomplete > 0, 1);
	nliterals = 0;
	return 0;
}

/* What the power test's script left unaccounted for: its files' failures after its own run. */
static int script_failures(void) {
	sieffs_stat_t st;
	return !(exists("/renamed") && !exists("/old") && exists("/cut") && exists("/moved") && !exists("/d") &&
	         !sieffs_stat(&vol, "/cut", &st) && st.size == 5000);
}

/* The available payload should track how many whole pieces a file can take. */
static int t_writable_space(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_file_t f;
	static uint8_t data[CHUNK];
	uint32_t total, available, left, written = 0;
	int r;
	group = "writable_space";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	sieffs_statvfs(&vol, &total, &available);
	EQ(available > 0 && available <= total, 1);
	OK(sieffs_open(&vol, "/big", SIEFFS_O_WRONLY | SIEFFS_O_CREAT, piece, &f));
	while ((r = sieffs_write(&f, data, CHUNK)) == CHUNK)
		written += CHUNK;
	EQ(r, SIEFFS_ERR_NOSPC);
	OK(sieffs_close(&f));
	EQ(written <= available && available - written < 2 * CHUNK, 1);
	sieffs_statvfs(&vol, NULL, &left);
	EQ(left < CHUNK, 1);
	OK(sieffs_unlink(&vol, "/big"));
	sieffs_statvfs(&vol, NULL, &left);
	EQ(left, available);
	sim_free(&sim);
	return 0;
}

/* The capacity and the free space as the stock firmware tells them over OBEX (F13), on volumes of
 * the phones' own sizes. The stock EL71's answer for its dump, 17573880 and 6435064, the driver
 * gives for the same dump too (checked by hand, a dump being no test fixture). */
static int t_space(void) {
	nor_sim_t sim;
	sieffs_config_t cfg;
	static sieffs_block_t phone_blocks[222];
	uint32_t total, free_bytes;
	const int elka = layout_under_test == SIEFFS_LAYOUT_ELKA;
	group = "space";
	sim_init(&sim, elka ? 256u * 1024u : 128u * 1024u, elka ? 71 : 222, RULES);
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	cfg.blocks = phone_blocks;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	OK(sieffs_format(&vol));
	sieffs_obex_space(&vol, &total, &free_bytes);
	EQ(total, elka ? 17573880u : 27085295u);
	EQ(free_bytes, elka ? 17570012u : 27084361u);
	put("/a", "aaa", 3);
	sieffs_obex_space(&vol, &total, &free_bytes);
	EQ(total, elka ? 17573880u : 27085295u);
	EQ(free_bytes, elka ? 17569852u : 27084296u);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

/*
 * What writing costs does not depend on how many calls do the writing (W3): a piece is one record
 * whoever writes it, and a file one header. The limits are what the stock firmware wrote for the
 * same files in pmb887x-emu, over OBEX: 300 bytes replacing 300 bytes 17.3 operations each on the
 * S75 and 18.1 on the EL71, a 153,616 byte file written new 1,153 and 1,835.
 */
static int t_cost(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_file_t f;
	static uint8_t data[153616];
	long one = 0, again = 0;
	group = "cost";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	fill((char *)data, "/wall", sizeof(data));
	/* Written once, so that every pass after it rewrites the file: the old file's records are
	 * marked deleted in each, one operation for each of its 151. Then whole, in pieces of 4096,
	 * of 512, and of 7 bytes. */
	for (int pass = 0; pass < 5; pass++) {
		/* Compare real replacements even when the whole file fits in one call. */
		if (pass)
			data[0] ^= 1;
		uint32_t step = pass <= 1 ? sizeof(data) : pass == 2 ? 4096 : pass == 3 ? 512 : 7;
		long before = sim.programs;
		OK(sieffs_open(&vol, "/wall", SIEFFS_O_WRONLY | SIEFFS_O_CREAT | SIEFFS_O_TRUNC, piece, &f));
		for (uint32_t o = 0; o < sizeof(data); o += step) {
			uint32_t n = sizeof(data) - o < step ? sizeof(data) - o : step;
			EQ(sieffs_write(&f, data + o, n), (int)n);
		}
		OK(sieffs_close(&f));
		if (pass == 1)
			one = sim.programs - before;
		if (!pass)
			again = sim.again - (long)vol.nrecords - (long)sim.nblocks;
		if (pass)
			EQ(sim.programs - before, one);
	}
	/* No cell is programmed twice on the way but one byte a record, the entry's state, which
	 * the state program writes and the entry's program again (W1, steps 1 and 2), a block
	 * header's at a format, and one byte of the entry the directory takes for the file. On the
	 * S75's layout the second half of every record once was, the data being programmed in steps
	 * meant for the EL71's 1 KiB regions. */
	if (again > 1) {
		failures++;
		printf("FAIL cost: %ld bytes of a new file programmed again\n", again);
	}
	checks++;
	if (one > 1153) {
		failures++;
		printf("FAIL cost: a 153,616 byte file rewritten takes %ld operations\n", one);
	}
	checks++;
	EQ(verify("/wall", sizeof(data)), 1);
	/* A file of 300 bytes, written whole and in calls of 7 bytes, then rewritten to the same
	 * length each time: the piece's record and the header, nothing cut away first. */
	for (int pass = 0; pass < 2; pass++) {
		uint32_t step = pass ? 7 : 300;
		long before;
		OK(sieffs_open(&vol, "/set", SIEFFS_O_WRONLY | SIEFFS_O_CREAT | SIEFFS_O_TRUNC, piece, &f));
		for (uint32_t i = 0; i < 300; i += step)
			EQ(sieffs_write(&f, data + i, step), (int)step);
		OK(sieffs_close(&f));
		before = sim.programs;
		OK(sieffs_open(&vol, "/set", SIEFFS_O_WRONLY | SIEFFS_O_TRUNC, piece, &f));
		EQ(f.size, 0);
		for (uint32_t i = 0; i < 300; i += step)
			EQ(sieffs_write(&f, data + i, step), (int)step);
		OK(sieffs_close(&f));
		if (sim.programs - before > 17) {
			failures++;
			printf("FAIL cost: 300 bytes over 300 bytes take %ld operations\n", sim.programs - before);
		}
		checks++;
	}
	/* A file opened to be rewritten and closed empty is empty. */
	OK(sieffs_open(&vol, "/set", SIEFFS_O_WRONLY | SIEFFS_O_TRUNC, piece, &f));
	EQ(f.size, 0);
	OK(sieffs_close(&f));
	EQ(verify("/set", 0), 1);
	/* Read back through the handle that writes, then written on: what waits goes to the flash. */
	OK(sieffs_open(&vol, "/rdwr", SIEFFS_O_WRONLY | SIEFFS_O_CREAT | SIEFFS_O_TRUNC, piece, &f));
	EQ(sieffs_write(&f, "abc", 3), 3);
	EQ(f.size, 3);
	EQ(sieffs_seek(&f, 0, SIEFFS_SEEK_SET), 0);
	{
		char got[8];
		EQ(sieffs_read(&f, got, 3), 3);
		EQ(memcmp(got, "abc", 3), 0);
	}
	EQ(sieffs_write(&f, "de", 2), 2);
	OK(sieffs_close(&f));
	EQ(verify_lit("/rdwr", "abcde", 5), 1);
	/* Written at two places apart: what waits at the one goes to the flash before the other. */
	OK(sieffs_open(&vol, "/two", SIEFFS_O_WRONLY | SIEFFS_O_CREAT | SIEFFS_O_TRUNC, piece, &f));
	EQ(sieffs_write(&f, "one", 3), 3);
	EQ(sieffs_seek(&f, 100, SIEFFS_SEEK_SET), 100);
	EQ(sieffs_write(&f, "TWO", 3), 3);
	OK(sieffs_close(&f));
	OK(sieffs_open(&vol, "/two", SIEFFS_O_RDONLY, NULL, &f));
	{
		char got[128];
		EQ(sieffs_read(&f, got, 3), 3);
		EQ(memcmp(got, "one", 3), 0);
		EQ(sieffs_seek(&f, 100, SIEFFS_SEEK_SET), 100);
		EQ(sieffs_read(&f, got, 3), 3);
		EQ(memcmp(got, "TWO", 3), 0);
	}
	OK(sieffs_close(&f));
	/* Sized first, then written over from the start, as a copy does: the new bytes are read. */
	{
		static char data[4053], got[4053];
		fill(data, "/sized", sizeof(data));
		OK(sieffs_open(&vol, "/sized", SIEFFS_O_RDWR | SIEFFS_O_CREAT | SIEFFS_O_TRUNC, piece, &f));
		OK(sieffs_truncate(&f, sizeof(data)));
		EQ(sieffs_seek(&f, 0, SIEFFS_SEEK_SET), 0);
		EQ(sieffs_write(&f, data, sizeof(data)), (long)sizeof(data));
		OK(sieffs_close(&f));
		OK(sieffs_open(&vol, "/sized", SIEFFS_O_RDONLY, NULL, &f));
		EQ(sieffs_read(&f, got, sizeof(got)), (long)sizeof(got));
		EQ(memcmp(got, data, sizeof(data)), 0);
		OK(sieffs_close(&f));
	}
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

/*
 * A volume as a used disk of the stock firmware's is (B2): every block full to its last slot,
 * with live and dead records in each, and nothing free but a block or two with nothing live.
 * A new record then fits nowhere, and the live records of the block a reclaim would erase fit
 * nowhere either: the empty block a reclaim makes is where they go, and it is kept for that
 * until the next. Writes must go on while there is dead space to reclaim.
 */
static int t_used(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_file_t f;
	static char data[20000];
	static sieffs_block_t small[16];
	char path[32];
	int filled = 0, added = 0, r;
	group = "used";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	cfg.blocks = small;
	sim_init(&sim, 0x10000, 16, RULES);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	OK(sieffs_format(&vol));
	/* Filled to the end: no block has room left. */
	for (; filled < 200; filled++) {
		int opened;
		snprintf(path, sizeof(path), "/w%03d", filled);
		r = sieffs_open(&vol, path, SIEFFS_O_WRONLY | SIEFFS_O_CREAT | SIEFFS_O_TRUNC, piece, &f);
		opened = !r;
		if (!r) {
			fill(data, path, sizeof(data));
			r = sieffs_write(&f, data, sizeof(data));
		}
		if (r > 0)
			r = SIEFFS_OK;
		else if (!r)
			r = SIEFFS_ERR_IO;
		if (!r)
			r = sieffs_close(&f);
		else if (opened)
			sieffs_close(&f);
		if (r == SIEFFS_ERR_NOSPC)
			break;
		OK(r);
	}
	if (filled < 30) {
		printf("FAIL used: only %d files fill 16 blocks of 64 KiB\n", filled);
		return -1;
	}
	/* The oldest ones go, whole blocks of them, and then every third of the rest. */
	for (int i = 0; i < 8; i++) {
		snprintf(path, sizeof(path), "/w%03d", i);
		OK(sieffs_unlink(&vol, path));
	}
	for (int i = 11; i < filled; i += 3) {
		snprintf(path, sizeof(path), "/w%03d", i);
		OK(sieffs_unlink(&vol, path));
	}
	for (; added < 200; added++) {
		snprintf(path, sizeof(path), "/w%03d", filled + added);
		int opened;
		r = sieffs_open(&vol, path, SIEFFS_O_WRONLY | SIEFFS_O_CREAT | SIEFFS_O_TRUNC, piece, &f);
		opened = !r;
		if (!r) {
			fill(data, path, sizeof(data));
			r = sieffs_write(&f, data, sizeof(data));
		}
		if (r > 0)
			r = SIEFFS_OK;
		else if (!r)
			r = SIEFFS_ERR_IO;
		if (!r)
			r = sieffs_close(&f);
		else if (opened)
			sieffs_close(&f);
		if (r == SIEFFS_ERR_NOSPC)
			break;
		OK(r);
	}
	/* More than the two blocks that were dead whole: a third of every other block is dead too. */
	if (added < 14) {
		failures++;
		printf("FAIL used: %d files more fit on a volume with a third of it to reclaim\n", added);
	}
	checks++;
	for (int i = 0; i < added; i++) {
		snprintf(path, sizeof(path), "/w%03d", filled + i);
		EQ(verify(path, sizeof(data)), 1);
	}
	for (int i = 8; i < filled; i++) {
		snprintf(path, sizeof(path), "/w%03d", i);
		if (i % 3 == 11 % 3 && i >= 11)
			EQ(exists(path), 0);
		else
			EQ(verify(path, sizeof(data)), 1);
	}
	EQ(sim.failed, 0);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

/* A volume of one-record files, as full as it gets, with every other one of a range gone and
 * filled again: there a file's header is what finds no room, and its write is what runs the
 * reclaim, which moves records with the buffer the header is composed in. */
static int t_tiny(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_file_t f;
	char data[100], path[32];
	static sieffs_block_t small[8];
	int filled = 0, added = 0, r;
	group = "tiny";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	cfg.blocks = small;
	sim_init(&sim, 0x8000, 8, RULES);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	OK(sieffs_format(&vol));
	for (; filled < 3000; filled++) {
		snprintf(path, sizeof(path), "/t%04d", filled);
		fill(data, path, sizeof(data));
		r = sieffs_open(&vol, path, SIEFFS_O_WRONLY | SIEFFS_O_CREAT | SIEFFS_O_TRUNC, piece, &f);
		if (!r) {
			r = sieffs_write(&f, data, sizeof(data));
			if (r > 0)
				r = SIEFFS_OK;
			else if (!r)
				r = SIEFFS_ERR_IO;
		}
		if (!r)
			r = sieffs_close(&f);
		if (r == SIEFFS_ERR_NOSPC)
			break;
		OK(r);
	}
	if (filled < 200) {
		printf("FAIL tiny: only %d files fill 8 blocks of 32 KiB\n", filled);
		return -1;
	}
	for (int i = 0; i < filled; i += 2) {
		snprintf(path, sizeof(path), "/t%04d", i);
		OK(sieffs_unlink(&vol, path));
	}
	for (; added < 3000; added++) {
		snprintf(path, sizeof(path), "/t%04d", filled + added);
		fill(data, path, sizeof(data));
		r = sieffs_open(&vol, path, SIEFFS_O_WRONLY | SIEFFS_O_CREAT | SIEFFS_O_TRUNC, piece, &f);
		if (!r) {
			r = sieffs_write(&f, data, sizeof(data));
			if (r > 0)
				r = SIEFFS_OK;
			else if (!r)
				r = SIEFFS_ERR_IO;
		}
		if (!r)
			r = sieffs_close(&f);
		if (r == SIEFFS_ERR_NOSPC)
			break;
		OK(r);
	}
	if (added < filled / 4) {
		failures++;
		printf("FAIL tiny: %d files more fit on a volume with half of it to reclaim\n", added);
	}
	for (int i = 1; i < filled; i += 2) {
		snprintf(path, sizeof(path), "/t%04d", i);
		EQ(verify(path, sizeof(data)), 1);
	}
	for (int i = 0; i < added; i++) {
		snprintf(path, sizeof(path), "/t%04d", filled + i);
		EQ(verify(path, sizeof(data)), 1);
	}
	EQ(sim.failed, 0);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

static uint32_t raw32(const nor_sim_t *sim, uint32_t off) {
	const uint8_t *b = sim->data + off;
	return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

static void plant32(nor_sim_t *sim, uint32_t off, uint32_t v) {
	for (int i = 0; i < 4; i++)
		sim->data[off + i] = (uint8_t)(v >> (8 * i));
}

static uint32_t id_of(const char *path) {
	sieffs_file_t f;
	uint32_t id;
	if (sieffs_open(&vol, path, SIEFFS_O_RDONLY, NULL, &f))
		return ID_NONE;
	id = f.id;
	sieffs_close(&f);
	return id;
}

/*
 * What the firmware's mount repairs, planted into a volume the way a cut of power leaves it
 * (W2, W4, B3), and repaired by the driver's mount as the firmware's boot does: a state word
 * programmed half way, an entry whose write stopped in its data, two valid records of one id,
 * an erased block and one whose format stopped, and a reclaim that stopped.
 */
static int t_mount(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	const int elka = layout_under_test == SIEFFS_LAYOUT_ELKA;
	const uint32_t unit = elka ? 32u : 16u, hdr = elka ? BS - 32u : 0u;
	uint32_t idb, bi, fit, nf, size, lo = 0xFFFFFFFFu, hi = 0;
	rec_loc_t loc;
	long before;
	group = "mount";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	put_lit_reset();
	put("/a", NULL, 3000);
	put("/b", "bee", 3);
	put("/c", "sea", 3);
	idb = id_of("/b");

	/* Nothing to repair: a mount writes nothing; a read only mount neither, ever. */
	before = sim.programs + sim.erases;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(sim.programs + sim.erases, before);

	/* Two valid records of /b's header: a copy of it, its inline bytes with it, under the last
	 * entry of its block. The one found first, the original, is kept; the copy is deleted. */
	OK(st_locate(&vol, idb, &loc));
	bi = loc.block;
	fit = loc.fit;
	size = loc.size;
	nf = vol.blocks[bi].fit_next - unit;
	{
		uint32_t span = st_fit_size(&vol, size), from = bi * BS + fit + unit - span, to = bi * BS + nf + unit - span;
		memcpy(sim.data + to, sim.data + from, span);
	}
	/* An entry whose write stopped in its data, under the copy: F0, programmed half way (F4). */
	{
		uint32_t at = nf - st_fit_size(&vol, size), e = bi * BS + at;
		plant32(&sim, e, 0xFFFFFFF4u);
		plant32(&sim, e + 4, 0x500);
		plant32(&sim, e + 8, 100);
		plant32(&sim, e + 12, vol.blocks[bi].data_end);
		/* A read only mount writes nothing. */
		before = sim.programs + sim.erases;
		cfg.readonly = 1;
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		EQ(vol.readonly, 1);
		EQ(sim.programs + sim.erases, before);
		cfg.readonly = 0;
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		EQ(vol.readonly, 0);
		EQ(raw32(&sim, bi * BS + fit), 0xFFFFFFC0u);
		EQ(raw32(&sim, bi * BS + nf), 0xFFFFFF00u);
		EQ(raw32(&sim, e), 0xFFFFFF00u);
	}
	EQ(verify_lit("/b", "bee", 3), 1);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	/* Written on: the next entry goes under the deleted ones, and the firmware still boots. */
	put("/d", NULL, 1500);
	FIRMWARE_TAKES(&sim, &cfg, 1);

	/* An erased block, one whose format stopped after its state, and an erase counter apart:
	 * both are formatted at the mount with the counter the firmware gives them, the middle of
	 * the formatted blocks'. */
	sieffs_unmount(&vol);
	plant32(&sim, 2 * BS + hdr + 8, 10);   /* block 2 erased ten times */
	memset(sim.data + 7 * BS, 0xFF, BS);
	memset(sim.data + 6 * BS, 0xFF, BS);
	plant32(&sim, 6 * BS + hdr + 12, 0xFFFFFFFCu);
	for (uint32_t b = 0; b < 6; b++) {
		uint32_t c = sim.data[b * BS + hdr + 8] | (uint32_t)sim.data[b * BS + hdr + 9] << 8;
		lo = c < lo ? c : lo;
		hi = c > hi ? c : hi;
	}
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.nformatted, NB);
	for (uint32_t b = 6; b < 8; b++) {
		EQ(raw32(&sim, b * BS + hdr + 12), 0xFFFFFFF0u);
		EQ(memcmp(sim.data + b * BS + hdr, "FFS_0\0\0\0", 8), 0);
		EQ(sim.data[b * BS + hdr + 8] | sim.data[b * BS + hdr + 9] << 8, (lo + hi) / 2);
	}
	FIRMWARE_TAKES(&sim, &cfg, 1);

	/* A reclaim that stopped once its header said so, its C0 programmed half way: finished at
	 * the mount, the block erased with its counter one more, the files moved. */
	OK(st_locate(&vol, id_of("/a"), &loc));
	bi = loc.block;
	{
		uint32_t c = sim.data[bi * BS + hdr + 8] | (uint32_t)sim.data[bi * BS + hdr + 9] << 8;
		sieffs_unmount(&vol);
		plant32(&sim, bi * BS + hdr + 12, 0xFFFFFFE0u);
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		EQ(vol.blocks[bi].nentries, 0);
		EQ(raw32(&sim, bi * BS + hdr + 12), 0xFFFFFFF0u);
		EQ(sim.data[bi * BS + hdr + 8] | sim.data[bi * BS + hdr + 9] << 8, c + 1);
	}
	EQ(verify("/a", 3000), 1);
	EQ(verify_lit("/b", "bee", 3), 1);
	EQ(verify_lit("/c", "sea", 3), 1);
	EQ(verify("/d", 1500), 1);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	EQ(sim.failed, 0);
	sim_free(&sim);
	return 0;
}

/* Rewrites every third of t_order's files a byte longer, and reclaims a block. */
/* Enough files that rewriting every third one sends records to other blocks than their old
 * ones, on both layouts. */
#define ORDER_FILES 42

static void order_rewrite(void) {
	char path[16];
	for (int i = 0; i < ORDER_FILES; i += 3) {
		snprintf(path, sizeof(path), "/o%02d", i);
		put(path, NULL, 601);
	}
	sieffs_gc(&vol, 3);
}

/*
 * The firmware's order (W4) where it matters: a volume of small blocks, its files in many of
 * them, rewritten so that a new record goes to another block than its old one, with a cut after
 * every operation. The driver reading read only takes for every id the record the firmware
 * takes, whichever block the phone's table lists first; and its mount leaves what the
 * firmware's boot would.
 */
static int t_order(void) {
	sieffs_config_t cfg;
	static nor_sim_t sim, base;
	static sieffs_block_t small[8];
	char path[16];
	long total;
	int cross = 0, bad = 0;
	group = "order";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	cfg.blocks = small;
	sim_init(&sim, 0x8000, 8, RULES);
	sim.silent = 1;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	OK(sieffs_format(&vol));
	for (int i = 0; i < ORDER_FILES; i++) {
		snprintf(path, sizeof(path), "/o%02d", i);
		put(path, NULL, 600);
	}
	sim_init(&base, 0x8000, 8, RULES);
	sim_copy(&base, &sim);
	sim.ops = 0;
	order_rewrite();
	total = sim.ops;
	for (long j = 0; j < total; j++) {
		const char *w;
		sim_copy(&sim, &base);
		sim_cut(&sim, -1);
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		sim.ops = 0;
		sim_cut(&sim, j);
		quiet = 1;
		order_rewrite();
		quiet = 0;
		sim_cut(&sim, -1);
		w = firmware_takes(&sim, &cfg, 0);
		cross += fw.cross;
		for (uint32_t sf = 0; !w && sf < 8; sf++) {
			sieffs_config_t c = cfg;
			c.scan_first = sf;
			w = same_choice(&sim, &c);
		}
		if (!w) {
			OK(sieffs_mount(&vol, &sim.flash, &cfg));
			w = firmware_takes(&sim, &cfg, 1);
		}
		for (int i = 0; !w && i < ORDER_FILES; i++) {
			sieffs_stat_t st;
			snprintf(path, sizeof(path), "/o%02d", i);
			if (sieffs_stat(&vol, path, &st) || (st.size != 600 && st.size != 601 && st.size != 0))
				w = "a file lost";
			else if (st.size && !verify(path, st.size))
				w = "a file's bytes";
		}
		if (w) {
			bad++;
			if (bad < 6)
				printf("FAIL order: cut at %ld of %ld: %s\n", j, total, w);
		}
	}
	EQ(bad, 0);
	/* The cuts left records of one id in two blocks. */
	checks++;
	if (!cross) {
		failures++;
		printf("FAIL order: no cut left two records of one id in two blocks\n");
	}
	sim_free(&base);
	sim_free(&sim);
	return 0;
}

/*
 * A volume worked at its full point: files of random sizes created, rewritten to other sizes and
 * deleted, many writes refused for want of room. After every operation the firmware's mount must
 * take the volume; its last check (W6) wants one block able to take the live records of the
 * block it would reclaim next, which room left spread over many blocks would not give.
 */
static int t_fill(void) {
	sieffs_config_t cfg;
	static nor_sim_t sim;
	static sieffs_block_t small[16];
	static uint32_t len[256];
	char path[16];
	uint32_t seed = 12345u + (uint32_t)layout_under_test, refused = 0;
	int bad = 0, ops = getenv("SIEFFS_TEST_QUICK") ? 1500 : 6000;
	group = "fill";
	for (uint32_t bsz = 0x8000; bsz <= 0x10000; bsz *= 2) {
		cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
		cfg.blocks = small;
		sim_init(&sim, bsz, 8, RULES);
		sim.silent = 1;
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		OK(sieffs_format(&vol));
		memset(len, 0, sizeof(len));
		for (int op = 0; op < ops && bad < 4; op++) {
			uint32_t i, size;
			const char *w;
			seed = seed * 1103515245u + 12345u;
			i = (seed >> 8) % 256;
			seed = seed * 1103515245u + 12345u;
			size = (seed >> 8) % ((seed >> 30) == 0 ? 6000u : 1300u) + 1;
			snprintf(path, sizeof(path), "/f%03u", i);
			quiet = 1;
			if (len[i] && (seed & 0x700) == 0) {
				if (!sieffs_unlink(&vol, path))
					len[i] = 0;
			} else {
				sieffs_stat_t st;
				int before = failures;
				put(path, NULL, size);
				if (failures != before)
					failures = before;
				if (!sieffs_stat(&vol, path, &st) && st.size == size && verify(path, size))
					len[i] = size;
				else
					refused++, len[i] = sieffs_stat(&vol, path, &st) ? 0 : st.size;
			}
			quiet = 0;
			w = firmware_takes(&sim, &cfg, 1);
			if (w) {
				printf("FAIL fill: 0x%x blocks, operation %d: %s\n", bsz, op, w);
				bad++;
			}
		}
		/* What the firmware takes, the driver also mounts and reads. */
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		for (uint32_t i = 0; i < 256; i++) {
			sieffs_stat_t st;
			snprintf(path, sizeof(path), "/f%03u", i);
			if (len[i]) {
				OK(sieffs_stat(&vol, path, &st));
				EQ(st.size, len[i]);
				EQ(verify(path, len[i]), 1);
			}
		}
		sim_free(&sim);
	}
	EQ(bad, 0);
	checks++;
	if (refused < 50) {
		failures++;
		printf("FAIL fill: only %u writes refused; the volume was not worked full\n", refused);
	}
	return 0;
}

/*
 * The record index on its own: ids put and removed at random in a small table, which then holds
 * exactly the ids a plain array says it does, each where it was last put. Removing an id shifts
 * back the ids after it that probed past it; one left behind a free slot is lost to the lookups,
 * and the next record given its id makes a second record of it on the flash.
 */
static int t_index(void) {
	static sieffs_volume_t iv;
	static uint32_t ik[64], ivals[64], where[512];
	uint32_t seed = 7, n = 0;
	int bad = 0;
	group = "index";
	if (layout_under_test != SIEFFS_LAYOUT_ELKA)
		return 0;
	memset(&iv, 0, sizeof(iv));
	iv.layout = SIEFFS_LAYOUT_ELKA;
	iv.keys = ik;
	iv.vals = ivals;
	iv.nslots = 64;
	iv.index_shift = 32 - st_top_bit(iv.nslots);
	memset(ik, 0xFF, sizeof(ik));
	memset(where, 0xFF, sizeof(where));
	for (int op = 0; op < 200000 && bad < 3; op++) {
		uint32_t id;
		rec_loc_t loc;
		seed = seed * 1103515245u + 12345u;
		id = (seed >> 8) % 512;
		if (where[id] != 0xFFFFFFFFu && (seed >> 30) < 2) {
			st_index_remove(&iv, id);
			where[id] = 0xFFFFFFFFu;
			n--;
		} else if (where[id] != 0xFFFFFFFFu || n < 48) {
			loc.block = op & 7;
			loc.fit = (uint32_t)(op & 0x7FF) << 5;
			if (st_index_put(&iv, id, &loc) == SIEFFS_OK) {
				if (where[id] == 0xFFFFFFFFu)
					n++;
				where[id] = loc.block << 16 | loc.fit >> 5;
			}
		}
		for (uint32_t i = 0; i < 512; i++) {
			int has = st_index_get(&iv, i, &loc);
			if (has != (where[i] != 0xFFFFFFFFu) || (has && (loc.block << 16 | loc.fit >> 5) != where[i])) {
				printf("FAIL index: after operation %d id %u is %s\n", op, i, has ? "wrong" : "lost");
				bad++;
				break;
			}
		}
	}
	EQ(bad, 0);
	EQ(iv.nrecords, n);
	return 0;
}

/*
 * The ids the firmware's index holds (F14): with a limit, files are made until the ids run out,
 * some deleted and others made, so that the ids given out wrap; no record has an id the
 * firmware's index would stop on. Without the limit the same steps go past it, which the model
 * must see.
 */
static int ids_run(uint32_t limit, uint32_t check_limit, int *refused, const char **w) {
	sieffs_config_t cfg;
	static nor_sim_t sim;
	char path[16];
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	cfg.id_limit = limit;
	OK(format_sim(&sim, &cfg, RULES));
	*refused = 0;
	quiet = 1;
	for (int round = 0; round < 3; round++) {
		for (int i = 0; i < 40; i++) {
			snprintf(path, sizeof(path), "/i%02d", i);
			if (!exists(path)) {
				put(path, NULL, 100 + (uint32_t)i);
				if (!exists(path))
					(*refused)++;
			}
		}
		for (int i = round; i < 40; i += 3) {
			snprintf(path, sizeof(path), "/i%02d", i);
			sieffs_unlink(&vol, path);
		}
	}
	quiet = 0;
	cfg.id_limit = check_limit;
	*w = firmware_takes(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

static int t_ids(void) {
	int refused;
	const char *w;
	group = "ids";
	OK(ids_run(64, 64, &refused, &w));
	checks++;
	if (w) {
		failures++;
		printf("FAIL ids: %s\n", w);
	}
	/* 64 ids are 26 pairs past the firmware's own; 40 files do not fit. */
	checks++;
	if (!refused) {
		failures++;
		printf("FAIL ids: no file refused for want of ids\n");
	}
	OK(ids_run(0, 64, &refused, &w));
	checks++;
	if (!w || fw.fatal != 0x5) {
		failures++;
		printf("FAIL ids: without the limit the model saw no id past it (%s)\n", w ? w : "boots");
	}
	return 0;
}

/*
 * A file cut short keeps the bytes before the cut, and the record of its last piece is cut to
 * where the file ends, as the firmware's shrink leaves it: the firmware grows a file only from a
 * last record shorter than the size it grows to.
 */
static int t_shrink(void) {
	sieffs_config_t cfg;
	static nor_sim_t sim;
	static char want[5000], got[5000];
	sieffs_file_t f;
	rec_loc_t loc;
	uint8_t h[12];
	uint32_t id;
	group = "shrink";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	put("/s", NULL, 5000);
	fill(want, "/s", 5000);
	id = id_of("/s");
	OK(sieffs_open(&vol, "/s", SIEFFS_O_RDWR, piece, &f));
	OK(sieffs_truncate(&f, 2500));
	OK(sieffs_close(&f));
	OK(st_locate(&vol, id, &loc));
	OK(st_read_record(&vol, &loc, 0, h, 12));
	OK(st_locate(&vol, get32le(h + 8) + 1, &loc));
	EQ(loc.size, 2500 - CHUNK);
	OK(sieffs_open(&vol, "/s", SIEFFS_O_RDONLY, NULL, &f));
	EQ(sieffs_read(&f, got, sizeof(got)), 2500);
	EQ(memcmp(got, want, 2500), 0);
	OK(sieffs_close(&f));
	OK(sieffs_open(&vol, "/s", SIEFFS_O_RDWR, piece, &f));
	OK(sieffs_truncate(&f, 1000));
	OK(sieffs_close(&f));
	OK(st_locate(&vol, id + 1, &loc));
	EQ(loc.size, 1000);
	EQ(verify_prefix("/s", want, 1000), 1);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

/* The place and hash word of a child's entry in a directory, by its id: 0 when there is none. */
static int entry_of(const char *dirpath, uint32_t child, uint32_t *data_id, uint32_t *slot, uint32_t *word) {
	sieffs_hdr_t dir;
	dir_it_t it;
	uint32_t d, s, id = ROOT_ID;
	path_t p;
	if (dirpath) {
		if (resolve(&vol, dirpath, &p) || lookup(&vol, &p, &dir, NULL, NULL, NULL))
			return 0;
		id = dir.id;
	}
	if (obj_hdr_read(&vol, id, &dir) || dir_start(&vol, &dir, &it))
		return 0;
	while (dir_next(&it, &d, &s)) {
		if (get32le(it.rec + s * ENTRY_SIZE) == child) {
			*data_id = d;
			*slot = s;
			*word = get32le(it.rec + s * ENTRY_SIZE + 4);
			return 1;
		}
	}
	return 0;
}

static int has_record(uint32_t id) {
	rec_loc_t loc;
	return st_locate(&vol, id, &loc) == SIEFFS_OK;
}

/*
 * What a cut of power leaves in an operation of more records than one, planted, and mended by the
 * next mount (obj_check): an entry whose clear stopped after its hash, a file renamed whose new
 * entry was not written, a file whose entry was cleared and whose records were not deleted, a
 * directory record with no header. While the firmware's journal has an operation in progress
 * (J1) the mount leaves all of it to the firmware's boot.
 */
static int t_check(void) {
	sieffs_config_t cfg;
	static nor_sim_t sim;
	sieffs_hdr_t h;
	rec_loc_t loc;
	uint32_t a, b, c, d, slot, word, orphan;
	static const uint8_t zero2[2] = {0, 0}, busy[2] = {0x33, 0x33};
	group = "check";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	for (int journal = 0; journal < 2; journal++) {
		OK(format_sim(&sim, &cfg, RULES));
		OK(sieffs_mkdir(&vol, "/d"));
		put("/d/a", NULL, 3000);
		put("/d/b", NULL, 300);
		put("/c", NULL, 5000);
		put("/keep", NULL, 100);
		a = id_of("/d/a");
		b = id_of("/d/b");
		c = id_of("/c");
		/* /d/a: the hash half of its entry cleared, not its id. */
		EQ(entry_of("/d", a, &d, &slot, &word), 1);
		OK(st_locate(&vol, d, &loc));
		OK(st_patch_record(&vol, &loc, slot * ENTRY_SIZE + 4, zero2, 2));
		/* /d/b: its header renamed to b2, its entry left with the old name's hash. */
		OK(obj_hdr_read(&vol, b, &h));
		h.name.units[1] = '2';
		h.name.units[0] = 'b';
		h.name.len = 2;
		OK(obj_hdr_write(&vol, &h));
		/* /c: its entry cleared, its records left. */
		EQ(entry_of(NULL, c, &d, &slot, &word), 1);
		OK(entry_write(&vol, d, slot, 0, NULL));
		/* A directory's record of entries with no header: a mkdir that stopped. */
		orphan = obj_new_id(&vol);
		memset(scratch, 0xFF, DIR_RECORD);
		OK(st_write_record(&vol, orphan + 1, scratch, DIR_RECORD));
		if (journal) {
			OK(st_locate(&vol, 1, &loc));
			OK(st_patch_record(&vol, &loc, 0, busy, 2));
		}
		sieffs_unmount(&vol);
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		if (journal) {
			EQ(vol.mended, 0);
			EQ(has_record(c), 1);
			EQ(has_record(c + 1), 1);
			EQ(has_record(orphan + 1), 1);
			EQ(entry_of("/d", a, &d, &slot, &word), 1);
			EQ(word, 0xFFFF0000u);
		} else {
			/* a: its entry and 4 records (2 pieces); b: an entry added, one cleared; c: 6 records
			 * (3 pieces); the directory record. */
			EQ(vol.mended, 1 + 4 + 2 + 6 + 1);
			/* a: the clear finished and the records gone; b: listed and found under b2. */
			EQ(exists("/d/a"), 0);
			EQ(has_record(a), 0);
			EQ(has_record(a + 1), 0);
			EQ(exists("/d/b2"), 1);
			EQ(exists("/d/b"), 0);
			EQ(entry_of("/d", b, &d, &slot, &word), 1);
			EQ(word, 0xFFFF0000u | nm_hash(h.name.units, h.name.len));
			EQ(has_record(c), 0);
			EQ(has_record(c + 1), 0);
			EQ(has_record(orphan + 1), 0);
			EQ(verify("/keep", 100), 1);
			sieffs_unmount(&vol);
			OK(sieffs_mount(&vol, &sim.flash, &cfg));
			EQ(vol.mended, 0);
		}
		FIRMWARE_TAKES(&sim, &cfg, 1);
		sieffs_unmount(&vol);
	}
	/* An entry leading to a record the driver does not read as a header: the check deletes
	 * nothing, as what that record leads to cannot be told. */
	OK(format_sim(&sim, &cfg, RULES));
	put("/odd", NULL, 10);
	a = id_of("/odd");
	OK(obj_hdr_read(&vol, a, &h));
	memset(scratch, 0, 40);
	memcpy(scratch, &a, 4);
	OK(st_write_record(&vol, a, scratch, 40));
	orphan = obj_new_id(&vol);
	OK(st_write_record(&vol, orphan + 1, "lost", 4));
	sieffs_unmount(&vol);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.mended, 0);
	EQ(has_record(orphan + 1), 1);
	sieffs_unmount(&vol);
	sim_free(&sim);
	return 0;
}

/*
 * A file read or written from its start to its end walks its chain once: what reaching a piece costs
 * does not grow with the file. When every write walked the chain from the first piece, a reserve
 * file of 5 MB grown by truncate took minutes on the EL71. The place found stays right through a
 * piece rewritten before it, a write after that, and a read of the piece then written.
 */
#define WALK_PIECES 300u
#define WALK_READS_PER_PIECE 64

static int walk_reads_ok(const char *what, long reads) {
	checks++;
	if (reads > WALK_READS_PER_PIECE * (long)WALK_PIECES) {
		failures++;
		printf("FAIL walk: %s of %u pieces takes %ld reads\n", what, WALK_PIECES, reads);
		return 0;
	}
	return 1;
}

static int t_walk(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_file_t f;
	static uint8_t want[WALK_PIECES * CHUNK], got[WALK_PIECES * CHUNK];
	long before;
	group = "walk";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	OK(sieffs_open(&vol, "/grow", SIEFFS_O_RDWR | SIEFFS_O_CREAT, piece, &f));

	before = sim.reads;
	OK(sieffs_truncate(&f, sizeof(want)));
	if (!walk_reads_ok("a truncate that grows a file", sim.reads - before))
		return -1;
	EQ(sieffs_seek(&f, 0, SIEFFS_SEEK_SET), 0);
	before = sim.reads;
	EQ(sieffs_read(&f, got, sizeof(got)), (int)sizeof(got));
	if (!walk_reads_ok("a read", sim.reads - before))
		return -1;
	memset(want, 0, sizeof(want));
	EQ(memcmp(got, want, sizeof(want)), 0);

	fill((char *)want, "/grow", sizeof(want));
	EQ(sieffs_seek(&f, 0, SIEFFS_SEEK_SET), 0);
	before = sim.reads;
	for (uint32_t o = 0; o < sizeof(want); o += CHUNK)
		EQ(sieffs_write(&f, want + o, CHUNK), (int)CHUNK);
	if (!walk_reads_ok("a write in calls of a piece", sim.reads - before))
		return -1;
	/* A piece before the place found is rewritten, then the last piece: the walk goes through the
	 * new part. */
	memset(want + 100 * CHUNK, 0x5A, CHUNK);
	EQ(sieffs_seek(&f, 100 * CHUNK, SIEFFS_SEEK_SET), (int)(100 * CHUNK));
	EQ(sieffs_write(&f, want + 100 * CHUNK, CHUNK), (int)CHUNK);
	memset(want + (WALK_PIECES - 1) * CHUNK + 7, 0xA5, 100);
	EQ(sieffs_seek(&f, (WALK_PIECES - 1) * CHUNK + 7, SIEFFS_SEEK_SET), (int)((WALK_PIECES - 1) * CHUNK + 7));
	EQ(sieffs_write(&f, want + (WALK_PIECES - 1) * CHUNK + 7, 100), 100);
	/* A piece read, then written, then read with the one after it. */
	EQ(sieffs_seek(&f, 150 * CHUNK, SIEFFS_SEEK_SET), (int)(150 * CHUNK));
	EQ(sieffs_read(&f, got, CHUNK), (int)CHUNK);
	memset(want + 150 * CHUNK + 10, 0x3C, 20);
	EQ(sieffs_seek(&f, 150 * CHUNK + 10, SIEFFS_SEEK_SET), (int)(150 * CHUNK + 10));
	EQ(sieffs_write(&f, want + 150 * CHUNK + 10, 20), 20);
	EQ(sieffs_seek(&f, 150 * CHUNK, SIEFFS_SEEK_SET), (int)(150 * CHUNK));
	EQ(sieffs_read(&f, got, 2 * CHUNK), (int)(2 * CHUNK));
	EQ(memcmp(got, want + 150 * CHUNK, 2 * CHUNK), 0);
	OK(sieffs_close(&f));

	OK(sieffs_open(&vol, "/grow", SIEFFS_O_RDONLY, NULL, &f));
	EQ(sieffs_read(&f, got, sizeof(got)), (int)sizeof(got));
	/* Revisit the cached prefix in reverse. Each seek should need only
	 * the data record's location and one byte of payload. */
	before = sim.reads;
	for (int i = 64; i > 0; i--) {
		uint8_t byte;
		EQ(sieffs_seek(&f, i * CHUNK, SIEFFS_SEEK_SET), i * CHUNK);
		EQ(sieffs_read(&f, &byte, 1), 1);
		EQ(byte, want[i * CHUNK]);
	}
	EQ(sim.reads - before <= 2 * 64, 1);
	OK(sieffs_close(&f));
	EQ(memcmp(got, want, sizeof(want)), 0);

	/* Reopen at the last cached link with a fresh handle. The following
	 * piece must follow that link even if the walk hint also names it. */
	OK(sieffs_unmount(&vol));
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	for (int i = 0; i < 2; i++) {
		memset(&f, 0, sizeof(f));
		OK(sieffs_open(&vol, "/grow", SIEFFS_O_RDONLY, NULL, &f));
		EQ(sieffs_seek(&f, CHUNK, SIEFFS_SEEK_SET), CHUNK);
		EQ(sieffs_read(&f, got, CHUNK), CHUNK);
		if (i) {
			EQ(sieffs_read(&f, got, CHUNK), CHUNK);
			EQ(memcmp(got, want + 2 * CHUNK, CHUNK), 0);
		}
		OK(sieffs_close(&f));
	}
	/* At 1 KiB per piece this same payload spans 600 pieces. Warm the
	 * sparse checkpoints, then seek far apart near both ends. */
	sim_free(&sim);
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, 1024);
	OK(format_sim(&sim, &cfg, RULES));
	put("/large", want, sizeof(want));
	OK(sieffs_open(&vol, "/large", SIEFFS_O_RDONLY, NULL, &f));
	EQ(sieffs_read(&f, got, sizeof(got)), (int)sizeof(got));
	EQ(memcmp(got, want, sizeof(want)), 0);
	before = sim.reads;
	for (uint32_t i = 0; i < 100; i++) {
		uint32_t off = ((i * 317) % 600) * 1024 + 7;
		EQ(sieffs_seek(&f, off, SIEFFS_SEEK_SET), (int)off);
		EQ(sieffs_read(&f, got, 32), 32);
		EQ(memcmp(got, want + off, 32), 0);
	}
	EQ(sim.reads - before <= 600, 1);
	OK(sieffs_close(&f));
	sim_free(&sim);
	return 0;
}


/*
 * What the driver's operations cost, at the size of the phones' volumes: flash reads, and the work
 * that reads no flash (blocks looked at to place and reclaim records, index slots probed;
 * SIEFFS_COUNT_WORK). Each cost is bounded per operation, so that one growing with the volume's
 * blocks, its records, a directory's entries or a file's pieces faster than it must fails here,
 * where a few blocks and files would not show it: the room rule checked on every block for every
 * block (W6) cost the S75's 222 blocks 100,000 visits a record. SIEFFS_PERF_PRINT=1 prints them.
 */
#define PERF_SLOTS 65536u
#define PERF_MISS_READS 1000
#define PERF_MOUNT_READS (layout_under_test == SIEFFS_LAYOUT_ELKA ? 370 : 320)
#define PERF_CREATE_READS 3000
static uint32_t perf_keys[PERF_SLOTS], perf_vals[PERF_SLOTS];
static sieffs_block_t perf_blocks[256];

typedef struct { long reads, work, ops; } cost_t;
static nor_sim_t perf_sim;

static void cost_start(cost_t *c) {
	c->reads = perf_sim.reads;
	c->work = (long)sieffs_work;
	c->ops = 0;
}

/* Whether the cost per operation since cost_start() is within the bounds. */
static int cost_ok(const char *what, const cost_t *c, long reads_max, unsigned long work_max_) {
	long work_max = (long)work_max_;
	long reads = (perf_sim.reads - c->reads) / (c->ops ? c->ops : 1);
	long work = ((long)sieffs_work - c->work) / (c->ops ? c->ops : 1);
	checks++;
	if (getenv("SIEFFS_PERF_PRINT"))
		printf("  perf %s: %ld ops, %ld reads and %ld work an op (at most %ld, %ld)\n", what, c->ops, reads,
		       work, reads_max, work_max);
	if (reads > reads_max || work > work_max) {
		failures++;
		printf("FAIL perf: %s: %ld reads and %ld work an op, at most %ld and %ld\n", what, reads, work, reads_max,
		       work_max);
		return 0;
	}
	return 1;
}

static int perf_put(const char *path, uint32_t size, uint32_t seed) {
	static uint8_t data[24 * 1024];
	sieffs_file_t f;
	int r;
	for (uint32_t i = 0; i < size; i++)
		data[i] = (uint8_t)(seed * 131u + i * 7u);
	r = sieffs_open(&vol, path, SIEFFS_O_WRONLY | SIEFFS_O_CREAT | SIEFFS_O_TRUNC, piece, &f);
	if (r)
		return r;
	r = sieffs_write(&f, data, size);
	if (r >= 0)
		r = sieffs_close(&f);
	else
		sieffs_close(&f);
	return r < 0 ? r : 0;
}

static int t_perf(void) {
	sieffs_config_t cfg;
	cost_t c;
	char path[64];
	uint32_t total, freeb, seed = 1, nfiles = 0;
	int elka = layout_under_test == SIEFFS_LAYOUT_ELKA;
	uint32_t bs = elka ? 0x40000u : 0x20000u, nb = elka ? 71u : 222u;
	group = "perf";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	cfg.index.keys = perf_keys;
	cfg.index.vals = perf_vals;
	cfg.index.n = PERF_SLOTS;
	cfg.blocks = perf_blocks;
	sim_init(&perf_sim, bs, nb, 0);
	OK(sieffs_mount(&vol, &perf_sim.flash, &cfg));
	OK(sieffs_format(&vol));

	/* Files into an empty volume: 30 directories of 50, a few hundred bytes to a few pieces. */
	cost_start(&c);
	for (uint32_t d = 0; d < 30; d++) {
		snprintf(path, sizeof path, "/d%u", d);
		OK(sieffs_mkdir(&vol, path));
		c.ops++;
		for (uint32_t i = 0; i < 50; i++, c.ops++, nfiles++) {
			snprintf(path, sizeof path, "/d%u/f%u", d, i);
			OK(perf_put(path, 300 + (i * 997u) % 6000u, seed++));
		}
	}
	cost_ok("a file written to an empty volume", &c, 300, 2 * nb);

	/* Filled to a tenth free with files of 20 KiB, then rewritten, deleted and written anew. */
	cost_start(&c);
	for (uint32_t i = 0;; i++, c.ops++) {
		sieffs_statvfs(&vol, &total, &freeb);
		if (freeb < total / 10)
			break;
		snprintf(path, sizeof path, "/d%u/big%u", i % 30, i);
		OK(perf_put(path, 20000, seed++));
	}
	cost_ok("a file of 20 KiB written to fill the volume", &c, 500, 12 * nb);
	cost_start(&c);
	for (uint32_t i = 0; i < 600; i++, c.ops++) {
		uint32_t d = (i * 7u) % 30, k = (i * 13u) % 50;
		snprintf(path, sizeof path, "/d%u/f%u", d, k);
		if (i % 3 == 2)
			sieffs_unlink(&vol, path);
		else
			OK(perf_put(path, 300 + (i * 991u) % 6000u, seed++));
	}
	cost_ok("a file rewritten or deleted in a full volume", &c, 300, 2 * nb);

	/* The mount of what is there now, per record. */
	sieffs_unmount(&vol);
	cost_start(&c);
	OK(sieffs_mount(&vol, &perf_sim.flash, &cfg));
	c.ops = vol.nrecords / 100;
	cost_ok("the mount, 100 records", &c, PERF_MOUNT_READS, 800);

	/* A directory of 600 entries: a file found and written there. */
	OK(sieffs_mkdir(&vol, "/many"));
	for (uint32_t i = 0; i < 600; i++) {
		snprintf(path, sizeof path, "/many/n%u", i);
		OK(perf_put(path, 10, seed++));
	}
	cost_start(&c);
	for (uint32_t i = 0; i < 100; i++, c.ops++) {
		sieffs_stat_t st;
		snprintf(path, sizeof path, "/many/n%u", (i * 37u) % 600);
		OK(sieffs_stat(&vol, path, &st));
	}
	cost_ok("a file found in a directory of 600", &c, 600, 100);
	/* A name that is not there, and a new file there: the entries are read, not every header. */
	cost_start(&c);
	for (uint32_t i = 0; i < 100; i++, c.ops++) {
		sieffs_stat_t st;
		snprintf(path, sizeof path, "/many/none%u", i);
		EQ(sieffs_stat(&vol, path, &st), SIEFFS_ERR_NOENT);
	}
	cost_ok("a name not in a directory of 600", &c, PERF_MISS_READS, 100);
	cost_start(&c);
	for (uint32_t i = 0; i < 100; i++, c.ops++) {
		snprintf(path, sizeof path, "/many/new%u", i);
		OK(perf_put(path, 10, seed++));
	}
	cost_ok("a file created in a directory of 600", &c, PERF_CREATE_READS, 7 * nb);
	/* Listed: an entry, its header. */
	{
		sieffs_dir_t d;
		sieffs_dirent_t e;
		cost_start(&c);
		OK(sieffs_opendir(&vol, "/many", &d));
		while (sieffs_readdir(&d, &e) > 0)
			c.ops++;
		OK(sieffs_closedir(&d));
		EQ(c.ops, 700);
		cost_ok("an entry listed", &c, elka ? 5 : 3, 3);
	}
	/* A reclaim: its blocks and moves, not every id. */
	for (uint32_t i = 0; i < 300; i++) {
		snprintf(path, sizeof path, "/many/n%u", i);
		OK(sieffs_unlink(&vol, path));
	}
	cost_start(&c);
	c.ops = sieffs_gc(&vol, 0);
	checks++;
	if (c.ops <= 0) {
		failures++;
		printf("FAIL perf: no reclaim\n");
	}
	cost_ok("a reclaim", &c, 6000, 50000);
	sieffs_unmount(&vol);
	sim_free(&perf_sim);
	return 0;
}

/* ---------------------------------------------------------------- the code review's findings */

/* A flash that refuses one operation: a program (the nth from arming) or the reads that touch a
 * range of the flash. Nothing is changed by what it refuses. */
static int (*real_program)(sieffs_flash_t *, uint32_t, const void *, uint32_t);
static int (*real_read)(sieffs_flash_t *, uint32_t, void *, uint32_t);
static long fail_program_block = -1;
static int fail_range_once;
static long fail_program_at = -1, programs_seen, fail_program_from = -1;
static uint32_t fail_read_lo, fail_read_hi;
static long fail_read_nth = -1, reads_seen;   /* the read refused, counted from reads_seen 0 */

static int refusing_program(sieffs_flash_t *f, uint32_t off, const void *buf, uint32_t len) {
	long at = programs_seen++;
	if ((long)(off / f->block_size) == fail_program_block || at == fail_program_at || (fail_program_from >= 0 && at >= fail_program_from))
		return SIEFFS_ERR_IO;
	return real_program(f, off, buf, len);
}

static int refusing_read(sieffs_flash_t *f, uint32_t off, void *buf, uint32_t len) {
	long at = reads_seen++;
	if ((off < fail_read_hi && off + len > fail_read_lo) || at == fail_read_nth) {
		if (fail_range_once)
			fail_read_lo = fail_read_hi = fail_range_once = 0;
		return SIEFFS_ERR_IO;
	}
	return real_read(f, off, buf, len);
}

/* A worn block: every erase of it is refused. */
static int (*real_erase)(sieffs_flash_t *, uint32_t);
static long fail_erase_block = -1;

static int refusing_erase(sieffs_flash_t *f, uint32_t i) {
	if ((long)i == fail_erase_block)
		return SIEFFS_ERR_IO;
	return real_erase(f, i);
}

static void refusing(nor_sim_t *sim) {
	if (sim->flash.program != refusing_program) {
		real_program = sim->flash.program;
		real_read = sim->flash.read;
		real_erase = sim->flash.erase;
	}
	sim->flash.program = refusing_program;
	sim->flash.read = refusing_read;
	sim->flash.erase = refusing_erase;
	fail_program_at = -1;
	fail_program_from = -1;
	fail_read_lo = fail_read_hi = 0;
	fail_read_nth = -1;
	fail_erase_block = fail_program_block = -1;
	fail_range_once = 0;
}

/* The flash range of a record's bytes, its entry's 16 bytes not included. */
static void record_range(uint32_t id, uint32_t *lo, uint32_t *hi) {
	rec_loc_t loc;
	uint32_t base;
	*lo = *hi = 0;
	if (st_locate(&vol, id, &loc))
		return;
	base = loc.block * vol.flash->block_size;
	if (layout_under_test == SIEFFS_LAYOUT_ELKA && loc.size <= 512) {
		*lo = base + loc.fit - (st_fit_size(&vol, loc.size) - 32);
		*hi = base + loc.fit;
	} else {
		*lo = base + loc.data;
		*hi = base + loc.data + loc.size;
	}
}

/* The header id of a file or a directory. */
static uint32_t obj_id_of(const char *path) {
	path_t p;
	sieffs_hdr_t h;
	if (resolve(&vol, path, &p) || lookup(&vol, &p, &h, NULL, NULL, NULL))
		return ID_NONE;
	return h.id;
}

/* Whether every block's count of valid records is what its FIT holds. */
static int valid_counts_ok(void) {
	uint32_t sum = 0;
	for (uint32_t bi = 0; bi < vol.flash->nblocks; bi++)
		sum += vol.blocks[bi].valid;
	return sum == vol.nrecords;
}

/* H1, N1, N2: a truncation and a read through a handle whose writes are not on the flash yet. */
static int t_trunc(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_file_t f;
	static char want[8192], got[8192];
	group = "trunc";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	fill(want, "/t", sizeof(want));
	/* A piece waiting (H1). */
	OK(sieffs_open(&vol, "/t", SIEFFS_O_RDWR | SIEFFS_O_CREAT, piece, &f));
	OK(wr(&f, want, 3000));
	OK(sieffs_truncate(&f, 2500));
	OK(sieffs_close(&f));
	EQ(verify_prefix("/t", want, 2500), 1);
	/* Whole pieces written, the header not (H1). */
	OK(sieffs_open(&vol, "/u", SIEFFS_O_RDWR | SIEFFS_O_CREAT, piece, &f));
	OK(wr(&f, want, 2 * CHUNK));
	/* And read through the handle before its flush (N2). */
	EQ(sieffs_seek(&f, 0, SIEFFS_SEEK_SET), 0);
	EQ(sieffs_read(&f, got, 2 * CHUNK), (int)(2 * CHUNK));
	checks++;
	if (memcmp(got, want, 2 * CHUNK)) {
		failures++;
		printf("FAIL trunc: a read before the flush\n");
	}
	OK(sieffs_truncate(&f, 2500));
	OK(sieffs_close(&f));
	fill(want, "/u", sizeof(want));
	fill(got, "/t", sizeof(got));
	memcpy(want, got, 2500);
	EQ(verify_prefix("/u", want, 2500), 1);
	/* Opened with O_TRUNC, written, and cut. */
	fill(want, "/t", sizeof(want));
	OK(sieffs_open(&vol, "/t", SIEFFS_O_RDWR | SIEFFS_O_TRUNC, piece, &f));
	OK(wr(&f, want, 5000));
	OK(sieffs_truncate(&f, 4500));
	OK(sieffs_close(&f));
	EQ(verify_prefix("/t", want, 4500), 1);
	/* Cut to one piece, then grown again (N1). */
	OK(sieffs_open(&vol, "/t", SIEFFS_O_RDWR, piece, &f));
	OK(sieffs_truncate(&f, 100));
	OK(sieffs_truncate(&f, 3000));
	OK(sieffs_close(&f));
	memset(want + 100, 0, 2900);
	EQ(verify_prefix("/t", want, 3000), 1);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.mended, 0);
	EQ(verify_prefix("/t", want, 3000), 1);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

/* H2: a volume whose index fills up refuses the record and still mounts. */
static int t_ixfull(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	static uint32_t k[128], v[128];
	char path[32];
	int made = 0, r = SIEFFS_OK;
	group = "ixfull";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	cfg.index.keys = k;
	cfg.index.vals = v;
	cfg.index.n = 128;
	OK(format_sim(&sim, &cfg, RULES));
	quiet = 1;
	for (int i = 0; i < 200 && !r; i++) {
		sieffs_file_t f;
		snprintf(path, sizeof(path), "/i%03d", i);
		r = sieffs_open(&vol, path, SIEFFS_O_WRONLY | SIEFFS_O_CREAT, piece, &f);
		if (!r) {
			r = wr(&f, "x", 1);
			if (!r)
				r = sieffs_close(&f);
			else
				sieffs_close(&f);
		}
		if (!r)
			made++;
	}
	quiet = 0;
	EQ(r, SIEFFS_ERR_NOSPC);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.readonly, 0);
	EQ(count("/"), made);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

/* H3: a mount that cannot read a directory, or a file's chain, deletes nothing. */
static int t_checkio(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	char path[32];
	uint32_t lo, hi;
	group = "checkio";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	OK(sieffs_mkdir(&vol, "/d"));
	for (int i = 0; i < 5; i++) {
		snprintf(path, sizeof(path), "/d/f%d", i);
		put(path, NULL, 100 + i);
	}
	put("/big", NULL, 3 * CHUNK + 7);
	refusing(&sim);
	/* The directory's record of entries. */
	record_range(obj_id_of("/d") + 1, &lo, &hi);
	fail_read_lo = lo;
	fail_read_hi = hi;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.mended, 0);
	fail_read_lo = fail_read_hi = 0;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	for (int i = 0; i < 5; i++) {
		snprintf(path, sizeof(path), "/d/f%d", i);
		EQ(verify(path, 100 + i), 1);
	}
	/* A part of a file's chain. */
	{
		sieffs_hdr_t h;
		OK(obj_hdr_read(&vol, id_of("/big"), &h));
		record_range(h.next, &lo, &hi);
	}
	fail_read_lo = lo;
	fail_read_hi = hi;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	fail_read_lo = fail_read_hi = 0;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(verify("/big", 3 * CHUNK + 7), 1);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim.flash.program = real_program;
	sim.flash.read = real_read;
	sim_free(&sim);
	return 0;
}

/* M1, L6: names folded as the firmware folds them. */
static int t_fold(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_name_t a, b;
	group = "fold";
	/* Compare every code unit with the firmware table, including
	 * gaps between runs. Check the hash reduction against division. */
	uint32_t run = 0;
	for (uint32_t c = 0; c <= 0xffff; c++) {
		while (run < sieffs_case_folding_n && c > (uint16_t)sieffs_case_folding[run][1])
			run++;
		uint16_t folded = (uint16_t)c;
		if (run < sieffs_case_folding_n) {
			const int16_t *row = sieffs_case_folding[run];
			if (c >= (uint16_t)row[0] && (c - (uint16_t)row[0]) % row[2] == 0)
				folded = (uint16_t)(c + row[3]);
		}
		EQ(nm_fold((uint16_t)c), folded);
	}
	for (uint32_t i = 0; i < sieffs_case_folding_n; i++) {
		int step = sieffs_case_folding[i][2];
		EQ(step == 1 || step == 2, 1);
	}
	uint32_t sum = 0, prev = 0;
	for (uint32_t i = 0; i < SIEFFS_NAME_MAX; i++) {
		a.units[i] = (uint16_t)(i * 65497u);
		uint32_t c = nm_fold(a.units[i]);
		sum += sieffs_hash_table[c & 63] ^ (c << (prev & 7));
		prev = c;
		uint32_t hash = sum % 64567;
		EQ(nm_hash(a.units, i + 1), hash ? hash : 1);
	}
	EQ(nm_fold(0xFF21), 0xFF41);
	EQ(nm_fold(0xFF3A), 0xFF5A);
	OK(nm_from_utf8("\xEF\xBC\xA1", &a));   /* U+FF21 */
	OK(nm_from_utf8("\xEF\xBD\x81", &b));   /* U+FF41 */
	EQ(nm_hash(a.units, a.len), nm_hash(b.units, b.len));
	EQ(nm_from_utf8("\xF5\x80\x80\x80", &a), SIEFFS_ERR_INVAL);
	EQ(nm_from_utf8("\xF4\x90\x80\x80", &a), SIEFFS_ERR_INVAL);   /* U+110000 */
	OK(nm_from_utf8("\xF4\x8F\xBF\xBF", &a));                     /* U+10FFFF */
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	put("/\xEF\xBC\xA1\xEF\xBC\xA2", "x", 1);
	EQ(sieffs_mkdir(&vol, "/\xEF\xBD\x81\xEF\xBD\x82"), SIEFFS_ERR_EXIST);
	EQ(exists("/\xEF\xBD\x81\xEF\xBC\xA2"), 1);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.mended, 0);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

/* Moves a record of the S75's layout to an odd offset, as the stock firmware packs them. */
static int move_odd(nor_sim_t *sim, uint32_t id) {
	rec_loc_t loc;
	sieffs_block_t *b;
	uint32_t base, fit, data;
	uint8_t e[16];
	if (st_locate(&vol, id, &loc))
		return -1;
	b = &vol.blocks[loc.block];
	base = loc.block * sim->block_size;
	fit = b->fit_next - 16;
	data = b->data_end | 1;
	memcpy(sim->data + base + data, sim->data + base + loc.data, loc.size);
	e[0] = 0xC0, e[1] = e[2] = e[3] = 0xFF;
	memcpy(e + 4, &id, 4);
	memcpy(e + 8, &loc.size, 4);
	memcpy(e + 12, &data, 4);
	memcpy(sim->data + base + fit, e, 16);
	sim->data[base + loc.fit] = 0x00;
	return 0;
}

/* M2: records the S75's firmware left at odd offsets are patched, and followed, with words. */
static int t_odd(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	group = "odd";
	if (layout_under_test != SIEFFS_LAYOUT_SGOLD2)
		return 0;
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, SIM_STRICT));
	OK(sieffs_mkdir(&vol, "/d"));
	put("/d/a", NULL, 10);
	OK(move_odd(&sim, obj_id_of("/d") + 1));
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.mended, 0);
	put("/d/b", NULL, 30);
	put("/d/c", NULL, 3000);
	EQ(sim.failed, 0);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(verify("/d/a", 10), 1);
	EQ(verify("/d/b", 30), 1);
	EQ(verify("/d/c", 3000), 1);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

/* M3: a program the flash refuses, at every program of a run of rewrites and a reclaim: the
 * volume goes on, or is read only until a mount, and its files are what they were or what they
 * became. */
static int t_pfail(void) {
	sieffs_config_t cfg;
	static nor_sim_t sim, base;
	static sieffs_block_t small[8];
	char path[32];
	long total;
	int bad = 0;
	group = "pfail";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	cfg.blocks = small;
	sim_init(&sim, 0x8000, 8, RULES);
	sim.silent = 1;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	OK(sieffs_format(&vol));
	for (int i = 0; i < 30; i++) {
		snprintf(path, sizeof(path), "/p%02d", i);
		put(path, NULL, 700);
	}
	sim_init(&base, 0x8000, 8, RULES);
	sim_copy(&base, &sim);
	refusing(&sim);
	programs_seen = 0;
	quiet = 1;
	for (int i = 0; i < 30; i += 3) {
		snprintf(path, sizeof(path), "/p%02d", i);
		put(path, NULL, 900);
	}
	sieffs_gc(&vol, 0);
	quiet = 0;
	total = programs_seen;
	for (long n = 0; n < total; n++) {
		const char *w = NULL;
		sim_copy(&sim, &base);
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		programs_seen = 0;
		fail_program_at = n;
		quiet = 1;
		for (int i = 0; i < 30; i += 3) {
			snprintf(path, sizeof(path), "/p%02d", i);
			put(path, NULL, 900);
		}
		sieffs_gc(&vol, 0);
		/* After it, the volume takes writes again, or none until it is mounted. */
		if (!vol.readonly) {
			int before = failures;
			put("/after", NULL, 2500);
			if (sieffs_gc(&vol, 0) < 0 || failures != before) {
				failures = before;
				w = "no write after a refused program";
			}
			if (!w && !valid_counts_ok())
				w = "the blocks' counts";
		}
		quiet = 0;
		fail_program_at = -1;
		if (!w && sieffs_mount(&vol, &sim.flash, &cfg))
			w = "the mount";
		if (!w && sieffs_gc(&vol, 0) < 0)
			w = "a reclaim after the mount";
		if (!w)
			w = firmware_takes(&sim, &cfg, 0);
		if (!w && sieffs_mount(&vol, &sim.flash, &cfg))
			w = "the second mount";
		if (!w)
			w = firmware_takes(&sim, &cfg, 1);
		for (int i = 0; !w && i < 30; i++) {
			sieffs_stat_t st;
			snprintf(path, sizeof(path), "/p%02d", i);
			int sr = sieffs_stat(&vol, path, &st);
			if (sr || (st.size != 700 && st.size != 900 && st.size != 0)) {
				static char why[64];
				snprintf(why, sizeof(why), "%s lost (%d, size %u)", path, sr, sr ? 0 : st.size);
				w = why;
			} else if (st.size && !verify(path, st.size)) {
				w = "a file's bytes";
			}
		}
		if (w) {
			bad++;
			if (bad < 6)
				printf("FAIL pfail: program %ld of %ld refused: %s\n", n, total, w);
		}
	}
	EQ(bad, 0);
	sim.flash.program = real_program;
	sim.flash.read = real_read;
	sim_free(&base);
	sim_free(&sim);
	return 0;
}

/* M4, M5: writes past a file's end, and bytes past its size that a cut left. */
static int t_gap(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_file_t f;
	static char want[16384], got[16384], back[16384];
	rec_loc_t loc;
	group = "gap";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	fill(got, "/g", sizeof(got));
	memset(want, 0, sizeof(want));
	OK(sieffs_open(&vol, "/g", SIEFFS_O_RDWR | SIEFFS_O_CREAT, piece, &f));
	OK(wr(&f, got, 10));
	EQ(sieffs_seek(&f, 3 * CHUNK + 5, SIEFFS_SEEK_SET), (int)(3 * CHUNK + 5));
	OK(wr(&f, got + 100, 3000));
	OK(sieffs_close(&f));
	memcpy(want, got, 10);
	memcpy(want + 3 * CHUNK + 5, got + 100, 3000);
	OK(sieffs_open(&vol, "/g", SIEFFS_O_RDONLY, NULL, &f));
	EQ(sieffs_read(&f, back, sizeof(back)), (int)(3 * CHUNK + 3005));
	OK(sieffs_close(&f));
	checks++;
	if (memcmp(back, want, 3 * CHUNK + 3005)) {
		failures++;
		printf("FAIL gap: the bytes of a write past the end\n");
	}
	EQ(st_index_get(&vol, ID_NONE, &loc), 0);
	/* What a cut left past the size: the file is written on, and the volume mounted without a
	 * close, as a cut leaves it. */
	fill(want, "/s", sizeof(want));
	OK(sieffs_open(&vol, "/s", SIEFFS_O_RDWR | SIEFFS_O_CREAT, piece, &f));
	OK(wr(&f, want, 5000));
	OK(sieffs_flush(&f));
	OK(wr(&f, "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB", 50));
	{
		static char more[3000];
		memset(more, 'B', sizeof(more));
		OK(wr(&f, more, sizeof(more)));
	}
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	/* SGOLD stores no length field. Every complete piece appended
	 * before the cut is visible, unlike SGOLD2's committed header size. */
	uint32_t survived = cfg.layout == SIEFFS_LAYOUT_SGOLD ? 8050 / cfg.chunk_size * cfg.chunk_size : 5000;
	memset(want + 5000, 'B', survived - 5000);
	EQ(verify_prefix("/s", want, survived), 1);
	OK(sieffs_open(&vol, "/s", SIEFFS_O_RDWR, piece, &f));
	if (survived > 5000)
		OK(sieffs_truncate(&f, 5000));
	OK(sieffs_truncate(&f, 7000));
	EQ(sieffs_seek(&f, 5100, SIEFFS_SEEK_SET), 5100);
	OK(wr(&f, "z", 1));
	OK(sieffs_close(&f));
	memset(want + 5000, 0, 2000);
	want[5100] = 'z';
	EQ(verify_prefix("/s", want, 7000), 1);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

/* M6: a directory's cleared entries are taken again, as the firmware takes them (D3). */
static int t_reuse(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_hdr_t h;
	char path[24];
	group = "reuse";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	OK(sieffs_mkdir(&vol, "/tmp"));
	put("/tmp/keep", NULL, 5);
	for (int i = 0; i < 2000; i++) {
		snprintf(path, sizeof(path), "/tmp/x%d", i);
		put(path, NULL, 20);
		OK(sieffs_unlink(&vol, path));
	}
	/* One record of entries, no part. */
	OK(obj_hdr_read(&vol, obj_id_of("/tmp"), &h));
	EQ(h.next, ID_NONE);
	EQ(count("/tmp"), 1);
	EQ(verify("/tmp/keep", 5), 1);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.mended, 0);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

/* Writes len bytes of the pattern at off through a handle of its own, the file's end when off is
 * past it; want follows. */
static int hint_write(const char *path, uint8_t *want, uint32_t *size, uint32_t off, uint32_t len, uint8_t tag) {
	sieffs_file_t f;
	OK(sieffs_open(&vol, path, SIEFFS_O_WRONLY | SIEFFS_O_CREAT, piece, &f));
	if (off > *size)
		off = *size;
	EQ(sieffs_seek(&f, (int32_t)off, SIEFFS_SEEK_SET), (int)off);
	for (uint32_t i = 0; i < len; i++)
		want[off + i] = (uint8_t)(tag + i * 7);
	EQ(sieffs_write(&f, want + off, len), (int)len);
	OK(sieffs_close(&f));
	if (off + len > *size)
		*size = off + len;
	return 0;
}

static int hint_same(const char *path, const uint8_t *want, uint32_t size) {
	static uint8_t got[64 * CHUNK];
	sieffs_file_t f;
	OK(sieffs_open(&vol, path, SIEFFS_O_RDONLY, NULL, &f));
	EQ(sieffs_read(&f, got, sizeof(got)), (int)size);
	OK(sieffs_close(&f));
	EQ(memcmp(got, want, size), 0);
	return 0;
}

/* A file opened again walks on from where an earlier handle's walk ended (vol->hints), and not
 * after its chain was cut, or its ids freed and given out again. */
static int t_hint(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_file_t f;
	static uint8_t want[64 * CHUNK];
	uint32_t size = 0, other = 0;
	long before;
	group = "hint";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	if (hint_write("/h", want, &size, 0, 40 * CHUNK + 5, 1) || hint_same("/h", want, size))
		return -1;
	/* An append after the file was read through: no walk of the chain. */
	OK(sieffs_open(&vol, "/h", SIEFFS_O_WRONLY, piece, &f));
	EQ(sieffs_seek(&f, 0, SIEFFS_SEEK_END), (int)size);
	before = sim.reads;
	for (uint32_t i = 0; i < CHUNK; i++)
		want[size + i] = (uint8_t)(3 * i);
	EQ(sieffs_write(&f, want + size, CHUNK), (int)CHUNK);
	EQ(sim.reads - before < 40, 1);
	OK(sieffs_close(&f));
	size += CHUNK;
	if (hint_same("/h", want, size))
		return -1;
	/* Cut by another handle and grown again: the hint is of a chain that is gone. */
	OK(sieffs_open(&vol, "/h", SIEFFS_O_RDWR, piece, &f));
	OK(sieffs_truncate(&f, 3 * CHUNK + 1));
	OK(sieffs_close(&f));
	size = 3 * CHUNK + 1;
	if (hint_write("/h", want, &size, size, 10 * CHUNK, 2) || hint_same("/h", want, size) ||
	    hint_write("/h", want, &size, size, CHUNK + 3, 3) || hint_same("/h", want, size))
		return -1;
	/* Deleted, its ids given to another file, and made again. */
	OK(sieffs_unlink(&vol, "/h"));
	static uint8_t want2[64 * CHUNK];
	if (hint_write("/o", want2, &other, 0, 30 * CHUNK, 4))
		return -1;
	size = 0;
	if (hint_write("/h", want, &size, 0, 5 * CHUNK + 9, 5) || hint_same("/h", want, size) ||
	    hint_write("/h", want, &size, size, 2 * CHUNK, 6) || hint_same("/h", want, size) || hint_same("/o", want2, other))
		return -1;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.mended, 0);
	if (hint_same("/h", want, size) || hint_same("/o", want2, other))
		return -1;
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

/* ---------------------------------------------------------------- the second review's findings */

/* A small volume filled until a file of 200 bytes is refused. */
static int small_full(nor_sim_t *sim, sieffs_config_t *cfg) {
	char path[32];
	cfg_of(cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	sim_init(sim, 0x8000, 8, RULES);
	OK(sieffs_mount(&vol, &sim->flash, cfg));
	OK(sieffs_format(&vol));
	OK(sieffs_mkdir(&vol, "/X"));
	OK(sieffs_mkdir(&vol, "/Y"));
	put("/X/f", NULL, 100);
	for (int i = 0; i < 32; i++) {
		snprintf(path, sizeof(path), "/Y/y%02d", i);
		put(path, NULL, 10);
	}
	quiet = 1;
	for (int i = 0; i < 4000; i++) {
		snprintf(path, sizeof(path), "/fill%04d", i);
		put(path, NULL, 200);
		sieffs_stat_t st;
		if (sieffs_stat(&vol, path, &st) || st.size != 200) {
			(void)sieffs_unlink(&vol, path);
			break;
		}
	}
	quiet = 0;
	return 0;
}

/* C2, C3: a rename the space refuses is undone; one a cut stopped there does not stop the mount. */
static int t_rename_full(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_hdr_t h;
	group = "rename_full";
	if (small_full(&sim, &cfg))
		return -1;
	/* /Y's record of entries is full, and there is no room for another. */
	EQ(sieffs_rename(&vol, "/X/f", "/Y/g"), SIEFFS_ERR_NOSPC);
	EQ(verify("/X/f", 100), 1);
	EQ(exists("/Y/g"), 0);
	EQ(exists("/X/g"), 0);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.readonly, 0);
	EQ(verify("/X/f", 100), 1);
	/* The same rename stopped by a cut of power after its header: the mount cannot list it in
	 * /Y, mounts all the same, and finds it by its header's name until there is room. */
	OK(obj_hdr_read(&vol, obj_id_of("/X/f"), &h));
	h.parent = obj_id_of("/Y");
	h.name.len = 1;
	h.name.units[0] = 'g';
	OK(obj_hdr_write(&vol, &h));
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.readonly, 0);
	EQ(vol.by_name, 1);
	EQ(exists("/X/g"), 1);
	OK(sieffs_unlink(&vol, "/fill0000"));
	OK(sieffs_unlink(&vol, "/fill0001"));
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.by_name, 0);
	EQ(exists("/Y/g"), 1);
	EQ(exists("/X/g"), 0);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

/* C2, C4: a block whose erase the flash refuses leaves the volume, which mounts and formats
 * without it. */
static int t_bad_block(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	char path[32];
	uint32_t bad = 0, cap;
	int r;
	group = "bad_block";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	sim_init(&sim, 0x8000, 8, RULES);
	refusing(&sim);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	OK(sieffs_format(&vol));
	for (int i = 0; i < 40; i++) {
		snprintf(path, sizeof(path), "/f%02d", i);
		put(path, NULL, 1500);
	}
	for (int i = 0; i < 40; i += 2) {
		snprintf(path, sizeof(path), "/f%02d", i);
		OK(sieffs_unlink(&vol, path));
	}
	/* The block a reclaim takes first. */
	for (uint32_t bi = 0; bi < 8; bi++)
		if (vol.blocks[bi].dead_bytes > vol.blocks[bad].dead_bytes)
			bad = bi;
	cap = vol.capacity_usable;
	fail_erase_block = bad;
	r = sieffs_gc(&vol, 0);
	EQ(r == SIEFFS_ERR_IO || r > 0, 1);
	EQ(vol.blocks[bad].flags & SIEFFS_BF_FORMATTED, 0);
	EQ(vol.nformatted, 7);
	EQ(vol.capacity_usable < cap, 1);
	for (int i = 1; i < 40; i += 2) {
		snprintf(path, sizeof(path), "/f%02d", i);
		EQ(verify(path, 1500), 1);
	}
	put("/after", NULL, 3000);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.readonly, 0);
	EQ(vol.nformatted, 7);
	for (int i = 1; i < 40; i += 2) {
		snprintf(path, sizeof(path), "/f%02d", i);
		EQ(verify(path, 1500), 1);
	}
	EQ(verify("/after", 3000), 1);
	put("/more", NULL, 3000);
	EQ(verify("/more", 3000), 1);
	/* A format leaves it out. */
	OK(sieffs_format(&vol));
	EQ(vol.nformatted, 7);
	put("/new", NULL, 5000);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.readonly, 0);
	EQ(vol.nformatted, 7);
	EQ(verify("/new", 5000), 1);
	sim_free(&sim);
	return 0;
}

/* C5: a block whose header's program a cut stopped is formatted at the mount; a block of another
 * volume's name is left alone. */
static int t_torn_header(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	uint32_t bs = 0x8000, at = layout_under_test == SIEFFS_LAYOUT_ELKA ? bs - 32 : 0;
	group = "torn_header";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	sim_init(&sim, bs, 8, RULES);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	OK(sieffs_format(&vol));
	put("/a", NULL, 3000);
	memset(sim.data + 3 * bs, 0xFF, bs);
	memcpy(sim.data + 3 * bs + at, "FFS_\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFC\xFF\xFF\xFF", 16);
	memset(sim.data + 5 * bs, 0xFF, bs);
	memcpy(sim.data + 5 * bs + at, "XYZ\0\0\0\0\0\xFF\xFF\xFF\xFF\xFC\xFF\xFF\xFF", 16);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.nformatted, 7);
	EQ(vol.blocks[3].flags & SIEFFS_BF_FORMATTED, SIEFFS_BF_FORMATTED);
	EQ(memcmp(sim.data + 3 * bs + at, "FFS_0\0\0\0", 8), 0);
	EQ(memcmp(sim.data + 5 * bs + at, "XYZ\0", 4), 0);
	EQ(verify("/a", 3000), 1);
	sim_free(&sim);
	return 0;
}

/* C6: a file the firmware's record 4 lists keeps the pieces its chain has past its header's size,
 * as the firmware's next boot keeps them; one it does not list is cut to its size. */
static int t_rec4(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_hdr_t h;
	uint8_t list[100];
	static char want[7 * CHUNK];
	group = "rec4";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	put("/rec", NULL, 7 * CHUNK);
	put("/cut", NULL, 7 * CHUNK);
	/* The headers as the firmware leaves them between its header writes. */
	OK(obj_hdr_read(&vol, obj_id_of("/rec"), &h));
	h.size = 3 * CHUNK;
	OK(obj_hdr_write(&vol, &h));
	OK(obj_hdr_read(&vol, obj_id_of("/cut"), &h));
	h.size = 3 * CHUNK;
	OK(obj_hdr_write(&vol, &h));
	memset(list, 0xFF, sizeof(list));
	memset(list, 0, 4);   /* a slot a close zeroed */
	memcpy(list + 4, &(uint32_t){obj_id_of("/rec")}, 4);
	OK(st_write_record(&vol, 4, list, sizeof(list)));
	/* Read only: counted, nothing written. */
	cfg.readonly = 1;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.mended > 0, 1);
	EQ(verify("/rec", 3 * CHUNK), 1);
	cfg.readonly = 0;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(verify("/rec", 7 * CHUNK), 1);
	fill(want, "/cut", sizeof(want));
	EQ(verify_prefix("/cut", want, 3 * CHUNK), 1);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.mended, 0);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

/* C7, C9, C11: handles. A reader sees what another handle cut; a writer opened again for reading
 * is closed first; an unmount that cannot write what a writer has says so. */
static int t_handles2(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_file_t r, w;
	static uint8_t piece2[SIEFFS_PIECE_MAX];
	char got[16];
	group = "handles2";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	put("/a", NULL, 3 * CHUNK);
	OK(sieffs_open(&vol, "/a", SIEFFS_O_RDONLY, NULL, &r));
	EQ(sieffs_read(&r, got, 10), 10);
	OK(sieffs_open(&vol, "/a", SIEFFS_O_WRONLY | SIEFFS_O_TRUNC, piece, &w));
	OK(wr(&w, "abcde", 5));
	OK(sieffs_close(&w));
	EQ(sieffs_read(&r, got, sizeof(got)), 0);
	EQ(sieffs_seek(&r, 0, SIEFFS_SEEK_END), 5);
	EQ(sieffs_seek(&r, 1, SIEFFS_SEEK_SET), 1);
	EQ(sieffs_read(&r, got, sizeof(got)), 4);
	EQ(memcmp(got, "bcde", 4), 0);
	/* Removed under the reader: nothing more is read. */
	OK(sieffs_unlink(&vol, "/a"));
	EQ(sieffs_read(&r, got, sizeof(got)) < 0, 1);
	OK(sieffs_close(&r));
	/* C9. */
	put("/b", NULL, 10);
	OK(sieffs_open(&vol, "/c", SIEFFS_O_WRONLY | SIEFFS_O_CREAT, piece, &w));
	OK(wr(&w, "123456", 6));
	OK(sieffs_open(&vol, "/b", SIEFFS_O_RDONLY, NULL, &w));
	OK(sieffs_close(&w));
	EQ(verify_prefix("/c", "123456", 6), 1);
	OK(sieffs_open(&vol, "/c", SIEFFS_O_WRONLY, piece, &w));
	OK(sieffs_close(&w));
	OK(sieffs_unmount(&vol));
	/* C11. */
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	OK(sieffs_open(&vol, "/c", SIEFFS_O_WRONLY, piece2, &w));
	OK(wr(&w, "xy", 2));
	vol.readonly = 1;   /* as an error of the flash leaves it */
	EQ(sieffs_unmount(&vol), SIEFFS_ERR_ROFS);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(verify_prefix("/c", "123456", 6), 1);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

/* C8, C10, C13, C14, C15: calls on a volume not mounted; entries no write leaves; directories that
 * are each other's parents; a patch across a record's data and inline bytes; times out of range. */
static int t_edges(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_hdr_t h;
	rec_loc_t loc;
	uint32_t total = 1, freeb = 1, a, b;
	static uint8_t rec[1030], got[1030];
	group = "edges";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	put("/f", NULL, 10);
	OK(sieffs_unmount(&vol));
	EQ(sieffs_mkdir(&vol, "/d"), SIEFFS_ERR_INVAL);
	EQ(sieffs_unlink(&vol, "/f"), SIEFFS_ERR_INVAL);
	EQ(sieffs_rmdir(&vol, "/d"), SIEFFS_ERR_INVAL);
	EQ(sieffs_rename(&vol, "/f", "/g"), SIEFFS_ERR_INVAL);
	EQ(sieffs_set_time(&vol, "/f", 0), SIEFFS_ERR_INVAL);
	EQ(sieffs_set_attr(&vol, "/f", 0), SIEFFS_ERR_INVAL);
	EQ(sieffs_gc(&vol, 0), SIEFFS_ERR_INVAL);
	sieffs_statvfs(&vol, &total, &freeb);
	EQ(total, 0);
	EQ(freeb, 0);
	/* C13. */
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	OK(sieffs_mkdir(&vol, "/a"));
	OK(sieffs_mkdir(&vol, "/a/b"));
	OK(sieffs_mkdir(&vol, "/m"));
	a = obj_id_of("/a");
	b = obj_id_of("/a/b");
	OK(obj_hdr_read(&vol, a, &h));
	h.parent = b;
	OK(obj_hdr_write(&vol, &h));
	EQ(sieffs_rename(&vol, "/m", "/a/b/m"), SIEFFS_ERR_IO);
	/* C14: a patch from a record's data into its inline bytes: refused on the EL71, whose data
	 * area takes no second program. */
	OK(format_sim(&sim, &cfg, RULES));
	memset(rec, 0xFF, sizeof(rec));
	OK(st_write_record(&vol, 41, rec, sizeof(rec)));
	OK(st_locate(&vol, 41, &loc));
	memset(rec + 1020, 0x5A, 8);
	if (layout_under_test == SIEFFS_LAYOUT_ELKA) {
		EQ(st_patch_record(&vol, &loc, 1020, rec + 1020, 8), SIEFFS_ERR_INVAL);
		memset(rec + 1020, 0xFF, 4);
		OK(st_patch_record(&vol, &loc, 1024, rec + 1024, 4));
	} else {
		OK(st_patch_record(&vol, &loc, 1020, rec + 1020, 8));
	}
	OK(st_read_record(&vol, &loc, 0, got, sizeof(got)));
	EQ(memcmp(got, rec, sizeof(rec)), 0);
	/* C15. */
	EQ(sieffs_fat_time(2020, 13, 32, 24, 60, 60), sieffs_fat_time(2020, 12, 31, 23, 59, 59));
	EQ(sieffs_fat_time(2020, 0, 0, 0, 0, 0), sieffs_fat_time(2020, 1, 1, 0, 0, 0));
	/* C10: an entry at F0 of a size no record has. */
	{
		uint32_t fit;
		uint8_t e[16] = {0xF0, 0xFF, 0xFF, 0xFF, 40, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0x7F, 0, 0, 0, 0};
		OK(format_sim(&sim, &cfg, RULES));
		fit = vol.blocks[0].fit_next - (layout_under_test == SIEFFS_LAYOUT_ELKA ? 32u : 16u);
		memcpy(sim.data + fit, e, 16);
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		EQ(vol.readonly, 1);
	}
	/* C14: a valid ELKA record whose data is not on a 1 KiB region. */
	if (layout_under_test == SIEFFS_LAYOUT_ELKA) {
		uint32_t fit;
		uint8_t e[16] = {0xC0, 0xFF, 0xFF, 0xFF, 40, 0, 0, 0, 0, 8, 0, 0, 0x10, 0, 0, 0};
		OK(format_sim(&sim, &cfg, RULES));
		fit = vol.blocks[0].fit_next - 32u;
		memcpy(sim.data + fit, e, 16);
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		EQ(vol.readonly, 1);
	}
	sim_free(&sim);
	return 0;
}

/* P1, P3: a read-only mount with nothing to mend looks names up by their entries alone; a
 * truncation that cuts away the piece waiting does not write it. */
static int t_review2_cost(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_file_t f;
	static char want[3 * CHUNK];
	long bytes;
	group = "review2_cost";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	put("/a", NULL, 10);
	cfg.readonly = 1;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.by_name, 0);
	cfg.readonly = 0;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	fill(want, "/t", sizeof(want));
	OK(sieffs_open(&vol, "/t", SIEFFS_O_RDWR | SIEFFS_O_CREAT, piece, &f));
	OK(wr(&f, want, 3 * CHUNK - 1));
	bytes = sim.bytes_programmed;
	OK(sieffs_truncate(&f, CHUNK + 5));
	EQ(sim.bytes_programmed - bytes < (long)CHUNK, 1);
	EQ(sieffs_seek(&f, 0, SIEFFS_SEEK_SET), 0);
	{
		static char got[3 * CHUNK];
		EQ(sieffs_read(&f, got, sizeof(got)), (int)(CHUNK + 5));
		EQ(memcmp(got, want, CHUNK + 5), 0);
	}
	OK(sieffs_close(&f));
	EQ(verify_prefix("/t", want, CHUNK + 5), 1);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.mended, 0);
	EQ(verify_prefix("/t", want, CHUNK + 5), 1);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

/* M7, P5, L1: handles open for writing; a new file written as the firmware writes one. */
static int t_writers(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	static sieffs_file_t many[SIEFFS_WRITERS + 1];
	sieffs_file_t f, g, r;
	static uint8_t piece2[SIEFFS_PIECE_MAX];
	char path[32];
	uint32_t entries = 0, after = 0, dead = 0;
	group = "writers";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	put("/f", NULL, 5000);
	OK(sieffs_open(&vol, "/f", SIEFFS_O_RDWR, piece, &f));
	EQ(sieffs_open(&vol, "/f", SIEFFS_O_RDWR, piece2, &g), SIEFFS_ERR_BUSY);
	OK(sieffs_open(&vol, "/f", SIEFFS_O_RDONLY, NULL, &r));
	OK(sieffs_close(&r));
	OK(wr(&f, "abc", 3));
	OK(sieffs_close(&f));
	OK(sieffs_open(&vol, "/f", SIEFFS_O_RDWR, piece2, &g));
	OK(sieffs_close(&g));
	/* L1: a writing open needs its piece buffer. */
	EQ(sieffs_open(&vol, "/f", SIEFFS_O_WRONLY, NULL, &g), SIEFFS_ERR_INVAL);
	EQ(sieffs_format(NULL), SIEFFS_ERR_INVAL);
	/* As many writers as the firmware's record 4 lists. */
	for (int i = 0; i <= SIEFFS_WRITERS; i++) {
		snprintf(path, sizeof(path), "/w%d", i);
		EQ(sieffs_open(&vol, path, SIEFFS_O_WRONLY | SIEFFS_O_CREAT, piece, &many[i]),
		   i < SIEFFS_WRITERS ? SIEFFS_OK : SIEFFS_ERR_BUSY);
	}
	for (int i = 0; i < SIEFFS_WRITERS; i++)
		OK(sieffs_close(&many[i]));
	/* A new file: nothing leads to it until its flush, and its name is taken. */
	OK(sieffs_mkdir(&vol, "/n"));
	for (uint32_t bi = 0; bi < NB; bi++)
		entries += vol.blocks[bi].nentries, dead += vol.blocks[bi].dead_bytes;
	OK(sieffs_open(&vol, "/n/new", SIEFFS_O_WRONLY | SIEFFS_O_CREAT, piece, &f));
	EQ(exists("/n/new"), 0);
	EQ(sieffs_open(&vol, "/n/new", SIEFFS_O_WRONLY | SIEFFS_O_CREAT, piece2, &g), SIEFFS_ERR_BUSY);
	EQ(sieffs_mkdir(&vol, "/n/new"), SIEFFS_ERR_EXIST);
	EQ(sieffs_rmdir(&vol, "/n"), SIEFFS_ERR_NOTEMPTY);
	OK(wr(&f, "0123456789", 10));
	OK(sieffs_close(&f));
	EQ(verify_lit("/n/new", "0123456789", 10), 1);
	/* Its data and its header, nothing deleted. */
	for (uint32_t bi = 0; bi < NB; bi++)
		after += vol.blocks[bi].nentries, dead -= vol.blocks[bi].dead_bytes;
	EQ(after - entries, 2);
	EQ(dead, 0);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.mended, 0);
	EQ(verify_lit("/n/new", "0123456789", 10), 1);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

/* L2, L3, L4, and the blocks' counts of valid records past 255. */
static int t_corrupt(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	char path[32];
	uint32_t total, freeb;
	group = "corrupt";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	/* More than 255 records in a block. */
	for (int i = 0; i < 300; i++) {
		sieffs_file_t f;
		snprintf(path, sizeof(path), "/e%03d", i);
		OK(sieffs_open(&vol, path, SIEFFS_O_RDONLY | SIEFFS_O_CREAT, NULL, &f));
		OK(sieffs_close(&f));
	}
	EQ(valid_counts_ok(), 1);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(valid_counts_ok(), 1);
	/* L3: a directory's chain that leads back to itself ends. */
	OK(sieffs_mkdir(&vol, "/loop"));
	for (int i = 0; i < 40; i++) {
		snprintf(path, sizeof(path), "/loop/l%02d", i);
		put(path, NULL, 3);
	}
	{
		sieffs_hdr_t h;
		uint8_t p[12];
		OK(obj_hdr_read(&vol, obj_id_of("/loop"), &h));
		memcpy(p, &h.next, 4);
		memcpy(p + 4, &h.id, 4);
		memcpy(p + 8, &h.next, 4);
		OK(st_write_record(&vol, h.next, p, 12));
	}
	EQ(exists("/loop/none"), 0);
	EQ(count("/loop"), -1);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(exists("/loop/l00"), 1);
	EQ(exists("/e000"), 1);
	/* L4: a record replaced by a larger one keeps to the room. */
	OK(format_sim(&sim, &cfg, RULES));
	put("/small", NULL, 10);
	quiet = 1;
	for (int i = 0; i < 2000; i++) {
		int before = failures;
		snprintf(path, sizeof(path), "/z%04d", i);
		put(path, NULL, 4000);
		if (failures != before) {
			failures = before;
			break;
		}
	}
	for (int i = 0; i < 4000; i++) {
		int before = failures;
		snprintf(path, sizeof(path), "/y%04d", i);
		put(path, "y", 1);
		if (failures != before) {
			failures = before;
			break;
		}
	}
	/* Appended to: its piece is the same record each time, replaced by a larger one. */
	for (int i = 0; i < 40; i++) {
		static char more[100];
		sieffs_file_t f;
		if (sieffs_open(&vol, "/small", SIEFFS_O_RDWR, piece, &f))
			break;
		sieffs_seek(&f, 0, SIEFFS_SEEK_END);
		sieffs_write(&f, more, sizeof(more));
		sieffs_close(&f);
	}
	quiet = 0;
	checks++;
	if (vol.total_bytes > vol.capacity_usable) {
		failures++;
		printf("FAIL corrupt: %u bytes taken of %u\n", vol.total_bytes, vol.capacity_usable);
	}
	sieffs_statvfs(&vol, &total, &freeb);
	/* L2: an entry whose data lies past the end of the address space. */
	{
		sieffs_block_t *b = &vol.blocks[0];
		uint32_t fit = b->fit_next - (layout_under_test == SIEFFS_LAYOUT_ELKA ? 32u : 16u);
		uint8_t e[16] = {0xC0, 0xFF, 0xFF, 0xFF, 40, 0, 0, 0, 10, 0, 0, 0, 0xF0, 0xFF, 0xFF, 0xFF};
		OK(format_sim(&sim, &cfg, RULES));
		fit = vol.blocks[0].fit_next - (layout_under_test == SIEFFS_LAYOUT_ELKA ? 32u : 16u);
		(void)b;
		memcpy(sim.data + fit, e, 16);
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		EQ(vol.readonly, 1);
	}
	sim_free(&sim);
	return 0;
}

/* L5: a block of another volume in the run is not room for this one's (W6): a volume worked at
 * its full point, as t_fill works it, with the run's last block FFS_1's. */
static int t_foreign(void) {
	sieffs_config_t cfg;
	static nor_sim_t sim;
	static sieffs_block_t small[8];
	static uint32_t len[256];
	char path[32];
	uint32_t seed = 777u + (uint32_t)layout_under_test, bsz = 0x8000, hdr;
	int bad = 0;
	group = "foreign";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	cfg.blocks = small;
	sim_init(&sim, bsz, 8, RULES);
	sim.silent = 1;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	OK(sieffs_format(&vol));
	hdr = 7 * bsz + (layout_under_test == SIEFFS_LAYOUT_ELKA ? bsz - 32 : 0);
	memset(sim.data + 7 * bsz, 0xFF, bsz);
	memcpy(sim.data + hdr, "FFS_1\0\0\0\0\0\xFF\xFF\xF0\xFF\xFF\xFF", 16);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.nformatted, 7);
	memset(len, 0, sizeof(len));
	for (int op = 0; op < 3000 && bad < 4; op++) {
		uint32_t i, size;
		const char *w;
		seed = seed * 1103515245u + 12345u;
		i = (seed >> 8) % 256;
		seed = seed * 1103515245u + 12345u;
		size = (seed >> 8) % ((seed >> 30) == 0 ? 6000u : 1300u) + 1;
		snprintf(path, sizeof(path), "/f%03u", i);
		quiet = 1;
		if (len[i] && (seed & 0x700) == 0) {
			if (!sieffs_unlink(&vol, path))
				len[i] = 0;
		} else {
			int before = failures;
			put(path, NULL, size);
			failures = before;
			len[i] = 1;
		}
		quiet = 0;
		w = firmware_takes(&sim, &cfg, 0);
		if (w) {
			printf("FAIL foreign: operation %d: %s\n", op, w);
			bad++;
		}
	}
	EQ(bad, 0);
	sim_free(&sim);
	return 0;
}

#define WEAR_COLD 40
#define WEAR_REWRITES 4000

/* A cut of power at every operation of a write that reclaims a block and then moves a cold one. */
static int wear_cuts(nor_sim_t *sim, const sieffs_config_t *cfg) {
	static nor_sim_t base;
	char path[32];
	long total = 0;
	int i;
	sim_init(&base, sim->block_size, sim->nblocks, sim->flags);
	for (i = 0; i < 2000 && total == 0; i++) {
		long erases = sim->erases;
		sim_copy(&base, sim);
		sim->ops = 0;
		put("/hot", NULL, 1600 + (uint32_t)i % 7);
		if (sim->erases - erases >= 2)
			total = sim->ops;
	}
	checks++;
	if (!total) {
		failures++;
		printf("FAIL %s: no write moved a cold block\n", group);
		sim_free(&base);
		return -1;
	}
	i--;
	sim->silent = 1;
	for (long j = 0; j < total; j++) {
		uint32_t hot_new = 1600 + (uint32_t)i % 7, hot_old = i ? 1600 + (uint32_t)(i - 1) % 7 : 1500 + (WEAR_REWRITES - 1) % 7;
		sim_copy(sim, &base);
		OK(sieffs_mount(&vol, &sim->flash, cfg));
		sim->ops = 0;
		sim_cut(sim, j);
		quiet = 1;
		put("/hot", NULL, hot_new);
		quiet = 0;
		sim_cut(sim, -1);
		FIRMWARE_TAKES(sim, cfg, 0);
		OK(sieffs_mount(&vol, &sim->flash, cfg));
		EQ(vol.readonly, 0);
		for (int c = 0; c < WEAR_COLD; c++) {
			snprintf(path, sizeof(path), "/cold%02d", c);
			EQ(verify(path, 2000), 1);
		}
		{
			/* Opened with O_TRUNC: a cut may leave it empty. */
			sieffs_stat_t st;
			OK(sieffs_stat(&vol, "/hot", &st));
			EQ(st.size == 0 || st.size == hot_new || st.size == hot_old, 1);
			EQ(!st.size || verify("/hot", st.size), 1);
		}
		FIRMWARE_TAKES(sim, cfg, 1);
	}
	sim->silent = 0;
	sim_free(&base);
	return 0;
}

/* One hot file rewritten over cold ones, with the spread given; the blocks' counters after. */
static int wear_run(uint16_t spread, uint32_t *lo, uint32_t *hi, long *erases) {
	sieffs_config_t cfg;
	static nor_sim_t sim;
	static sieffs_block_t small[8];
	char path[32];
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	cfg.blocks = small;
	cfg.wear_spread = spread;
	sim_init(&sim, 0x8000, 8, RULES);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	OK(sieffs_format(&vol));
	for (int i = 0; i < WEAR_COLD; i++) {
		snprintf(path, sizeof(path), "/cold%02d", i);
		put(path, NULL, 2000);
	}
	for (int i = 0; i < WEAR_REWRITES; i++)
		put("/hot", NULL, 1500 + (uint32_t)i % 7);
	*lo = 0xFFFF;
	*hi = 0;
	for (uint32_t bi = 0; bi < 8; bi++) {
		uint32_t c = vol.blocks[bi].erase_count;
		*lo = c < *lo ? c : *lo;
		*hi = c > *hi ? c : *hi;
	}
	*erases = sim.erases;
	for (int i = 0; i < WEAR_COLD; i++) {
		snprintf(path, sizeof(path), "/cold%02d", i);
		EQ(verify(path, 2000), 1);
	}
	EQ(verify("/hot", 1500 + (WEAR_REWRITES - 1) % 7), 1);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.mended, 0);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	if (spread != 0xFFFF && wear_cuts(&sim, &cfg))
		return -1;
	sim_free(&sim);
	return 0;
}

/* Static wear levelling: blocks of cold files are erased as often as the others, give or take the
 * spread, at a small cost in erases. */
static int t_wear(void) {
	uint32_t lo, hi, off_lo, off_hi;
	long erases, off_erases;
	group = "wear";
	if (wear_run(0xFFFF, &off_lo, &off_hi, &off_erases))
		return -1;
	if (wear_run(8, &lo, &hi, &erases))
		return -1;
	printf("   off: counters %u..%u, %ld erases; spread 8: %u..%u, %ld erases\n", off_lo, off_hi, off_erases, lo, hi,
	       erases);
	checks++;
	if (off_hi - off_lo <= 8 * 2) {
		failures++;
		printf("FAIL %s: the workload does not need levelling\n", group);
	}
	checks++;
	if (hi - lo > 8 + 1) {
		failures++;
		printf("FAIL %s: counters %u..%u, spread 8\n", group, lo, hi);
	}
	checks++;
	if (erases * 4 > off_erases * 5) {
		failures++;
		printf("FAIL %s: %ld erases, %ld without levelling\n", group, erases, off_erases);
	}
	return 0;
}

/* ---------------------------------------------------------------- the third review's findings */

/* A directory of 8 files of 3000 bytes on the small flash, behind the refusing flash. */
static int r3_volume(nor_sim_t *sim, sieffs_config_t *cfg) {
	char path[32];
	cfg_of(cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	sim_init(sim, 0x8000, 8, RULES);
	refusing(sim);
	OK(sieffs_mount(&vol, &sim->flash, cfg));
	OK(sieffs_format(&vol));
	OK(sieffs_mkdir(&vol, "/d"));
	for (int i = 0; i < 8; i++) {
		snprintf(path, sizeof(path), "/d/f%d", i);
		put(path, NULL, 3000);
	}
	return 0;
}

/* R1, R3, R4, and the volume's own name and generation: what the mount says of a volume it
 * cannot read whole, or cannot repair. */
static int t_review3_mount(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_file_t f;
	sieffs_stat_t st;
	rec_loc_t rec3, root;
	char name[9], got[4];
	long reads;
	int unformatted = 0;
	group = "review3_mount";

	/* R1: an entry above the root's header, in its block, that the scan stops at. */
	if (r3_volume(&sim, &cfg))
		return -1;
	OK(st_locate(&vol, 3, &rec3));
	OK(st_locate(&vol, ROOT_ID, &root));
	EQ(rec3.block == root.block && rec3.fit > root.fit, 1);
	memset(sim.data + rec3.block * 0x8000 + rec3.fit + 8, 0, 4);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(sieffs_formatted(&vol), 1);
	EQ(vol.readonly, 1);
	EQ(sieffs_mkdir(&vol, "/x"), SIEFFS_ERR_ROFS);
	sim_free(&sim);

	/* R1: each of the mount's reads refused in turn: never a volume taken for not formatted. */
	if (r3_volume(&sim, &cfg))
		return -1;
	reads_seen = 0;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	reads = reads_seen;
	for (long at = 0; at < reads; at++) {
		reads_seen = 0;
		fail_read_nth = at;
		if (sieffs_mount(&vol, &sim.flash, &cfg) == SIEFFS_OK && !sieffs_formatted(&vol))
			unformatted++;
		fail_read_nth = -1;
	}
	EQ(unformatted, 0);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(verify("/d/f7", 3000), 1);

	/* R1: blocks of another volume's name, with none of this one's: not formatted, and not
	 * formatted over. */
	cfg.name = "FFS_1";
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(sieffs_formatted(&vol), 0);
	EQ(sieffs_format(&vol), SIEFFS_ERR_EXIST);
	cfg.name = "FFS_0";
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(verify("/d/f7", 3000), 1);

	/* R3: a mount that fails leaves nothing mounted. */
	cfg.index.n = 32;
	EQ(sieffs_mount(&vol, &sim.flash, &cfg), SIEFFS_ERR_OVERFLOW);
	EQ(sieffs_unlink(&vol, "/d/f0"), SIEFFS_ERR_INVAL);
	EQ(sieffs_mkdir(&vol, "/x"), SIEFFS_ERR_INVAL);
	EQ(sieffs_formatted(&vol), 0);
	cfg.index.n = NSLOTS;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(verify("/d/f0", 3000), 1);

	/* A handle of an earlier mount stays closed when the volume is mounted again. */
	OK(sieffs_open(&vol, "/d/f1", SIEFFS_O_RDONLY, NULL, &f));
	OK(sieffs_unmount(&vol));
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(sieffs_read(&f, got, sizeof(got)), SIEFFS_ERR_INVAL);

	/* The volume keeps its own copy of the name: the caller's buffer changes after the mount, and
	 * the blocks the reclaims format are still the volume's. */
	strcpy(name, "FFS_0");
	cfg.name = name;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	strcpy(name, "XYZ");
	for (int i = 0; i < 8; i++) {
		char path[32];
		snprintf(path, sizeof(path), "/d/f%d", i);
		/* Leave stale records for GC even when identical rewrites are skipped. */
		put(path, NULL, 2999);
		put(path, NULL, 3000);
	}
	EQ(sieffs_gc(&vol, 0) > 0, 1);
	cfg.name = "FFS_0";
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.nformatted, 8);
	EQ(verify("/d/f5", 3000), 1);
	sim_free(&sim);

	/* R1: a format a cut of power stopped, on erased flash, is not a volume: the caller formats
	 * again. Formatted, it has a root. */
	for (long cut = 0;; cut++) {
		int r;
		cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
		sim_init(&sim, 0x8000, 8, RULES);
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		sim.ops = 0;
		sim_cut(&sim, cut);
		r = sieffs_format(&vol);
		sim_cut(&sim, -1);
		if (!r && sim.ops <= cut) {
			sim_free(&sim);
			break;
		}
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		EQ(!sieffs_formatted(&vol) || sieffs_stat(&vol, "/", &st) == SIEFFS_OK, 1);
		EQ(sieffs_formatted(&vol) || vol.readonly, 1);
		sim_free(&sim);
	}

	/* R4: a write cut early, then a mount whose repairs the flash refuses: read only, and what is
	 * there reads; the next mount repairs it. */
	for (long cut = 1; cut <= 4; cut++) {
		if (r3_volume(&sim, &cfg))
			return -1;
		sim.ops = 0;
		sim_cut(&sim, cut);
		quiet = 1;
		put("/b", NULL, 5000);
		quiet = 0;
		sim_cut(&sim, -1);
		fail_program_from = programs_seen;
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		EQ(vol.repairs > 0, 1);
		EQ(vol.readonly, 1);
		EQ(verify("/d/f2", 3000), 1);
		fail_program_from = -1;
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		EQ(vol.readonly, 0);
		EQ(verify("/d/f2", 3000), 1);
		FIRMWARE_TAKES(&sim, &cfg, 1);
		sim_free(&sim);
	}
	return 0;
}

/* How many entries of a directory have the name; -1 when the listing fails. */
static int listed_as(const char *dir, const char *name) {
	sieffs_dir_t d;
	sieffs_dirent_t e;
	int n = 0, r;
	if (sieffs_opendir(&vol, dir, &d))
		return -1;
	while ((r = sieffs_readdir(&d, &e)) > 0)
		n += !strcmp(e.name, name);
	sieffs_closedir(&d);
	return r < 0 ? -1 : n;
}

static int r3_rename_setup(nor_sim_t *sim, sieffs_config_t *cfg) {
	cfg_of(cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	sim_init(sim, 0x8000, 8, RULES);
	refusing(sim);
	OK(sieffs_mount(&vol, &sim->flash, cfg));
	OK(sieffs_format(&vol));
	OK(sieffs_mkdir(&vol, "/a"));
	OK(sieffs_mkdir(&vol, "/b"));
	put("/a/old", NULL, 300);
	return 0;
}

/* R5, R6: a rename's old entry beside its new one is not listed; a read the flash refuses does
 * not hide a file from a listing, nor make a directory with files in it empty. */
static int t_review3_dirs(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	static char want[300];
	char path[32];
	long reads;
	group = "review3_dirs";
	fill(want, "/a/old", sizeof(want));
	for (int same = 0; same < 2; same++) {
		const char *to = same ? "/a/new" : "/b/new";
		long total;
		if (r3_rename_setup(&sim, &cfg))
			return -1;
		sim.ops = 0;
		OK(sieffs_rename(&vol, "/a/old", to));
		total = sim.ops;
		sim_free(&sim);
		/* Cut at each operation and mounted read only, nothing mended: the file is listed once,
		 * and opens where it is listed. */
		for (long cut = 0; cut < total; cut++) {
			int a_old, a_new, b_new;
			if (r3_rename_setup(&sim, &cfg))
				return -1;
			sim.ops = 0;
			sim_cut(&sim, cut);
			(void)sieffs_rename(&vol, "/a/old", to);
			sim_cut(&sim, -1);
			cfg.readonly = 1;
			OK(sieffs_mount(&vol, &sim.flash, &cfg));
			a_old = listed_as("/a", "old");
			a_new = listed_as("/a", "new");
			b_new = same ? 0 : listed_as("/b", "new");
			EQ(a_old + a_new + b_new, 1);
			EQ(exists("/a/old"), a_old);
			EQ(exists("/a/new"), a_new);
			EQ(exists("/b/new"), b_new);
			EQ(verify_prefix(a_old ? "/a/old" : a_new ? "/a/new" : "/b/new", want, sizeof(want)), 1);
			sim_free(&sim);
		}
	}
	/* A refusal after the new entry is published leaves its journal active.
	 * Nothing else can write until a mount finishes that operation. */
	{
		long programs;
		if (r3_rename_setup(&sim, &cfg))
			return -1;
		programs = programs_seen;
		OK(sieffs_rename(&vol, "/a/old", "/a/new"));
		programs = programs_seen - programs;
		sim_free(&sim);
		if (r3_rename_setup(&sim, &cfg))
			return -1;
		fail_program_from = programs_seen + programs - 2;
		EQ(sieffs_rename(&vol, "/a/old", "/a/new"), SIEFFS_ERR_IO);
		fail_program_from = -1;
		EQ(listed_as("/a", "new"), 1);
		EQ(listed_as("/a", "old"), 0);
		EQ(sieffs_unlink(&vol, "/a/new"), SIEFFS_ERR_ROFS);
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		EQ(listed_as("/a", "new"), 1);
		OK(sieffs_unlink(&vol, "/a/new"));
		EQ(count("/a"), 0);
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		EQ(count("/a"), 0);
		FIRMWARE_TAKES(&sim, &cfg, 1);
		sim_free(&sim);
	}

	/* R6: a listing of 5 files, each of its reads refused in turn: all 5, or an error. */
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	sim_init(&sim, 0x8000, 8, RULES);
	refusing(&sim);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	OK(sieffs_format(&vol));
	OK(sieffs_mkdir(&vol, "/l"));
	for (int i = 0; i < 5; i++) {
		snprintf(path, sizeof(path), "/l/f%d", i);
		put(path, NULL, 10);
	}
	reads_seen = 0;
	EQ(count("/l"), 5);
	reads = reads_seen;
	for (long at = 0; at < reads; at++) {
		int n;
		reads_seen = 0;
		fail_read_nth = at;
		n = count("/l");
		fail_read_nth = -1;
		EQ(n == 5 || n == -1, 1);
	}

	/* R6: a directory whose files are all in its second record of entries, removed with each of
	 * its reads refused in turn: never removed. */
	OK(sieffs_mkdir(&vol, "/r"));
	for (int i = 0; i < 40; i++) {
		snprintf(path, sizeof(path), "/r/f%d", i);
		put(path, NULL, 10);
	}
	for (int i = 0; i < 32; i++) {
		snprintf(path, sizeof(path), "/r/f%d", i);
		OK(sieffs_unlink(&vol, path));
	}
	reads_seen = 0;
	EQ(sieffs_rmdir(&vol, "/r"), SIEFFS_ERR_NOTEMPTY);
	reads = reads_seen;
	for (long at = 0; at < reads; at++) {
		int r;
		reads_seen = 0;
		fail_read_nth = at;
		r = sieffs_rmdir(&vol, "/r");
		fail_read_nth = -1;
		EQ(r < 0, 1);
	}
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(count("/r"), 8);
	EQ(vol.mended, 0);
	sim_free(&sim);
	return 0;
}

/* The small flash filled with files of 200 bytes until one is refused, then every 40th deleted. */
static int r3_thinned(nor_sim_t *sim, sieffs_config_t *cfg) {
	char path[32];
	int n;
	cfg_of(cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	sim_init(sim, 0x8000, 8, RULES);
	OK(sieffs_mount(&vol, &sim->flash, cfg));
	OK(sieffs_format(&vol));
	quiet = 1;
	for (n = 0; n < 4000; n++) {
		sieffs_stat_t st;
		snprintf(path, sizeof(path), "/f%04d", n);
		put(path, NULL, 200);
		if (sieffs_stat(&vol, path, &st) || st.size != 200) {
			(void)sieffs_unlink(&vol, path);
			break;
		}
	}
	quiet = 0;
	for (int i = 3; i < n; i += 40) {
		snprintf(path, sizeof(path), "/f%04d", i);
		OK(sieffs_unlink(&vol, path));
	}
	return 0;
}

/* R2: room deleted in every block of a full volume, no block's enough for a file: a reclaim's
 * records go to the gaps of the others, and the room collects in one block. A write a reclaim
 * cannot make room for costs no erase. And a block whose free FIT holds what a fault left takes
 * no record above it, where the firmware's scan would reach it. */
static int t_review3_full(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	uint32_t room = 0;
	long erases;
	int r;
	group = "review3_full";
	if (r3_thinned(&sim, &cfg))
		return -1;
	erases = sim.erases;
	put("/x", NULL, 1500);
	EQ(verify("/x", 1500), 1);
	EQ(sim.erases - erases <= 1, 1);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(verify("/x", 1500), 1);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	/* Reclaimed, the room left is in one block. */
	OKP(sieffs_gc(&vol, 0));
	for (uint32_t bi = 0; bi < 8; bi++) {
		const sieffs_block_t *b = &vol.blocks[bi];
		if (b->nentries && b->fit_next - b->data_end > room)
			room = b->fit_next - b->data_end;
	}
	EQ(room + 1024 >= vol.capacity_usable - vol.total_bytes, 1);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	/* A file of one piece refused costs no erase. */
	for (uint32_t size = 1500; size <= CHUNK; size += 250) {
		if (r3_thinned(&sim, &cfg))
			return -1;
		erases = sim.erases;
		quiet = 1;
		put("/y", NULL, size);
		quiet = 0;
		{
			sieffs_stat_t st;
			r = sieffs_stat(&vol, "/y", &st) || st.size != size;
		}
		if (r)
			EQ(sim.erases - erases, 0);
		else
			EQ(verify("/y", size), 1);
		FIRMWARE_TAKES(&sim, &cfg, 1);
		sim_free(&sim);
	}
	/* A slot under the next record that a fault left written, which the firmware's scan does not
	 * reach while the slot above it is erased. */
	{
		uint32_t u = layout_under_test == SIEFFS_LAYOUT_ELKA ? 32u : 16u, at;
		cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
		sim_init(&sim, 0x8000, 8, RULES);
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		OK(sieffs_format(&vol));
		put("/a", NULL, 2000);
		at = vol.blocks[0].fit_next - 2 * u;
		memcpy(sim.data + at, "\xFF\xFF\xFF\x7F", 4);
		FIRMWARE_TAKES(&sim, &cfg, 0);
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		put("/b", NULL, 2000);
		EQ(verify("/b", 2000), 1);
		FIRMWARE_TAKES(&sim, &cfg, 0);
		sim_free(&sim);
	}
	return 0;
}

/* E1, E2, E3: flash reads of reading a file in small calls, of reading back through it, and of
 * creating and removing a file in a directory of 100. */
static int t_review3_cost(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_file_t f;
	static char want[64 * 1024], got[64 * 1024];
	char path[32];
	long reads;
	group = "review3_cost";
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	put("/big", NULL, sizeof(want));
	fill(want, "/big", sizeof(want));
	/* E1: read in calls of 16 bytes: about one flash read a call, not nine. */
	OK(sieffs_open(&vol, "/big", SIEFFS_O_RDONLY, NULL, &f));
	reads = sim.reads;
	for (uint32_t at = 0; at < sizeof(got); at += 16)
		EQ(sieffs_read(&f, got + at, 16), 16);
	reads = sim.reads - reads;
	EQ(memcmp(got, want, sizeof(got)), 0);
	EQ(reads <= (long)(sizeof(got) / 16) * 3 / 2, 1);
	/* E2: bytes read from the end back to the start, a piece at a time. */
	reads = sim.reads;
	for (uint32_t piece = sizeof(got) / CHUNK; piece-- > 0;) {
		char c;
		EQ(sieffs_seek(&f, (int32_t)(piece * CHUNK + 7), SIEFFS_SEEK_SET), (int)(piece * CHUNK + 7));
		EQ(sieffs_read(&f, &c, 1), 1);
		EQ(c, want[piece * CHUNK + 7]);
	}
	reads = sim.reads - reads;
	EQ(reads <= 10L * (long)(sizeof(got) / CHUNK), 1);
	/* A reader sees what a writer changed since. */
	{
		sieffs_file_t w;
		char c;
		OK(sieffs_open(&vol, "/big", SIEFFS_O_RDWR, piece, &w));
		EQ(sieffs_seek(&w, 7, SIEFFS_SEEK_SET), 7);
		OK(wr(&w, "Z", 1));
		OK(sieffs_close(&w));
		EQ(sieffs_seek(&f, 7, SIEFFS_SEEK_SET), 7);
		EQ(sieffs_read(&f, &c, 1), 1);
		EQ(c, 'Z');
	}
	OK(sieffs_close(&f));
	/* E3: a create and an unlink in a directory of 100 files. */
	OK(sieffs_mkdir(&vol, "/d"));
	for (int i = 0; i < 100; i++) {
		snprintf(path, sizeof(path), "/d/f%03d", i);
		put(path, NULL, 100);
	}
	reads = sim.reads;
	put("/d/new", NULL, 100);
	EQ(sim.reads - reads <= 150, 1);
	reads = sim.reads;
	OK(sieffs_unlink(&vol, "/d/f050"));
	EQ(sim.reads - reads <= 100, 1);
	reads = sim.reads;
	OK(sieffs_mkdir(&vol, "/d/sub"));
	EQ(sim.reads - reads <= 150, 1);
	EQ(verify("/d/new", 100), 1);
	EQ(exists("/d/f050"), 0);
	EQ(count("/d"), 101);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.mended, 0);
	EQ(count("/d"), 101);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

static int t_review4_mount(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_file_t f;
	sieffs_stat_t st;
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	refusing(&sim);
	OK(sieffs_mkdir(&vol, "/a"));
	OK(sieffs_mkdir(&vol, "/a/b"));
	put("/a/b/f", "A", 1);
	long ops = sim.ops;
	reads_seen = 0;
	EQ(sieffs_rename(&vol, "/a", "/a/b/moved"), SIEFFS_ERR_INVAL);
	long reads = reads_seen;
	for (long i = 0; i < reads; i++) {
		reads_seen = 0;
		fail_read_nth = i;
		EQ(sieffs_rename(&vol, "/a", "/a/b/moved") < 0, 1);
		fail_read_nth = -1;
		EQ(sim.ops, ops);
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		EQ(verify_lit("/a/b/f", "A", 1), 1);
	}

	/* An erase failure is survivable only if the block can be excluded. */
	fail_erase_block = fail_program_block = 0;
	EQ(sieffs_format(&vol), SIEFFS_ERR_IO);
	EQ(sieffs_mkdir(&vol, "/new"), SIEFFS_ERR_ROFS);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(verify_lit("/a/b/f", "A", 1), 1);
	refusing(&sim);
	OK(sieffs_open(&vol, "/pending", SIEFFS_O_CREAT | SIEFFS_O_RDWR, piece, &f));
	EQ(sieffs_write(&f, "x", 1), 1);
	cfg.chunk_size = 0;
	EQ(sieffs_mount(&vol, &sim.flash, &cfg), SIEFFS_ERR_INVAL);
	EQ(sieffs_formatted(&vol), 0);
	EQ(sieffs_mkdir(&vol, "/z"), SIEFFS_ERR_INVAL);
	for (int i = 0; i < SIEFFS_WRITERS; i++)
		EQ(vol.writers[i] == NULL, 1);
	cfg.chunk_size = CHUNK;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(sieffs_close(&f), SIEFFS_ERR_INVAL);
	EQ(sieffs_stat(&vol, "/pending", &st), SIEFFS_ERR_NOENT);
	EQ(sieffs_mount(&vol, &sim.flash, NULL), SIEFFS_ERR_INVAL);
	EQ(sieffs_formatted(&vol), 0);
	sim_free(&sim);
	return 0;
}

static int t_review4_files(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_file_t f;
	sieffs_stat_t st;
	sieffs_dir_t d;
	sieffs_dirent_t e;
	char data[2 * CHUNK], got[2 * CHUNK];
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	cfg.id_limit = FIRST_ID + 2;
	OK(format_sim(&sim, &cfg, RULES));
	put("/old", "A", 1);
	OK(sieffs_open(&vol, "/old", SIEFFS_O_RDONLY, NULL, &f));
	/* Replacing the header and moving its records preserve the reader. */
	OK(sieffs_set_time(&vol, "/old", 1));
	EQ(sieffs_gc(&vol, 0) > 0, 1);
	EQ(sieffs_read(&f, got, 1), 1);
	EQ(got[0], 'A');
	EQ(sieffs_seek(&f, 0, SIEFFS_SEEK_SET), 0);
	OK(sieffs_unlink(&vol, "/old"));
	put("/new", "B", 1);
	EQ(sieffs_read(&f, got, 1), SIEFFS_ERR_NOENT);
	EQ(sieffs_seek(&f, 0, SIEFFS_SEEK_END), SIEFFS_ERR_NOENT);
	OK(sieffs_close(&f));
	OK(sieffs_unlink(&vol, "/new"));
	OK(sieffs_mkdir(&vol, "/old"));
	OK(sieffs_opendir(&vol, "/old", &d));
	OK(sieffs_rmdir(&vol, "/old"));
	OK(sieffs_mkdir(&vol, "/new"));
	EQ(sieffs_readdir(&d, &e), SIEFFS_ERR_NOENT);
	OK(sieffs_closedir(&d));
	sim_free(&sim);

	cfg.id_limit = 0;
	OK(format_sim(&sim, &cfg, RULES));
	memset(data, 'A', sizeof(data));
	put("/f", data, sizeof(data));
	OK(sieffs_open(&vol, "/f", SIEFFS_O_RDWR, piece, &f));
	memset(data, 'B', sizeof(data));
	sim_cut(&sim, sim.ops + (layout_under_test == SIEFFS_LAYOUT_ELKA ? 7 : 6));
	EQ(sieffs_write(&f, data, sizeof(data)) < 0, 1);
	sim_cut(&sim, -1);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	OK(sieffs_open(&vol, "/f", SIEFFS_O_RDONLY, NULL, &f));
	EQ(sieffs_read(&f, got, sizeof(got)), sizeof(got));
	memset(data + CHUNK, 'A', CHUNK);
	EQ(memcmp(got, data, sizeof(data)), 0);
	OK(sieffs_close(&f));
	refusing(&sim);
	for (int write_first = 0; write_first <= 1; write_first++) {
		OK(sieffs_format(&vol));
		put("/f", "a", 1);
		OK(sieffs_open(&vol, "/f", SIEFFS_O_RDWR | SIEFFS_O_TRUNC, piece, &f));
		fail_program_from = 0;
		EQ(write_first ? sieffs_write(&f, data, sizeof(data)) : sieffs_flush(&f), SIEFFS_ERR_IO);
		fail_program_from = -1;
		EQ(f.trunc, 1);
		if (write_first)
			EQ(sieffs_write(&f, data, sizeof(data)), sizeof(data));
		OK(sieffs_flush(&f));
		OK(sieffs_close(&f));
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		OK(sieffs_stat(&vol, "/f", &st));
		EQ(st.size, write_first ? sizeof(data) : 0);
		if (write_first) {
			OK(sieffs_open(&vol, "/f", SIEFFS_O_RDONLY, NULL, &f));
			EQ(sieffs_read(&f, got, sizeof(got)), sizeof(got));
			EQ(memcmp(got, data, sizeof(data)), 0);
			OK(sieffs_close(&f));
		}
	}

	/* A refusal during chain disposal comes after the shortened header commits. */
	OK(sieffs_open(&vol, "/f", SIEFFS_O_RDWR | SIEFFS_O_TRUNC, piece, &f));
	sieffs_hdr_t hdr;
	OK(obj_hdr_read(&vol, f.id, &hdr));
	record_range(hdr.next, &fail_read_lo, &fail_read_hi);
	EQ(sieffs_flush(&f), SIEFFS_ERR_IO);
	EQ(f.trunc, 0);
	refusing(&sim);
	OK(sieffs_stat(&vol, "/f", &st));
	EQ(st.size, 0);
	OK(sieffs_close(&f));
	OK(sieffs_format(&vol));
	put("/x", "X", 1);
	OK(sieffs_unlink(&vol, "/x"));
	EQ(vol.blocks[0].dead_bytes > 0, 1);
	long ops = sim.ops;
	EQ(sieffs_gc(&vol, 1), 0);
	EQ(sim.ops, ops);
	sim_free(&sim);
	return 0;
}

/* Saves on a full volume: with sieffs_gc_ahead() between them no save waits for an erase, the
 * volume takes at most twice the erases, and what it holds stays. */
static int t_gc_ahead(void) {
	enum { SAVES = 400, IDLE = 10 };
	long erases[2];
	for (int ahead = 0; ahead <= 1; ahead++) {
		nor_sim_t sim;
		sieffs_config_t cfg;
		uint32_t total, avail;
		int waited = 0, r = 0;
		cfg_of(&cfg, layout_under_test, 2048);
		OK(format_sim(&sim, &cfg, sim_flags));
		EQ(sieffs_gc_ahead(&vol, BS / 2), 0);
		sieffs_statvfs(&vol, &total, &avail);
		uint32_t n = 0;
		char path[16];
		for (; avail > BS; n++, sieffs_statvfs(&vol, &total, &avail)) {
			snprintf(path, sizeof(path), "/keep%u", (unsigned)n);
			put(path, NULL, 20000);
		}
		long start = sim.erases;
		for (int i = 0; i < SAVES; i++) {
			long before = sim.erases;
			char data[600];
			memset(data, i, sizeof(data));
			quiet = 1;
			put("/save.tmp", data, sizeof(data));
			quiet = 0;
			r = sieffs_unlink(&vol, "/save");
			EQ(r == SIEFFS_OK || (!i && r == SIEFFS_ERR_NOENT), 1);
			OK(sieffs_rename(&vol, "/save.tmp", "/save"));
			waited += sim.erases > before && i > IDLE;
			if (ahead && i % IDLE == 0) {
				while ((r = sieffs_gc_ahead(&vol, BS / 2)) == 1)
					;
				EQ(r, 0);
			}
		}
		erases[ahead] = sim.erases - start;
		EQ(ahead ? !waited : waited > 0, 1);
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		for (uint32_t i = 0; i < n; i++) {
			snprintf(path, sizeof(path), "/keep%u", (unsigned)i);
			EQ(verify(path, 20000), 1);
		}
		cfg.readonly = 1;
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		EQ(sieffs_gc_ahead(&vol, BS) < 0, 1);
		sim_free(&sim);
	}
	EQ(erases[1] <= 2 * erases[0] + 2, 1);
	return 0;
}

/* Successful read, wrong bytes. A missing part or a false final link must not
 * turn the rest of an intact file into orphan records at a writable mount. */
static uint32_t bad_off;
static int bad_kind, bad_reads, flipped_scan;
static int silent_read(sieffs_flash_t *f, uint32_t off, void *buf, uint32_t len) {
	if (bad_kind == 5 && bad_reads && vol.verify_reads) {
		memset(buf, 0xFF, len); /* the whole repeat scan looks erased */
		return 0;
	}
	if (bad_kind == 6) {
		/* Identical chunks. Silently omit the final byte of the second
		 * verification read, where the previous chunk left the same byte. */
		memset(buf, 0xA5, off == 32 && len == 32 ? len - 1 : len);
		return 0;
	}
	int r = real_read(f, off, buf, len);
	if (!r && bad_kind == 4 && bad_reads && vol.verify_reads && !flipped_scan && len) {
		((uint8_t *)buf)[0] ^= 1;
		flipped_scan = 1;
	}
	if (!r && bad_off >= off && bad_off + 4 <= off + len && (bad_reads++ == 0 || bad_kind == 3)) {
		uint8_t *p = (uint8_t *)buf + (bad_off - off);
		if (bad_kind == 0 || bad_kind >= 3)
			p[0] ^= 2;
		else if (bad_kind == 1)
			memset(p, 0xFF, 4);
		else
			p[0] = 0;  /* FIT state: deleted */
	}
	return r;
}

static int t_transient(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_hdr_t h;
	rec_loc_t loc;
	uint32_t lo, hi;
	for (bad_kind = 0; bad_kind < 6; bad_kind++) {
		cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
		OK(format_sim(&sim, &cfg, RULES));
		put("/f", NULL, 5 * CHUNK);
		OK(obj_hdr_read(&vol, obj_id_of("/f"), &h));
		OK(st_locate(&vol, h.next, &loc));
		record_range(h.next, &lo, &hi);
		bad_off = lo + (layout_under_test == SIEFFS_LAYOUT_ELKA ? 4 : 0);
		if (bad_kind == 1)
			bad_off += 8;
		if (bad_kind == 2)
			bad_off = loc.block * sim.flash.block_size + loc.fit;
		bad_reads = flipped_scan = 0;
		real_read = sim.flash.read;
		sim.flash.read = silent_read;
		long ops = sim.ops;
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		EQ(bad_reads > 0, 1);
		EQ(flipped_scan, bad_kind == 4);
		EQ(sieffs_formatted(&vol), 1);
		EQ(vol.readonly, 1);
		EQ(sim.ops, ops);
		EQ(sieffs_mkdir(&vol, "/no"), SIEFFS_ERR_ROFS);
		sim.flash.read = real_read;
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		EQ(vol.readonly, 0);
		EQ(verify("/f", 5 * CHUNK), 1);
		sim_free(&sim);
	}
	bad_kind = 6;
	OK(format_sim(&sim, &cfg, RULES));
	vol.verify_reads = 1;
	sim.flash.read = silent_read;
	uint8_t payload[64];
	EQ(st_read(&vol, 0, payload, sizeof(payload)), SIEFFS_ERR_IO);
	vol.verify_reads = 0;
	sim_free(&sim);
	return 0;
}

/* A committed file is longer than its chain, or several complete files
 * disappeared from a directory. Repeating the scan cannot explain either. */
static int t_detached(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_hdr_t h;
	rec_loc_t part;
	uint32_t d, slot, word;
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	for (int kind = 0; kind < 4; kind++) {
		OK(format_sim(&sim, &cfg, RULES));
		put("/first", NULL, 5 * CHUNK);
		put("/second", NULL, 3 * CHUNK);
		uint32_t a = id_of("/first"), b = id_of("/second");
		OK(obj_hdr_read(&vol, a, &h));
		if (kind == 0) {
			h.next = ID_NONE;
			OK(obj_hdr_write(&vol, &h));
		} else if (kind == 1) {
			OK(st_locate(&vol, h.next, &part));
			OK(st_delete_record(&vol, &part));
		} else if (kind == 2) {
			EQ(entry_of(NULL, a, &d, &slot, &word), 1);
			OK(entry_write(&vol, d, slot, 0, NULL));
			EQ(entry_of(NULL, b, &d, &slot, &word), 1);
			OK(entry_write(&vol, d, slot, 0, NULL));
		} else {
			/* Losing one directory part can hide many intact headers. */
			for (int i = 0; i < 40; i++) {
				char name[16];
				snprintf(name, sizeof(name), "/x%d", i);
				put(name, "x", 1);
			}
			OK(obj_hdr_read(&vol, ROOT_ID, &h));
			OK(st_locate(&vol, h.next, &part));
			OK(st_delete_record(&vol, &part));
		}
		long ops = sim.ops;
		uint32_t records = vol.nrecords;
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		EQ(vol.readonly, 1);
		EQ(vol.nrecords, records);
		EQ(sim.ops, ops);
		EQ(has_record(a), 1);
		EQ(has_record(b), 1);
		EQ(sieffs_mkdir(&vol, "/no"), SIEFFS_ERR_ROFS);
		sim_free(&sim);
	}
	return 0;
}

static int t_review4_repair(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_hdr_t child, root;
	cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	long total = 0;
	for (long cut = -1; cut <= total; cut++) {
		OK(sieffs_format(&vol));
		put("/name191", "A", 1);
		long start = sim.ops;
		if (cut >= 0)
			sim_cut(&sim, start + cut);
		int r = sieffs_rename(&vol, "/name191", "/name119");
		if (cut < 0) {
			OK(r);
			total = sim.ops - start;
		}
		sim_cut(&sim, -1);
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		EQ(vol.mended, 0);
		EQ(listed_as("/", "name191") + listed_as("/", "name119"), 1);
	}
	put("/name191", "B", 1);
	EQ(sieffs_rename(&vol, "/name191", "/name119"), SIEFFS_ERR_EXIST);
	OK(obj_hdr_read(&vol, ROOT_ID, &root));
	OK(obj_hdr_read(&vol, obj_id_of("/name191"), &child));
	OK(dir_add(&vol, &root, child.id, &child.name));
	EQ(listed_as("/", "name191"), 2);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.mended, 1);
	EQ(listed_as("/", "name191"), 1);
	EQ(listed_as("/", "name119"), 1);

	/* Simulate a torn link, then refuse the candidate part's payload once. */
	OK(sieffs_format(&vol));
	put("/f", NULL, 2 * CHUNK);
	OK(obj_hdr_read(&vol, obj_id_of("/f"), &child));
	uint32_t part = child.next;
	child.next |= 0x10000;
	OK(obj_hdr_write(&vol, &child));
	refusing(&sim);
	record_range(part, &fail_read_lo, &fail_read_hi);
	fail_range_once = 1;
	long ops = sim.ops;
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.read_errors, 1);
	EQ(vol.readonly, 1);
	EQ(sim.ops, ops);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(verify("/f", 2 * CHUNK), 1);

	/* A failed lookup of the header must stop deletion before any data goes. */
	OK(obj_hdr_read(&vol, child.id, &child));
	/* Force this lookup to read the FIT so the fault targets the header. */
	vol.fit_tags[child.id % 256] = 0;
	fail_read_nth = reads_seen;
	ops = sim.ops;
	EQ(obj_records_delete(&vol, &child), SIEFFS_ERR_IO);
	EQ(sim.ops, ops);
	refusing(&sim);
	record_range(part, &fail_read_lo, &fail_read_hi);
	EQ(sieffs_unlink(&vol, "/f"), SIEFFS_ERR_IO);
	refusing(&sim);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.nrecords, 6);
	sim_free(&sim);
	return 0;
}

/* Repeated writes with a fixed clock, one-piece replacements and lookup hints. */
static int t_io_cost(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_file_t f, g;
	static uint8_t data[CHUNK], got[CHUNK], other[2 * CHUNK];
	int flags = SIEFFS_O_WRONLY | SIEFFS_O_CREAT | SIEFFS_O_TRUNC;
	cfg_of(&cfg, layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	memset(data, 'A', CHUNK);
	put("/f", data, CHUNK);
	long start = sim.ops;
	OK(sieffs_open(&vol, "/f", flags, piece, &f));
	for (int i = 0; i < 64; i++)
		EQ(sieffs_write(&f, data + i * 32, 32), 32);
	OK(sieffs_close(&f));
	EQ(sim.ops, start);
	/* A match on the short probe alone must never suppress a change. */
	data[CHUNK - 1]++;
	put("/f", data, CHUNK);
	EQ(sim.ops - start, layout_under_test == SIEFFS_LAYOUT_ELKA ? 7 : 6);
	start = sim.ops;
	OK(sieffs_open(&vol, "/f", SIEFFS_O_WRONLY, piece, &f));
	EQ(sieffs_seek(&f, 20, SIEFFS_SEEK_SET), 20);
	EQ(sieffs_write(&f, data + 20, 23), 23);
	OK(sieffs_flush(&f));
	EQ(sim.ops, start);
	OK(sieffs_close(&f));
	sieffs_set_clock(&vol, sieffs_fat_time(2026, 1, 1, 12, 0, 0));
	put("/f", data, CHUNK);
	EQ(sim.ops > start, 1);
	/* Two outstanding creations can have found the same free slot. */
	OK(sieffs_open(&vol, "/a", flags, piece, &f));
	OK(sieffs_open(&vol, "/b", flags, other, &g));
	EQ(sieffs_write(&f, "a", 1), 1);
	EQ(sieffs_write(&g, "b", 1), 1);
	OK(sieffs_close(&g));
	OK(sieffs_close(&f));
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.mended, 0);
	EQ(exists("/a") && exists("/b"), 1);
	OK(sieffs_open(&vol, "/f", SIEFFS_O_RDONLY, NULL, &f));
	EQ(sieffs_read(&f, got, CHUNK), CHUNK);
	EQ(memcmp(data, got, CHUNK), 0);
	OK(sieffs_close(&f));
	/* A truncate followed by a hole and split writes must zero the hole. */
	OK(sieffs_open(&vol, "/f", flags, piece, &f));
	EQ(sieffs_seek(&f, 10, SIEFFS_SEEK_SET), 10);
	EQ(sieffs_write(&f, "B", 1), 1);
	EQ(sieffs_write(&f, NULL, CHUNK - 11), CHUNK - 11);
	OK(sieffs_close(&f));
	OK(sieffs_open(&vol, "/f", SIEFFS_O_RDONLY, NULL, &f));
	EQ(sieffs_read(&f, got, CHUNK), CHUNK);
	memset(data, 0, CHUNK);
	data[10] = 'B';
	EQ(memcmp(data, got, CHUNK), 0);
	OK(sieffs_close(&f));
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

/* Reclaim uses the same buffer for the source record and the program image.
 * Exercise inline-only, mixed and odd-sized records with the exact allocation. */
static int t_scratch(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	static const uint32_t sizes[] = {1, 511, 512, 513, 1025, 1536, 3584, 4095, 4096};
	char path[32];
	cfg_of(&cfg, layout_under_test, 4096);
	EQ(sieffs_scratch_size(), sizeof(scratch));
	EQ(sieffs_piece_size(4096), sizeof(piece));
	OK(format_sim(&sim, &cfg, RULES));
	for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); i++) {
		snprintf(path, sizeof(path), "/item%u", i);
		put(path, NULL, sizes[i]);
	}
	put("/dead", NULL, 4096);
	OK(sieffs_unlink(&vol, "/dead"));
	EQ(sieffs_gc(&vol, 0) > 0, 1);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.mended, 0);
	for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); i++) {
		snprintf(path, sizeof(path), "/item%u", i);
		EQ(verify(path, sizes[i]), 1);
	}
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

static int t_rewrite(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_file_t f;
	static uint8_t data[2 * CHUNK + 17], got[sizeof(data)];
	cfg_of(&cfg, layout_under_test, CHUNK);
	OK(format_sim(&sim, &cfg, RULES));
	fill((char *)data, "/large", sizeof(data));
	put("/large", data, sizeof(data));
	long start = sim.ops;
	put("/large", data, sizeof(data));
	EQ(sim.ops, start);
	data[sizeof(data) - 1]++;
	put("/large", data, sizeof(data));
	EQ(sim.ops > start, 1);
	OK(sieffs_mount(&vol, &sim.flash, &cfg));
	EQ(vol.mended, 0);
	OK(sieffs_open(&vol, "/large", SIEFFS_O_RDONLY, NULL, &f));
	EQ(sieffs_read(&f, got, sizeof(got)), sizeof(got));
	EQ(memcmp(data, got, sizeof(data)), 0);
	OK(sieffs_close(&f));

	/* Both names hash to the same value. A hint must check the full name. */
	put("/name191", "A", 1);
	put("/name119", "B", 1);
	for (int i = 0; i < 4; i++) {
		OK(sieffs_open(&vol, i % 2 ? "/name119" : "/name191", SIEFFS_O_RDONLY, NULL, &f));
		EQ(sieffs_read(&f, got, 1), 1);
		EQ(got[0], 'A' + i % 2);
		OK(sieffs_close(&f));
	}
	OK(sieffs_unlink(&vol, "/name191"));
	OK(sieffs_rename(&vol, "/name119", "/name191"));
	EQ(exists("/name119"), 0);
	EQ(exists("/name191"), 1);
	FIRMWARE_TAKES(&sim, &cfg, 1);
	sim_free(&sim);
	return 0;
}

/* Writes a file in steps until done or refused, then closes it: an upload refused part way still
 * lists what it wrote when its close can. Returns the write's result, else the close's. */
static int upload(const char *path, uint32_t size, uint32_t step) {
	static char data[16384];
	sieffs_file_t f;
	int r = sieffs_open(&vol, path, SIEFFS_O_WRONLY | SIEFFS_O_CREAT | SIEFFS_O_TRUNC, piece, &f);
	if (r)
		return r;
	fill(data, path, sizeof(data));
	for (uint32_t done = 0; !r && done < size; done += step) {
		uint32_t n = size - done < step ? size - done : step;
		int w = sieffs_write(&f, data, n);
		r = w == (int)n ? SIEFFS_OK : w < 0 ? w : SIEFFS_ERR_IO;
	}
	int c = sieffs_close(&f);
	return r ? r : c;
}

/*
 * A full volume can always delete. A deletion replaces its directory's record, so it needs room
 * for one record outside the empty block kept for reclaims, even when the bytes the volume has
 * left are spread over gaps too small for it. Fills volumes of many shapes until every write is
 * refused, refused uploads listed, then deletes every file.
 */
static int t_delete_room(void) {
	sieffs_config_t cfg;
	nor_sim_t sim;
	static sieffs_block_t small[16];
	static uint8_t listed[600];
	char path[32];
	group = "delete_room";
	for (uint32_t round = 0; round < 24; round++) {
		uint32_t seed = round * 2654435761u + 1, n = 0, refused = 0;
		cfg_of(&cfg, (sieffs_layout_t)layout_under_test, CHUNK);
		cfg.blocks = small;
		sim_init(&sim, 0x10000, 16, RULES);
		OK(sieffs_mount(&vol, &sim.flash, &cfg));
		OK(sieffs_format(&vol));
		memset(listed, 0, sizeof(listed));
		/* Large files first, then smaller ones into what is left, with some deleted on the way
		 * so that reclaims run; the steps end on uneven piece boundaries, as uploads do. */
		for (uint32_t limit = 60000; n < sizeof(listed) && limit >= 16; n++) {
			seed = seed * 1103515245u + 12345u;
			uint32_t size = 1 + (seed >> 8) % limit, step = 1000 + (seed >> 4) % 15000;
			snprintf(path, sizeof(path), "/f%03u", (unsigned)n);
			int r = upload(path, size, step);
			listed[n] = exists(path);
			if (r == SIEFFS_ERR_NOSPC) {
				if (++refused % 3 == 0)
					limit /= 2;
				if (round % 3 == 0 && refused == 2)
					for (uint32_t k = round % 5; k < n; k += 5)
						if (listed[k]) {
							snprintf(path, sizeof(path), "/f%03u", (unsigned)k);
							OK(sieffs_unlink(&vol, path));
							listed[k] = 0;
						}
				continue;
			}
			OK(r);
		}
		for (uint32_t i = 0; i < 2 * n; i++) {
			uint32_t k = i < n ? (i * 7 + round) % n : i - n;
			if (!listed[k])
				continue;
			snprintf(path, sizeof(path), "/f%03u", (unsigned)k);
			int r = sieffs_unlink(&vol, path);
			if (r) {
				failures++;
				printf("FAIL delete_room: round %u, %s not deleted (%d) on a full volume\n",
				       (unsigned)round, path, r);
				sim_free(&sim);
				return -1;
			}
			listed[k] = 0;
			checks++;
		}
		EQ(count("/"), 0);
		EQ(sim.failed, 0);
		FIRMWARE_TAKES(&sim, &cfg, 1);
		sim_free(&sim);
	}
	return 0;
}

/* The bytes sieffs_extent() gives for a file, taken from the flash itself, against its contents. */
static int extents_ok(const nor_sim_t *sim, const char *path, const char *want, uint32_t size, uint32_t step,
                      uint32_t *scattered) {
	static char got[70000];
	sieffs_file_t f;
	uint32_t off, len, pos = 0;
	*scattered = 0;
	if (sieffs_open(&vol, path, SIEFFS_O_RDONLY, NULL, &f) || sieffs_seek(&f, (int32_t)(size / 3), SIEFFS_SEEK_SET) < 0)
		return 0;
	while (pos < size) {
		if (sieffs_extent(&f, pos, &off, &len) || !len || len > size - pos || f.pos != size / 3)
			return 0;
		if (len > step)
			len = step;
		if (off == SIEFFS_SCATTERED) {
			*scattered += len;
			if (sieffs_seek(&f, (int32_t)pos, SIEFFS_SEEK_SET) < 0 || sieffs_read(&f, got + pos, len) != (int)len ||
			    sieffs_seek(&f, (int32_t)(size / 3), SIEFFS_SEEK_SET) < 0)
				return 0;
		} else {
			if (off > sim->size || len > sim->size - off)
				return 0;
			memcpy(got + pos, sim->data + off, len);
		}
		pos += len;
	}
	if (sieffs_extent(&f, size, &off, &len) || len || sieffs_extent(&f, 0xFFFFFFFFu, &off, &len) || len)
		return 0;
	return !memcmp(got, want, size) && !sieffs_close(&f);
}

/* Where files lie on the flash (sieffs_extent()). */
static int t_extent(void) {
	static const uint32_t sizes[] = {0, 1, 16, 511, 512, 513, 1023, 1024, 1025, 1536, 1537, 2047, 2048, 2049,
	                                 2560, 4095, 4096, 4097, 8193, 9000, 65536, 66000};
	static const uint32_t chunks[] = {512, 1024, 2048, 4096};
	static char data[70000];
	sieffs_config_t cfg;
	nor_sim_t sim;
	sieffs_file_t f, w;
	uint32_t off, len, scattered, was;
	char path[32];
	int elka = layout_under_test == SIEFFS_LAYOUT_ELKA;
	group = "extent";
	for (unsigned c = 0; c < sizeof(chunks) / sizeof(*chunks); c++) {
		uint32_t chunk = chunks[c];
		cfg_of(&cfg, (sieffs_layout_t)layout_under_test, chunk);
		OK(format_sim(&sim, &cfg, RULES));
		for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); i++) {
			uint32_t size = sizes[i], want = 0;
			snprintf(path, sizeof(path), "/e%u", (unsigned)size);
			fill(data, path, size);
			put(path, NULL, size);
			for (uint32_t at = 0; elka && at < size; at += chunk) {
				uint32_t n = size - at < chunk ? size - at : chunk, tail = n % 1024;
				want += n <= 512 ? n : tail <= 512 ? tail : 0;
			}
			EQ(extents_ok(&sim, path, data, size, 0xFFFFFFFFu, &scattered), 1);
			EQ(scattered, want);
			EQ(extents_ok(&sim, path, data, size, 333, &scattered), 1);
		}
		/* After writes to the volume the handle's next answer is the new place, and a file that
		 * is gone has none. */
		OK(sieffs_open(&vol, "/e9000", SIEFFS_O_RDONLY, NULL, &f));
		OK(sieffs_extent(&f, 0, &was, &len));
		put("/e9000", "changed", 7);
		OK(sieffs_extent(&f, 0, &off, &len));
		EQ(len, 7);
		EQ(off != was || (elka && chunk == 512), 1);
		OK(sieffs_open(&vol, "/e2048", SIEFFS_O_RDWR, piece, &w));
		EQ(sieffs_extent(&w, 0, &off, &len), SIEFFS_ERR_BUSY);
		OK(sieffs_close(&w));
		EQ(sieffs_extent(&w, 0, &off, &len), SIEFFS_ERR_INVAL);
		OK(sieffs_unlink(&vol, "/e9000"));
		EQ(sieffs_extent(&f, 0, &off, &len), SIEFFS_ERR_NOENT);
		OK(sieffs_close(&f));
		OK(sieffs_open(&vol, "/e66000", SIEFFS_O_RDONLY, NULL, &f));
		long ops = sim.ops;
		for (uint32_t pos = 0; pos < 66000; pos += len)
			if (sieffs_extent(&f, pos, &off, &len) || !len)
				return failures++, printf("FAIL extent: at %u\n", (unsigned)pos), -1;
		EQ(sim.ops, ops);
		OK(sieffs_close(&f));
		sim_free(&sim);
	}
	return 0;
}

typedef int (*test_fn)(void);
static const struct { const char *name; test_fn fn; } tests[] = {
	{"transient", t_transient}, {"detached", t_detached},
	{"review4_mount", t_review4_mount}, {"review4_files", t_review4_files}, {"review4_repair", t_review4_repair},
	{"scratch", t_scratch}, {"rewrite", t_rewrite}, {"io_cost", t_io_cost}, {"empty", t_empty}, {"files", t_files}, {"dirs", t_dirs}, {"many", t_many},
	{"writable_space", t_writable_space}, {"gc_ahead", t_gc_ahead},
	{"full", t_full}, {"used", t_used}, {"tiny", t_tiny}, {"small", t_small}, {"space", t_space}, {"cost", t_cost}, {"walk", t_walk}, {"perf", t_perf}, {"power", t_power},
	{"mount", t_mount}, {"order", t_order}, {"fill", t_fill}, {"index", t_index}, {"ids", t_ids}, {"shrink", t_shrink}, {"check", t_check},
	{"trunc", t_trunc}, {"ixfull", t_ixfull}, {"checkio", t_checkio}, {"fold", t_fold}, {"odd", t_odd}, {"pfail", t_pfail},
	{"gap", t_gap}, {"reuse", t_reuse}, {"writers", t_writers}, {"corrupt", t_corrupt}, {"foreign", t_foreign},
	{"wear", t_wear}, {"hint", t_hint}, {"rename_full", t_rename_full}, {"bad_block", t_bad_block},
	{"torn_header", t_torn_header}, {"rec4", t_rec4}, {"handles2", t_handles2}, {"edges", t_edges},
	{"review2_cost", t_review2_cost}, {"review3_mount", t_review3_mount}, {"review3_dirs", t_review3_dirs},
	{"review3_full", t_review3_full}, {"review3_cost", t_review3_cost}, {"delete_room", t_delete_room}, {"extent", t_extent},
};


static int phone_tests(void) {
	for (unsigned i = 0; i < PHONE_VOLUMES; i++) {
		int before = failures;
		phone = &phones[i];
		layout_under_test = phone->layout;
		sim_flags = phone->layout == SIEFFS_LAYOUT_ELKA ? SIM_REGION_RULES : 0;
		test_fn cases[] = {t_empty, t_files, t_dirs, t_many, t_trunc, t_ixfull,
		                   t_gap, t_handles2, t_rewrite};
		for (unsigned j = 0; j < sizeof(cases)/sizeof(*cases); j++) {
			nliterals = 0;
			cases[j]();
		}
		printf("host %s %s %ux%u chunk %u: %s\n", phone->phone, phone->name, phone->count,
		       phone->block_size, phone->chunk, before == failures ? "passed" : "FAILED");
	}
	printf("host %zu volumes, %d checks, %d failures\n", PHONE_VOLUMES, checks, failures);
	return failures ? 1 : 0;
}

int main(int argc, char **argv) {
	if (argc == 2 && !strcmp(argv[1], "phones"))
		return phone_tests();
	const char *only = argc > 1 ? argv[1] : NULL;
	int layouts = getenv("SIEFFS_TEST_ELKA_ONLY") ? 1 << SIEFFS_LAYOUT_ELKA : 3;
	if (getenv("SIEFFS_TEST_SGOLD2_ONLY")) {
		if (getenv("SIEFFS_TEST_ELKA_ONLY")) {
			fprintf(stderr, "Choose at most one test layout\n");
			return 2;
		}
		layouts = 1 << SIEFFS_LAYOUT_SGOLD2;
	}
	setvbuf(stdout, NULL, _IONBF, 0);
	for (sieffs_layout_t layout = SIEFFS_LAYOUT_ELKA; layout <= SIEFFS_LAYOUT_SGOLD2; layout++) {
		if (!(layouts & 1 << layout))
			continue;
		for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
			int before = failures;
			char name[32];
			if (only && strcmp(only, tests[i].name))
				continue;
			layout_under_test = (int)layout;
		sim_flags = layout == SIEFFS_LAYOUT_ELKA ? SIM_REGION_RULES : 0;
			group = name;
			snprintf(name, sizeof(name), "%s %s", layout == SIEFFS_LAYOUT_ELKA ? "ELKA" : "SGOLD2", tests[i].name);
			nliterals = 0;
			tests[i].fn();
			printf("%s: %s\n", name, failures == before ? "passed" : "FAILED");
		}
	}
	printf("%d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
