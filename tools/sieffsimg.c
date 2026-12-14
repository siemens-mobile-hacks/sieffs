/* SPDX-License-Identifier: MIT */
/*
 * sieffsimg: the driver on an image of one volume, for checks against other implementations.
 *
 *   sieffsimg IMAGE OFFSET BLOCK_SIZE NBLOCKS ELKA|SGOLD2|SGOLD NAME CHUNK ls [PATH]
 *   sieffsimg ... get PATH OUT          writes a file of the volume to OUT
 *   sieffsimg ... put PATH IN           writes IN to the volume as PATH
 *   sieffsimg ... mkdir PATH | rm PATH | mv FROM TO | stat PATH | file-id PATH
 *   sieffsimg ... tree DIR           makes DIR's tree in the volume, file for file
 *   sieffsimg ... format [tree DIR] | gc | info | obex-info
 *
 * OFFSET, BLOCK_SIZE and NBLOCKS are hexadecimal or decimal; the volume's blocks must be one
 * behind the other in the image, or where SIEFFSIMG_MAP says. What a command changes, and what the
 * mount repairs of a cut of power (W2, W4, B4), is written back to IMAGE by the commands that
 * write; with SIEFFSIMG_RO set, nothing is, and the mount repairs nothing. SIEFFSIMG_SCAN_FIRST
 * is the block the phone's block table lists first (sieffs_config_t.scan_first);
 * SIEFFSIMG_ID_LIMIT the ids the firmware's index holds for the volume (sieffs_config_t.id_limit).
 * SGOLD edits require SIEFFSIMG_SGOLD_OUT naming a new image. The source always stays read-only.
 * SIEFFSIMG_CUT=N cuts the power after N flash operations (programs and erases, the mount's
 * included): every one after fails, and the image is written back as the cut left it; the tool
 * tells how many operations ran.
 */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sieffs.h"

#define SLOTS 131072u
#define BLOCKS 2048u

static uint32_t keys[SLOTS], vals[SLOTS];
static sieffs_block_t blocks[BLOCKS];
static uint8_t scratch[16384], piece[8192]   /* two pieces: one to compose in, one for the bytes waiting */;
static sieffs_volume_t vol;

typedef struct image {
	uint8_t *data;
	FILE *file;
	const char *output;
	long size;
	uint32_t *blocks;   /* where each block is in the image: SIEFFSIMG_MAP, else one run from OFFSET */
} image_t;

/* SIEFFSIMG_IO reports flash bytes for get/put, excluding the mount. */
static unsigned long long read_bytes, programmed_bytes, erases;

static void report_io(void) {
	if (getenv("SIEFFSIMG_IO"))
		printf("%llu %llu %llu\n", read_bytes, programmed_bytes, erases);
}

/* SIEFFSIMG_CUT: the flash operations (programs and erases) that may run before the power is
 * cut; from then on each fails, and the image is saved as the cut left it. */
static long cut_at = -1, flash_ops;
static int cut_hit;
static image_t *saved_im;

static int cut_now(void) {
	if (cut_at >= 0 && flash_ops >= cut_at) {
		cut_hit = 1;
		return 1;
	}
	flash_ops++;
	return 0;
}

/* The driver's offset, in the volume, to one in the image. */
static uint32_t at(sieffs_flash_t *f, uint32_t off) {
	image_t *im = f->ctx;
	return im->blocks[off / f->block_size] + off % f->block_size;
}

static int img_read(sieffs_flash_t *f, uint32_t off, void *buf, uint32_t len) {
	image_t *im = f->ctx;
	off = at(f, off);
	if (off + len > (uint32_t)im->size)
		return -1;
	read_bytes += len;
	memcpy(buf, im->data + off, len);
	return 0;
}

static int img_program(sieffs_flash_t *f, uint32_t off, const void *buf, uint32_t len) {
	image_t *im = f->ctx;
	const uint8_t *b = buf;
	if (cut_now())
		return -1;
	/* The flash programs words, as tests/nor_sim.c takes them. */
	if ((off | len) & 1) {
		fprintf(stderr, "sieffsimg: program of %u bytes at 0x%x is not made of words\n", len, off);
		return -1;
	}
	off = at(f, off);
	if (off + len > (uint32_t)im->size)
		return -1;
	for (uint32_t i = 0; i < len; i++)
		if ((im->data[off + i] & b[i]) != b[i]) {
			fprintf(stderr, "sieffsimg: a program would set a bit at 0x%x\n", off + i);
			return -1;
		}
	programmed_bytes += len;
	memcpy(im->data + off, b, len);
	return 0;
}

static int img_erase(sieffs_flash_t *f, uint32_t block) {
	image_t *im = f->ctx;
	if (cut_now())
		return -1;
	uint32_t off = im->blocks[block];
	if (off + f->block_size > (uint32_t)im->size)
		return -1;
	erases++;
	memset(im->data + off, 0xFF, f->block_size);
	return 0;
}

static int fail(const char *what, int r) {
	fprintf(stderr, "sieffsimg: %s -> %d\n", what, r);
	return 1;
}

/* Never open a truncated prefix of a requested source or destination. */
static void join_path(char *out, size_t cap, const char *base, const char *entry) {
	size_t a = strlen(base), b = strlen(entry);
	int slash = a && base[a - 1] != '/';
	if (a + slash + b >= cap)
		exit(fail("path too long", SIEFFS_ERR_NAMETOOLONG));
	memcpy(out, base, a);
	if (slash)
		out[a++] = '/';
	memcpy(out + a, entry, b + 1);
}

static void list(const char *path) {
	sieffs_dir_t d;
	sieffs_dirent_t e;
	char child[SIEFFS_PATH_MAX];
	int r = sieffs_opendir(&vol, path, &d);
	if (r)
		exit(fail("open directory", r));
	while ((r = sieffs_readdir(&d, &e)) > 0) {
		join_path(child, sizeof(child), path, e.name);
		printf("%s\t%u\t%s\n", child, e.size, e.is_dir ? "d" : "f");
		if (e.is_dir)
			list(child);
	}
	sieffs_closedir(&d);
	if (r < 0)
		exit(fail("read directory", r));
}

/* Every file with a checksum of its bytes: PATH, size, FNV-1a. */
static uint32_t fnv(const uint8_t *b, uint32_t n, uint32_t h) {
	for (uint32_t i = 0; i < n; i++)
		h = (h ^ b[i]) * 16777619u;
	return h;
}

static void hashes(const char *path) {
	sieffs_dir_t d;
	sieffs_dirent_t e;
	char child[SIEFFS_PATH_MAX];
	int r = sieffs_opendir(&vol, path, &d);
	if (r)
		exit(fail("open directory", r));
	while ((r = sieffs_readdir(&d, &e)) > 0) {
		join_path(child, sizeof(child), path, e.name);
		if (e.is_dir) {
			hashes(child);
		} else {
			sieffs_file_t f;
			uint32_t h = 2166136261u, size = 0;
			int n;
			if (sieffs_open(&vol, child, SIEFFS_O_RDONLY, NULL, &f)) {
				printf("%s\tERROR\n", child);
				continue;
			}
			while ((n = sieffs_read(&f, piece, sizeof(piece))) > 0)
				h = fnv(piece, (uint32_t)n, h), size += (uint32_t)n;
			sieffs_close(&f);
			printf("%s\t%u\t%08x%s\n", child, size, n < 0 ? 0 : h, n < 0 ? "\tREADERROR" : "");
		}
	}
	sieffs_closedir(&d);
	if (r < 0)
		exit(fail("read directory", r));
}

/* Writes one file of the host into the volume. */
static int put_file(const char *path, const char *host) {
	FILE *in = fopen(host, "rb");
	sieffs_file_t f;
	uint8_t *buf;
	long n;
	int r;

	if (!in)
		return fail("open the input", -1);
	r = sieffs_open(&vol, path, SIEFFS_O_WRONLY | SIEFFS_O_CREAT | SIEFFS_O_TRUNC, piece, &f);
	if (r) {
		fclose(in);
		return fail("open", r);
	}
	buf = malloc(65536);
	while ((n = (long)fread(buf, 1, 65536, in)) > 0) {
		r = sieffs_write(&f, buf, (uint32_t)n);
		if (r != n) {
			fclose(in);
			free(buf);
			return fail("write", r);
		}
	}
	r = ferror(in) ? -1 : 0;
	fclose(in);
	free(buf);
	if (r)
		return fail("read the input", r);
	r = sieffs_close(&f);
	return r ? fail("close", r) : 0;
}

/* The tree of a host directory under path, depth first. */
static int put_tree(const char *path, const char *host) {
	DIR *d = opendir(host);
	struct dirent *e;
	char child[SIEFFS_PATH_MAX], name[1024];
	int r = 0;

	if (!d)
		return fail("open the directory", -1);
	while (!r && (e = readdir(d))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		join_path(name, sizeof(name), host, e->d_name);
		join_path(child, sizeof(child), path, e->d_name);
		if (e->d_type == DT_DIR) {
			r = sieffs_mkdir(&vol, child);
			if (!r)
				r = put_tree(child, name);
		} else if (e->d_type == DT_REG) {
			r = put_file(child, name);
		}
		if (r)
			fprintf(stderr, "sieffsimg: %s -> %d\n", child, r);
	}
	closedir(d);
	return r;
}

static int save(image_t *im) {
	if (getenv("SIEFFSIMG_RO"))
		return 0;
	if (im->output) {
		FILE *out = fopen(im->output, "wbx");
		if (!out)
			return fail("create new SGOLD image", -1);
		int bad = fwrite(im->data, 1, (size_t)im->size, out) != (size_t)im->size;
		if (fclose(out) || bad) {
			remove(im->output);
			return fail("write SGOLD image", -1);
		}
		return 0;
	}
	if (fseek(im->file, 0, SEEK_SET) || fwrite(im->data, 1, (size_t)im->size, im->file) != (size_t)im->size)
		return fail("write the image", -1);
	return 0;
}

static void at_exit(void) {
	if (cut_at < 0)
		return;
	fprintf(stderr, "sieffsimg: %ld flash operations%s\n", flash_ops, cut_hit ? ", then the cut" : "");
	if (cut_hit && saved_im)
		save(saved_im);
}

static uint32_t number(const char *s) {
	char *end;
	errno = 0;
	unsigned long long value = strtoull(s, &end, 0);
	if (errno || end == s || *end || value > UINT32_MAX || *s < '0' || *s > '9')
		exit(fail("invalid numeric argument", -1));
	return (uint32_t)value;
}

int main(int argc, char **argv) {
	static image_t im;
	sieffs_flash_t flash;
	sieffs_config_t cfg;
	sieffs_stat_t st;
	sieffs_file_t f;
	FILE *other;
	long n;
	int r, ro = getenv("SIEFFSIMG_RO") != NULL;
	uint8_t *buf;

	if (argc < 9) {
		fprintf(stderr, "usage: sieffsimg IMAGE OFFSET BLOCK_SIZE NBLOCKS ELKA|SGOLD2|SGOLD NAME CHUNK COMMAND [ARGS]\n");
		return 2;
	}
	/* A file identity probe must not replay the very operation being checked. */
	if (!strcmp(argv[8], "file-id"))
		ro = 1;
	const char *output = getenv("SIEFFSIMG_SGOLD_OUT");
	int incompatible = ro;
#ifndef SIEFFS_TEST_SGOLD_CUTS
	/* Only the private emulator fault injector may emit a torn output.
	 * The ordinary editing tool never produces one intentionally. */
	incompatible |= getenv("SIEFFSIMG_CUT") != NULL;
#endif
	if (output && (!*output || strcmp(argv[5], "SGOLD") || incompatible))
		return fail("SGOLD output requires SGOLD without RO or CUT", -1);
	if (!strcmp(argv[5], "SGOLD"))
		ro = !output;
	else if (strcmp(argv[5], "ELKA") && strcmp(argv[5], "SGOLD2"))
		return fail("unknown layout", -1);
	memset(&im, 0, sizeof(im));
	memset(&flash, 0, sizeof(flash));
	memset(&cfg, 0, sizeof(cfg));
	im.output = output;
	im.file = fopen(argv[1], ro || output ? "rb" : "r+b");
	if (!im.file || fseek(im.file, 0, SEEK_END) || (im.size = ftell(im.file)) < 0)
		return fail("open the image", -1);
	im.data = malloc((size_t)im.size);
	if (!im.data || fseek(im.file, 0, SEEK_SET) || fread(im.data, 1, (size_t)im.size, im.file) != (size_t)im.size)
		return fail("read the image", -1);
	flash.ctx = &im;
	saved_im = &im;
	cut_at = getenv("SIEFFSIMG_CUT") ? strtol(getenv("SIEFFSIMG_CUT"), NULL, 0) : -1;
	atexit(at_exit);
	flash.read = img_read;
	flash.program = img_program;
	flash.erase = img_erase;
	flash.base = number(argv[2]);
	flash.block_size = number(argv[3]);
	flash.nblocks = number(argv[4]);
	if (!flash.nblocks || flash.nblocks > BLOCKS || !flash.block_size || im.size > UINT32_MAX ||
	    (uint64_t)flash.nblocks * flash.block_size > (uint64_t)im.size)
		return fail("invalid volume geometry", -1);
	/* Reject short maps instead of silently assuming a contiguous tail. */
	const char *map = getenv("SIEFFSIMG_MAP");
	FILE *mf = map ? fopen(map, "r") : NULL;
	if (map && !mf)
		return fail("open the block map", -1);
	im.blocks = malloc(flash.nblocks * sizeof(uint32_t));
	if (!im.blocks)
		return fail("allocate block map", -1);
	for (uint32_t i = 0; i < flash.nblocks; i++) {
		unsigned long long pos = (uint64_t)flash.base + i * flash.block_size;
		if (mf && fscanf(mf, "%llx", &pos) != 1)
			return fail("incomplete block map", -1);
		if (pos > (uint64_t)im.size - flash.block_size)
			return fail("block outside image", -1);
		for (uint32_t k = 0; k < i; k++)
			if (pos < im.blocks[k] + flash.block_size && im.blocks[k] < pos + flash.block_size)
				return fail("overlapping blocks", -1);
		im.blocks[i] = (uint32_t)pos;
	}
	if (mf) {
		char extra;
		if (output && fscanf(mf, " %c", &extra) != EOF)
			return fail("extra map entries", -1);
		fclose(mf);
	}
	cfg.layout = !strcmp(argv[5], "ELKA") ? SIEFFS_LAYOUT_ELKA :
	             !strcmp(argv[5], "SGOLD") ? SIEFFS_LAYOUT_SGOLD : SIEFFS_LAYOUT_SGOLD2;
	cfg.name = argv[6];
	cfg.chunk_size = number(argv[7]);
	cfg.index.keys = keys;
	cfg.index.vals = vals;
	cfg.index.n = SLOTS;
	cfg.blocks = blocks;
	cfg.scratch = scratch;
	cfg.scratch_size = sizeof(scratch);
	/* The block the phone's table lists first (W4): 32 for the S75's FFS_0 mapped from 0xA1C00000. */
	cfg.scan_first = getenv("SIEFFSIMG_SCAN_FIRST") ? (uint32_t)strtoul(getenv("SIEFFSIMG_SCAN_FIRST"), NULL, 0) : 0;
	cfg.readonly = (uint8_t)(ro != 0);
	cfg.id_limit = getenv("SIEFFSIMG_ID_LIMIT") ? (uint32_t)strtoul(getenv("SIEFFSIMG_ID_LIMIT"), NULL, 0) : 0;
	cfg.sgold_write = output != NULL;
	r = sieffs_mount(&vol, &flash, &cfg);
	if (r)
		return fail("mount", r);
	if (!strcmp(argv[8], "ls")) {
		list(argc > 9 ? argv[9] : "/");
		return 0;
	}
	if (!strcmp(argv[8], "hash")) {
		hashes(argc > 9 ? argv[9] : "/");
		return 0;
	}
	if (!strcmp(argv[8], "info") || !strcmp(argv[8], "obex-info")) {
		uint32_t total, freeb;
		if (!strcmp(argv[8], "obex-info"))
			sieffs_obex_space(&vol, &total, &freeb);
		else
			sieffs_statvfs(&vol, &total, &freeb);
		printf("formatted %d readonly %d records %u chunk %u total %u free %u repairs %u mended %u\n",
		       sieffs_formatted(&vol), vol.readonly, vol.nrecords, vol.chunk_size, total, freeb, vol.repairs, vol.mended);
		return 0;
	}
	if (!strcmp(argv[8], "file-id") && argc == 10) {
		if ((r = sieffs_open(&vol, argv[9], SIEFFS_O_RDONLY, NULL, &f)))
			return fail("open", r);
		uint32_t id = f.id;
		if ((r = sieffs_close(&f)))
			return fail("close", r);
		printf("%u\n", id);
		return 0;
	}
	if (!strcmp(argv[8], "stat") && argc == 10) {
		if ((r = sieffs_stat(&vol, argv[9], &st)))
			return fail("stat", r);
		printf("size %u attributes %04x time %08x\n", st.size, st.attributes, st.time);
		return 0;
	}
	read_bytes = programmed_bytes = erases = 0;
	if (!strcmp(argv[8], "get") && argc == 11) {
		r = sieffs_open(&vol, argv[9], SIEFFS_O_RDONLY, NULL, &f);
		if (r)
			return fail("open", r);
		other = fopen(argv[10], ro || output ? "wbx" : "wb");
		if (!other)
			return fail("create the output file", -1);
		buf = malloc(65536);
		if (!buf)
			return fail("allocate", -1);
		while ((n = sieffs_read(&f, buf, 65536)) > 0) {
			if (fwrite(buf, 1, (size_t)n, other) != (size_t)n) {
				n = SIEFFS_ERR_IO;
				break;
			}
		}
		free(buf);
		sieffs_close(&f);
		if (fclose(other))
			return fail("close output", -1);
		report_io();
		return n < 0 ? fail("read", (int)n) : 0;
	}
	if (ro) {
		fprintf(stderr, "sieffsimg: image opened read-only\n");
		return 1;
	}
	if (!strcmp(argv[8], "format") && (argc == 9 || (argc == 11 && !strcmp(argv[9], "tree")))) {
		if ((r = sieffs_format(&vol)))
			return fail("format", r);
		if (argc == 11 && put_tree("/", argv[10]))
			return 1;
		return save(&im);
	}
	if (!strcmp(argv[8], "tree") && argc == 10) {
		if (put_tree("/", argv[9]))
			return 1;
		return save(&im);
	}
	if (!strcmp(argv[8], "put") && argc == 11) {
		if (put_file(argv[9], argv[10]))
			return 1;
		report_io();
	} else if (!strcmp(argv[8], "mkdir") && argc == 10) {
		if ((r = sieffs_mkdir(&vol, argv[9])))
			return fail("mkdir", r);
	} else if (!strcmp(argv[8], "rm") && argc == 10) {
		if ((r = sieffs_unlink(&vol, argv[9])) && (r = sieffs_rmdir(&vol, argv[9])))
			return fail("rm", r);
	} else if (!strcmp(argv[8], "mv") && argc == 11) {
		if ((r = sieffs_rename(&vol, argv[9], argv[10])))
			return fail("mv", r);
	} else if (!strcmp(argv[8], "gc")) {
		if ((r = sieffs_gc(&vol, 0)) < 0)
			return fail("gc", r);
		printf("reclaimed %d\n", r);
	} else {
		fprintf(stderr, "sieffsimg: unknown command\n");
		return 2;
	}
	return save(&im);
}
