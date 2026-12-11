/* SPDX-License-Identifier: MIT */
/*
 * T13: open handles against namespace changes. T14: several handles on one file.
 * Every scenario ends with its handles closed and the volume checked: image clean, firmware
 * boots and changes nothing, remount the same, the files it does not touch as they were.
 */
#include <stdlib.h>
#include <string.h>
#include "tests.h"

typedef struct hctx {
	env_t e;
	char ctx[200];
	uint8_t a[13000], b[13000];
} hctx_t;

static sieffs_volume_t *V(hctx_t *t) {
	return &t->e.ram->vol;
}

static sieffs_file_t *F(hctx_t *t, int i) {
	return &t->e.ram->files[i];
}

static int OPEN(hctx_t *t, int i, const char *p, int flags) {
	return sieffs_open(V(t), p, flags, t->e.ram->pieces[i], F(t, i));
}

/* A documented outcome: success or one of the library's codes. */
static int documented(int rc) {
	return rc >= 0 || (rc <= SIEFFS_ERR_IO && rc >= SIEFFS_ERR_BUSY);
}

static int read_all(hctx_t *t, const char *p, uint8_t *buf, uint32_t cap) {
	sieffs_file_t *f = F(t, ENV_FILES - 2);
	if (sieffs_open(V(t), p, SIEFFS_O_RDONLY, NULL, f))
		return -1;
	int n = sieffs_read(f, buf, cap);
	sieffs_close(f);
	return n;
}

static int file_is(hctx_t *t, const char *p, const uint8_t *want, uint32_t size) {
	static uint8_t buf[20000];
	int n = read_all(t, p, buf, sizeof(buf));
	return n == (int)size && !memcmp(buf, want, size);
}

static void begin(hctx_t *t, int layout, uint32_t size, int small_ids, const char *what) {
	env_cfg_t c = env_default((sieffs_layout_t)layout);
	if (small_ids)
		c.id_limit = 0x40;
	env_init(&t->e, &c);
	snprintf(t->ctx, sizeof(t->ctx), "%s %s, files of %u bytes", what, bb_layout_name(layout), size);
	tag_fill(t->a, sizeof(t->a), 501, 1, 0);
	tag_fill(t->b, sizeof(t->b), 502, 1, 0);
	CHECK(!env_format_fresh(&t->e), "%s: format", t->ctx);
	CHECK(!sieffs_mkdir(V(t), "/d"), "%s: mkdir", t->ctx);
	CHECK(!env_put(&t->e, "/f", t->a, size), "%s: put /f", t->ctx);
	CHECK(!env_put(&t->e, "/keep", t->b, 777), "%s: put /keep", t->ctx);
}

static void end(hctx_t *t) {
	char why[300];
	CHECK(file_is(t, "/keep", t->b, 777), "%s: /keep, which the scenario does not touch, changed", t->ctx);
	if (env_image_problem(&t->e, why, sizeof(why), NULL))
		bb_fail(__FILE__, __LINE__, "%s: %s", t->ctx, why);
	env_rules_ok(&t->e, t->ctx);
	env_remount_check(&t->e, t->ctx);
	env_unmount(&t->e);
	t5_hook(&t->e, t->ctx);
	env_free(&t->e);
}

/* 1. unlink of a file open for writing, writes and a close through the handle; then a new file
 * on the freed ids, intact after the old handle's close. A reader never sees the new file. */
static void t13_unlink(hctx_t *t, int layout, uint32_t size, int pending) {
	begin(t, layout, size, 1, pending ? "T13.1 unlink of a file being written, data pending" : "T13.1 unlink of a file being written");
	CHECK(!OPEN(t, 0, "/f", SIEFFS_O_RDWR), "%s: open", t->ctx);
	CHECK(!OPEN(t, 1, "/f", SIEFFS_O_RDONLY), "%s: open a reader", t->ctx);
	if (pending)
		sieffs_write(F(t, 0), t->b, 50);
	int rc = sieffs_unlink(V(t), "/f");
	CHECK(documented(rc), "%s: unlink returned %d", t->ctx, rc);
	int w = sieffs_write(F(t, 0), t->b + 100, 300);
	CHECK(documented(w), "%s: write after the unlink returned %d", t->ctx, w);
	for (int i = 0; i < 6; i++) {
		char p[16];
		snprintf(p, sizeof(p), "/n%d", i);
		CHECK(!env_put(&t->e, p, t->b + 1000 * (unsigned)i, 1500), "%s: a new file on the freed ids", t->ctx);
	}
	uint8_t buf[600];
	sieffs_seek(F(t, 1), 0, SIEFFS_SEEK_SET);
	int n = sieffs_read(F(t, 1), buf, sizeof(buf));
	CHECK(n < 0 || !memcmp(buf, t->a, (size_t)(n < (int)size ? n : (int)size)), "%s: the reader of the unlinked file read other bytes (%d)", t->ctx,
	      n);
	int c0 = sieffs_close(F(t, 0)), c1 = sieffs_close(F(t, 1));
	CHECK(documented(c0) && documented(c1), "%s: close returned %d, %d", t->ctx, c0, c1);
	for (int i = 0; i < 6; i++) {
		char p[16];
		snprintf(p, sizeof(p), "/n%d", i);
		CHECK(file_is(t, p, t->b + 1000 * (unsigned)i, 1500), "%s: %s, written on the freed ids, is damaged by the old handle's close", t->ctx, p);
	}
	sieffs_stat_t st;
	if (rc == 0)
		CHECK(sieffs_stat(V(t), "/f", &st) == SIEFFS_ERR_NOENT, "%s: the unlinked file is back after its handle's close", t->ctx);
	end(t);
}

/* 2. rename of a file open for writing (same directory, another one), then write + close: the
 * file is under its new name with what was written. */
static void t13_rename(hctx_t *t, int layout, uint32_t size, const char *to) {
	begin(t, layout, size, 0, "T13.2 rename of a file being written");
	CHECK(!OPEN(t, 0, "/f", SIEFFS_O_RDWR), "%s: open", t->ctx);
	sieffs_write(F(t, 0), t->b, 40);
	int rc = sieffs_rename(V(t), "/f", to);
	CHECK(documented(rc), "%s: rename returned %d", t->ctx, rc);
	sieffs_seek(F(t, 0), 0, SIEFFS_SEEK_END);
	CHECK(sieffs_write(F(t, 0), t->b + 40, 10) == 10, "%s: write", t->ctx);
	CHECK(!sieffs_close(F(t, 0)), "%s: close", t->ctx);
	if (rc == 0) {
		uint8_t want[13000];
		uint32_t n = size > 40 ? size : 40;
		memcpy(want, t->a, size);
		memcpy(want, t->b, 40);
		memcpy(want + n, t->b + 40, 10);
		sieffs_stat_t st;
		CHECK(sieffs_stat(V(t), "/f", &st) == SIEFFS_ERR_NOENT, "%s (to %s): the close put the old name back", t->ctx, to);
		CHECK(file_is(t, to, want, n + 10), "%s (to %s): the file under its new name lacks what was written", t->ctx, to);
	}
	end(t);
}

/* 3. set_attr / set_time on a file open for writing, then close: the change stays. */
static void t13_attr(hctx_t *t, int layout, uint32_t size) {
	sieffs_stat_t st;
	begin(t, layout, size, 0, "T13.3 set_attr of a file being written");
	CHECK(!OPEN(t, 0, "/f", SIEFFS_O_RDWR), "%s: open", t->ctx);
	sieffs_write(F(t, 0), t->b, 60);
	CHECK(!sieffs_set_attr(V(t), "/f", SIEFFS_ATTR_READONLY), "%s: set_attr", t->ctx);
	CHECK(!sieffs_set_time(V(t), "/f", 0x5A5A1234), "%s: set_time", t->ctx);
	sieffs_set_clock(V(t), 0x4B4B4321);
	CHECK(!sieffs_close(F(t, 0)), "%s: close", t->ctx);
	CHECK(!sieffs_stat(V(t), "/f", &st), "%s: stat", t->ctx);
	CHECK(st.attributes & SIEFFS_ATTR_READONLY, "%s: the close undid set_attr (attr 0x%x)", t->ctx, st.attributes);
	/* The close writes the file: it takes the clock's time (differences.md, "Time"). */
	CHECK(st.time == 0x4B4B4321, "%s: the close left the time 0x%x, not the clock's", t->ctx, st.time);
	end(t);
}

/* 4. rmdir / rename of a directory being read; a directory renamed into its own subtree. */
static void t13_dirs(hctx_t *t, int layout) {
	sieffs_dirent_t de;
	begin(t, layout, 100, 0, "T13.4 a directory being read");
	CHECK(!sieffs_mkdir(V(t), "/d/s"), "%s: mkdir", t->ctx);
	CHECK(!sieffs_mkdir(V(t), "/e"), "%s: mkdir", t->ctx);
	sieffs_dir_t *d = &t->e.ram->dirs[0];
	CHECK(!sieffs_opendir(V(t), "/e", d), "%s: opendir", t->ctx);
	int rc = sieffs_rmdir(V(t), "/e");
	CHECK(documented(rc), "%s: rmdir returned %d", t->ctx, rc);
	for (int i = 0; i < 40; i++) {
		char p[16];
		snprintf(p, sizeof(p), "/x%d", i);
		env_put(&t->e, p, t->a, 30);
	}
	int n = 0;
	while (n < 100 && (rc = sieffs_readdir(d, &de)) == 1)
		n++;
	CHECK(rc <= 0 && n == 0, "%s: readdir of a removed directory returned %d entries", t->ctx, n);
	sieffs_closedir(d);
	CHECK(!sieffs_opendir(V(t), "/d", d), "%s: opendir", t->ctx);
	rc = sieffs_rename(V(t), "/d", "/D2");
	CHECK(documented(rc), "%s: rename returned %d", t->ctx, rc);
	while (n < 100 && sieffs_readdir(d, &de) == 1)
		n++;
	sieffs_closedir(d);
	CHECK(sieffs_rename(V(t), "/D2", "/D2/s/in") == SIEFFS_ERR_INVAL, "%s: a directory renamed into its own subtree", t->ctx);
	CHECK(sieffs_rename(V(t), "/D2", "/D2/in") == SIEFFS_ERR_INVAL, "%s: a directory renamed into itself", t->ctx);
	end(t);
}

/* 5. readdir while entries are created and deleted in the directory: each entry there
 * throughout is returned exactly once. */
static void t13_readdir(hctx_t *t, int layout) {
	sieffs_dirent_t de;
	char seen[64] = {0};
	begin(t, layout, 10, 0, "T13.5 readdir while the directory changes");
	for (int i = 0; i < 40; i++) {
		char p[16];
		snprintf(p, sizeof(p), "/d/k%02d", i);
		env_put(&t->e, p, t->a, 10);
	}
	sieffs_dir_t *d = &t->e.ram->dirs[0];
	CHECK(!sieffs_opendir(V(t), "/d", d), "%s: opendir", t->ctx);
	int step = 0, rc;
	while ((rc = sieffs_readdir(d, &de)) == 1) {
		int k;
		if (sscanf(de.name, "k%d", &k) == 1 && k >= 0 && k < 40)
			seen[k]++;
		char p[16];
		snprintf(p, sizeof(p), "/d/t%02d", step);
		env_put(&t->e, p, t->a, 5);
		if (step >= 3) {
			snprintf(p, sizeof(p), "/d/t%02d", step - 3);
			sieffs_unlink(V(t), p);
		}
		if (++step > 200)
			break;
	}
	CHECK(rc == 0, "%s: readdir returned %d", t->ctx, rc);
	sieffs_closedir(d);
	for (int k = 0; k < 40; k++)
		CHECK(seen[k] == 1, "%s: k%02d, there throughout, returned %d times", t->ctx, k, seen[k]);
	end(t);
}

/* 6. format / unmount with handles open: what the handles do afterwards is not decided; the
 * volume is not damaged by it. */
static void t13_unmount(hctx_t *t, int layout, int format) {
	begin(t, layout, 3000, 0, format ? "T13.6 format with handles open" : "T13.6 unmount with handles open");
	CHECK(!OPEN(t, 0, "/f", SIEFFS_O_RDWR), "%s: open", t->ctx);
	CHECK(!OPEN(t, 1, "/keep", SIEFFS_O_RDONLY), "%s: open", t->ctx);
	sieffs_write(F(t, 0), t->b, 100);
	int rc = format ? sieffs_format(V(t)) : sieffs_unmount(V(t));
	CHECK(documented(rc), "%s: returned %d", t->ctx, rc);
	if (rc == 0 && !format)
		t->e.ram->mounted = 0;
	env_mark_t m = env_mark(&t->e);
	uint8_t buf[100];
	int w = sieffs_write(F(t, 0), t->b, 100), r = sieffs_read(F(t, 1), buf, sizeof(buf));
	int c0 = sieffs_close(F(t, 0)), c1 = sieffs_close(F(t, 1));
	CHECK(documented(w) && documented(r) && documented(c0) && documented(c1), "%s: the handles returned %d %d %d %d", t->ctx, w, r, c0, c1);
	if (rc == 0 && !format)
		CHECK(env_writes_since(&t->e, m) == 0, "%s: the handles of an unmounted volume wrote %ld ops", t->ctx, env_writes_since(&t->e, m));
	if (!t->e.ram->mounted)
		CHECK(!env_mount(&t->e, 0), "%s: mount", t->ctx);
	if (format) {
		/* /keep is gone with the format, if it went through. */
		if (rc == 0)
			CHECK(!env_put(&t->e, "/keep", t->b, 777), "%s: put /keep", t->ctx);
	}
	end(t);
}

typedef struct unmount_arg {
	hctx_t *t;
	int layout, format;
} unmount_arg_t;

static void t13_unmount_child(void *p) {
	unmount_arg_t *u = p;
	t13_unmount(u->t, u->layout, u->format);
}

void t13_handles(void) {
	static hctx_t t;
	for (int layout = 0; layout < 2; layout++) {
		for (int big = 0; big < 2; big++) {
			uint32_t size = big ? 3 * 1024 + 100 : 100;
			t13_unlink(&t, layout, size, 0);
			t13_unlink(&t, layout, size, 1);
			t13_rename(&t, layout, size, "/g");
			t13_rename(&t, layout, size, "/d/g");
			t13_attr(&t, layout, size);
		}
		t13_dirs(&t, layout);
		t13_readdir(&t, layout);
		for (int format = 0; format < 2; format++) {
			unmount_arg_t u = {&t, layout, format};
			char what[80];
			snprintf(what, sizeof(what), "T13.6 %s with handles open, %s", format ? "format" : "unmount", bb_layout_name(layout));
			bb_isolated(what, t13_unmount_child, &u);
		}
	}
}

/* ------------------------------------------------------------------------------------------- */

void t14_random(void);

/* 1. a writer and readers: a reader opened after the writer's close sees the new content. */
static void t14_writer_reader(hctx_t *t, int layout) {
	uint8_t buf[6000];
	begin(t, layout, 2500, 0, "T14.1 a writer and readers");
	CHECK(!OPEN(t, 0, "/f", SIEFFS_O_RDWR), "%s: open", t->ctx);
	CHECK(!OPEN(t, 1, "/f", SIEFFS_O_RDONLY), "%s: open a reader", t->ctx);
	sieffs_seek(F(t, 0), 1000, SIEFFS_SEEK_SET);
	CHECK(sieffs_write(F(t, 0), t->b, 3000) == 3000, "%s: write", t->ctx);
	int n = sieffs_read(F(t, 1), buf, sizeof(buf));
	CHECK(n == 2500 || n == 4000, "%s: a reader opened before the write read %d bytes", t->ctx, n);
	for (int i = 0; i < n; i++) {
		uint8_t old = i < 2500 ? t->a[i] : 0, neu = i >= 1000 ? t->b[i - 1000] : t->a[i];
		if (buf[i] != old && buf[i] != neu && buf[i] != 0) {
			bb_fail(__FILE__, __LINE__, "%s: the reader's byte %d is %02x, neither old nor new", t->ctx, i, buf[i]);
			break;
		}
	}
	CHECK(!sieffs_close(F(t, 0)), "%s: close", t->ctx);
	uint8_t want[4000];
	memcpy(want, t->a, 1000);
	memcpy(want + 1000, t->b, 3000);
	CHECK(file_is(t, "/f", want, 4000), "%s: a reader opened after the close does not see the new content", t->ctx);
	sieffs_close(F(t, 1));
	end(t);
}

/* 2. two writers: the second open is BUSY (differences.md). */
static void t14_two_writers(hctx_t *t, int layout) {
	begin(t, layout, 2500, 0, "T14.2 two writers");
	CHECK(!OPEN(t, 0, "/f", SIEFFS_O_WRONLY), "%s: open", t->ctx);
	CHECK(OPEN(t, 1, "/f", SIEFFS_O_RDWR) == SIEFFS_ERR_BUSY, "%s: a second writing open is not BUSY", t->ctx);
	CHECK(OPEN(t, 1, "/F", SIEFFS_O_WRONLY | SIEFFS_O_TRUNC) == SIEFFS_ERR_BUSY, "%s: a second writing open by another case is not BUSY", t->ctx);
	CHECK(!sieffs_close(F(t, 0)), "%s: close", t->ctx);
	CHECK(!OPEN(t, 1, "/f", SIEFFS_O_RDWR), "%s: open after the first closed", t->ctx);
	CHECK(!sieffs_close(F(t, 1)), "%s: close", t->ctx);
	end(t);
}

/* 3. a writer reads its own pending data at every offset, seeks back, truncates below the
 * pending range, writes again. */
static void t14_own_pending(hctx_t *t, int layout, uint32_t chunk) {
	uint8_t want[8000], buf[8000];
	begin(t, layout, 0, 0, "T14.3 a writer reads its pending data");
	(void)chunk;
	CHECK(!OPEN(t, 0, "/f", SIEFFS_O_RDWR), "%s: open", t->ctx);
	CHECK(sieffs_write(F(t, 0), t->a, 2500) == 2500, "%s: write", t->ctx);
	memcpy(want, t->a, 2500);
	for (uint32_t off = 0; off < 2500; off += 97) {
		sieffs_seek(F(t, 0), (int32_t)off, SIEFFS_SEEK_SET);
		int n = sieffs_read(F(t, 0), buf, 200);
		uint32_t exp = 2500 - off < 200 ? 2500 - off : 200;
		CHECK(n == (int)exp && !memcmp(buf, want + off, exp), "%s: read %u at %u: %d", t->ctx, exp, off, n);
	}
	CHECK(!sieffs_truncate(F(t, 0), 1100), "%s: truncate", t->ctx);
	sieffs_seek(F(t, 0), 0, SIEFFS_SEEK_END);
	CHECK(sieffs_write(F(t, 0), t->b, 1500) == 1500, "%s: write", t->ctx);
	memcpy(want + 1100, t->b, 1500);
	CHECK(!sieffs_close(F(t, 0)), "%s: close", t->ctx);
	CHECK(file_is(t, "/f", want, 2600), "%s: the file is not what was written", t->ctx);
	end(t);
}

/* The header comment's rule, and what the driver does beside it (both pinned): the header on the
 * flash is the file's as it was opened until a flush; a writer's read and truncate write it. */
static void t14_header_rule(hctx_t *t, int layout) {
	sieffs_stat_t st;
	uint8_t buf[8];
	begin(t, layout, 300, 0, "T14 the header until a flush");
	CHECK(!OPEN(t, 0, "/f", SIEFFS_O_RDWR), "%s: open", t->ctx);
	sieffs_seek(F(t, 0), 0, SIEFFS_SEEK_END);
	sieffs_write(F(t, 0), t->b, 6);
	CHECK(!sieffs_stat(V(t), "/f", &st) && st.size == 300, "%s: after a write, stat shows %u, not the size it was opened with", t->ctx, st.size);
	sieffs_seek(F(t, 0), 0, SIEFFS_SEEK_SET);
	sieffs_read(F(t, 0), buf, 2);
	CHECK(!sieffs_stat(V(t), "/f", &st) && st.size == 300, "%s: after the writer's read, stat shows %u, not the size it was opened with (sieffs.h)",
	      t->ctx, st.size);
	sieffs_close(F(t, 0));
	/* A truncate writes the header (sieffs.h): a new file is listed from then on, not before. */
	CHECK(!OPEN(t, 0, "/new", SIEFFS_O_RDWR | SIEFFS_O_CREAT), "%s: open", t->ctx);
	sieffs_write(F(t, 0), t->b, 6);
	sieffs_seek(F(t, 0), 0, SIEFFS_SEEK_SET);
	sieffs_read(F(t, 0), buf, 2);
	CHECK(sieffs_stat(V(t), "/new", &st) == SIEFFS_ERR_NOENT, "%s: a new file is listed after its writer's read, before its first flush", t->ctx);
	sieffs_truncate(F(t, 0), 10);
	CHECK(!sieffs_stat(V(t), "/new", &st) && st.size == 10, "%s: a new file is not listed as 10 bytes after its writer's truncate", t->ctx);
	sieffs_close(F(t, 0));
	end(t);
}

void t14_shared(void) {
	static hctx_t t;
	for (int layout = 0; layout < 2; layout++) {
		t14_writer_reader(&t, layout);
		t14_two_writers(&t, layout);
		t14_own_pending(&t, layout, 1024);
		t14_header_rule(&t, layout);
	}
	t14_random();
}
