/* SPDX-License-Identifier: MIT */
/* Build a new SGOLD test volume in memory. No existing image or NOR device is opened. */
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include "sieffs_internal.h"

enum { BLOCK = 131072, PIECE = 1024, DIR_BYTES = 128, END = 0xffff };
static uint8_t *image;
static unsigned blocks, current, front = 16, back = BLOCK, next_id = 10;

static _Noreturn void fail(const char *what) {
	fprintf(stderr, "sgold-pack: %s\n", what);
	exit(1);
}

static void half(uint8_t *p, unsigned value) {
	p[0] = value;
	p[1] = value >> 8;
}

static void word(uint8_t *p, unsigned value) {
	half(p, value);
	half(p + 2, value >> 16);
}

static unsigned allocate_pair(void) {
	if (next_id > 0xfffc)
		fail("no more object IDs");
	next_id += 2;
	return next_id - 2;
}

/* Populate the final packed representation directly, reserving one spare block
 * and the erased FIT terminator in each block. This is not a NOR write sequence. */
static uint8_t *record(unsigned id, unsigned len) {
	if (front + len + 32 > back) {
		if (++current >= blocks - 1)
			fail("volume is full");
		front = 16;
		back = BLOCK;
	}
	uint8_t *base = image + current * BLOCK;
	uint8_t *data = base + front;
	back -= 16;
	word(base + back, 0xffffffc0);
	word(base + back + 4, id);
	word(base + back + 8, len);
	word(base + back + 12, front);
	front += len;
	return data;
}

static void format(const char *name) {
	image = malloc(blocks * BLOCK);
	if (!image)
		fail("out of memory");
	memset(image, 0xff, blocks * BLOCK);
	for (unsigned i = 0; i < blocks; i++) {
		uint8_t *p = image + i * BLOCK;
		memset(p, 0, 8);
		memcpy(p, name, strlen(name));
		half(p + 8, 1);
		word(p + 12, 0xfffffff0);
	}
	uint8_t *p = record(0, 16);
	unsigned fields[] = {0x300, PIECE, 32, DIR_BYTES, 16, 80, 128};
	unsigned check = 0;
	for (unsigned i = 0; i < 7; i++) {
		check ^= fields[i];
		half(p + 2 * i, fields[i]);
	}
	half(p + 14, check);
	record(1, 80);
}

static uint8_t *header(unsigned id, unsigned parent, unsigned attr, unsigned prev, const char *name) {
	unsigned len = name ? strlen(name) + 1 : 0;
	uint8_t *p = record(id, 16 + len);
	half(p, id);
	half(p + 2, parent);
	word(p + 4, 0x00210000); /* 1980-01-01 */
	half(p + 8, id + 1);
	half(p + 10, attr);
	half(p + 12, prev);
	half(p + 14, END);
	if (name)
		memcpy(p + 16, name, len);
	return p;
}

static uint8_t *extend(uint8_t *last, unsigned *id, unsigned parent, unsigned attr) {
	unsigned prev = *id;
	*id = allocate_pair();
	half(last + 14, *id);
	return header(*id, parent, attr, prev, NULL);
}

static unsigned encode(const char *name, char encoded[130]) {
	sieffs_name_t units;
	unsigned len = strlen(name);
	int utf8 = 0;
	for (unsigned i = 0; i < len; i++)
		utf8 |= (unsigned char)name[i] >= 128;
	if (len + utf8 > 128 || nm_from_utf8_n(name, len, &units) || !obj_valid_name(&units))
		fail("invalid or overlong filename");
	if (utf8)
		encoded[0] = 0x1f;
	memcpy(encoded + utf8, name, len + 1);
	unsigned sum = 0, prev = 0;
	for (unsigned i = 0; encoded[i]; i++) {
		unsigned c = (unsigned char)encoded[i];
		if (c >= 'a' && c <= 'z')
			c -= 'a' - 'A';
		sum += sieffs_hash_table[c & 63] ^ (c << (prev & 7));
		prev = c;
	}
	unsigned hash = sum % 64567;
	return hash ? hash : 1;
}

static void regular(const char *path, const char *name, unsigned parent, unsigned id) {
	FILE *f = fopen(path, "rb");
	if (!f)
		fail("cannot open source file");
	uint8_t *last = header(id, parent, 0, END, name);
	uint8_t buf[PIECE];
	size_t len;
	int first = 1;
	while ((len = fread(buf, 1, sizeof(buf), f)) != 0) {
		if (!first)
			last = extend(last, &id, parent, 0);
		memcpy(record(id + 1, len), buf, len);
		first = 0;
	}
	if (ferror(f) || fclose(f))
		fail("cannot read source file");
}

static int visible(const struct dirent *e) {
	return strcmp(e->d_name, ".") && strcmp(e->d_name, "..");
}

static int compare(const struct dirent **a, const struct dirent **b) {
	return strcasecmp((*a)->d_name, (*b)->d_name);
}

static void directory(const char *path, const char *name, unsigned parent, unsigned root,
                      unsigned depth, unsigned path_len) {
	struct dirent **items;
	int n = scandir(path, &items, visible, compare);
	if (n < 0)
		fail("cannot list source directory");
	unsigned id = root;
	unsigned attr = root == 6 ? 0x8010 : 0x10;
	uint8_t *last = header(id, parent, attr, END, name);
	uint8_t *entries = record(id + 1, DIR_BYTES);
	for (int i = 0; i < n; i++) {
		if (i && !strcasecmp(items[i - 1]->d_name, items[i]->d_name))
			fail("duplicate name after ASCII folding");
		if (i && !(i % 32)) {
			last = extend(last, &id, parent, attr);
			entries = record(id + 1, DIR_BYTES);
		}
		char encoded[130];
		const char *base = items[i]->d_name;
		unsigned len = path_len + 1 + strlen(base);
		if (len >= SIEFFS_PATH_MAX || depth >= PATH_DEPTH)
			fail("source path exceeds SGOLD reader limits");
		unsigned hash = encode(base, encoded);
		size_t size = strlen(path) + strlen(base) + 2;
		char *child = malloc(size);
		if (!child)
			fail("out of memory");
		snprintf(child, size, "%s/%s", path, base);
		struct stat st;
		if (lstat(child, &st))
			fail("cannot stat source entry");
		unsigned object = allocate_pair();
		half(entries + 4 * (i % 32), object);
		half(entries + 4 * (i % 32) + 2, hash);
		if (S_ISDIR(st.st_mode))
			directory(child, encoded, root, object, depth + 1, len);
		else if (S_ISREG(st.st_mode))
			regular(child, encoded, root, object);
		else
			fail("only regular files and directories are supported");
		free(child);
	}
	for (int i = 0; i < n; i++)
		free(items[i]);
	free(items);
}

int main(int argc, char **argv) {
	if (argc != 5)
		fail("usage: sgold-pack DIRECTORY NEW_IMAGE FFS|FFS_B|FFS_C BLOCKS");
	if (strcmp(argv[3], "FFS") && strcmp(argv[3], "FFS_B") && strcmp(argv[3], "FFS_C"))
		fail("unknown SGOLD volume");
	char *end;
	unsigned long n = strtoul(argv[4], &end, 10);
	if (*end || n < 2 || n > MAX_BLOCKS)
		fail("invalid block count");
	blocks = (unsigned)n;
	struct stat st;
	if (lstat(argv[1], &st) || !S_ISDIR(st.st_mode))
		fail("expected a source directory");
	format(argv[3]);
	directory(argv[1], "\\", 6, 6, 0, 0);
	FILE *f = fopen(argv[2], "wbx");
	if (!f)
		fail("cannot create new output file");
	int ok = fwrite(image, BLOCK, blocks, f) == blocks;
	free(image);
	if (fclose(f) || !ok)
		fail("failed to write image");
	return 0;
}
