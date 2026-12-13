/* SPDX-License-Identifier: MIT */
/*
 * T15: API misuse. Each group runs in a child process (a crash is a failure of that group); the
 * oracle is an error (the documented one where the header names it), no flash write on an error,
 * and the volume intact afterwards (image clean, files as they were, remount equal).
 * Behaviours nothing documents are reported, not decided.
 */
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include "tests.h"

typedef struct mu {
	int layout;
	env_t e;
	char ctx[80];
	uint8_t data[3000];
} mu_t;

static mu_t *setup(int layout, const char *group) {
	static mu_t m;
	env_cfg_t c = env_default((sieffs_layout_t)layout);
	c.nblocks = 6;
	m.layout = layout;
	snprintf(m.ctx, sizeof(m.ctx), "T15 %s %s", bb_layout_name(layout), group);
	tag_fill(m.data, sizeof(m.data), 1501, 1, 0);
	env_init(&m.e, &c);
	env_format_fresh(&m.e);
	env_put(&m.e, "/f", m.data, sizeof(m.data));
	sieffs_mkdir(&m.e.ram->vol, "/d");
	env_put(&m.e, "/d/g", m.data, 10);
	return &m;
}

static void intact(mu_t *m) {
	char why[300];
	sieffs_file_t *f = &m->e.ram->files[9];
	uint8_t got[3100];
	int n = -1;
	if (!sieffs_open(&m->e.ram->vol, "/f", SIEFFS_O_RDONLY, NULL, f)) {
		n = sieffs_read(f, got, sizeof(got));
		sieffs_close(f);
	}
	CHECK(n == (int)sizeof(m->data) && !memcmp(got, m->data, sizeof(m->data)), "%s: /f reads %d bytes, not what it held", m->ctx, n);
	sieffs_stat_t st;
	CHECK(!sieffs_stat(&m->e.ram->vol, "/d/g", &st) && st.size == 10, "%s: /d/g changed", m->ctx);
	if (env_image_problem(&m->e, why, sizeof(why), NULL))
		bb_fail(__FILE__, __LINE__, "%s: %s", m->ctx, why);
	env_remount_check(&m->e, m->ctx);
	env_unmount(&m->e);
	env_free(&m->e);
}

/* rc must be negative (or exactly want when want != 0), and the call wrote nothing. */
#define REFUSED(m, call, want, what)                                                                                           \
	do {                                                                                                                        \
		env_mark_t mk_ = env_mark(&(m)->e);                                                                                 \
		int rc_ = (call);                                                                                                   \
		if ((want) != 0)                                                                                                    \
			CHECK(rc_ == (want), "%s: %s returned %s, %s expected", (m)->ctx, what, bb_err(rc_), bb_err(want));         \
		else                                                                                                                \
			CHECK(rc_ < 0, "%s: %s returned %d, an error expected", (m)->ctx, what, rc_);                               \
		CHECK(rc_ >= 0 || env_writes_since(&(m)->e, mk_) == 0, "%s: %s failed and wrote %ld ops", (m)->ctx, what,          \
		      env_writes_since(&(m)->e, mk_));                                                                              \
	} while (0)

static void handle_calls(mu_t *m, sieffs_file_t *h, const char *kind) {
	uint8_t b[16] = {0};
	char w[80];
	snprintf(w, sizeof(w), "read on %s", kind);
	REFUSED(m, sieffs_read(h, b, sizeof(b)), 0, w);
	snprintf(w, sizeof(w), "write on %s", kind);
	REFUSED(m, sieffs_write(h, b, sizeof(b)), 0, w);
	snprintf(w, sizeof(w), "seek on %s", kind);
	REFUSED(m, sieffs_seek(h, 1, SIEFFS_SEEK_SET), 0, w);
	snprintf(w, sizeof(w), "truncate on %s", kind);
	REFUSED(m, sieffs_truncate(h, 1), 0, w);
	snprintf(w, sizeof(w), "flush on %s", kind);
	REFUSED(m, sieffs_flush(h), 0, w);
	snprintf(w, sizeof(w), "close on %s", kind);
	REFUSED(m, sieffs_close(h), 0, w);
}

static void g_handles(void *arg) {
	mu_t *m = setup(*(int *)arg, "bad handles");
	sieffs_volume_t *v = &m->e.ram->vol;
	sieffs_file_t *h = &m->e.ram->files[0];
	CHECK(!sieffs_open(v, "/f", SIEFFS_O_RDWR, m->e.ram->pieces[0], h), "%s: open", m->ctx);
	CHECK(!sieffs_close(h), "%s: close", m->ctx);
	handle_calls(m, h, "a closed handle");
	memset(h, 0, sizeof(*h));
	handle_calls(m, h, "a zeroed handle");
	sieffs_dir_t *d = &m->e.ram->dirs[0];
	sieffs_dirent_t de;
	CHECK(!sieffs_opendir(v, "/d", d), "%s: opendir", m->ctx);
	CHECK(!sieffs_closedir(d), "%s: closedir", m->ctx);
	REFUSED(m, sieffs_closedir(d), 0, "a second closedir");
	CHECK(sieffs_readdir(d, &de) <= 0, "%s: readdir on a closed directory returned an entry", m->ctx);
	memset(d, 0, sizeof(*d));
	CHECK(sieffs_readdir(d, &de) <= 0, "%s: readdir on a zeroed directory returned an entry", m->ctx);
	intact(m);
}

/* A handle filled with 0xA5 that was never opened: its pointers are garbage, so only whether
 * the calls survive it is asked (the header does not say they check). */
static void g_garbage(void *arg) {
	mu_t *m = setup(*(int *)arg, "a 0xA5 handle");
	sieffs_file_t *h = &m->e.ram->files[0];
	memset(h, 0xA5, sizeof(*h));
	handle_calls(m, h, "a 0xA5-filled handle");
	intact(m);
}

static void g_modes(void *arg) {
	mu_t *m = setup(*(int *)arg, "open modes");
	sieffs_volume_t *v = &m->e.ram->vol;
	sieffs_file_t *h = &m->e.ram->files[0];
	uint8_t b[16];
	if (!sieffs_open(v, "/f", SIEFFS_O_RDONLY, NULL, h)) {
		REFUSED(m, sieffs_write(h, "abc", 3), 0, "write on O_RDONLY");
		REFUSED(m, sieffs_truncate(h, 1), 0, "truncate on O_RDONLY");
		sieffs_close(h);
	} else
		bb_fail(__FILE__, __LINE__, "%s: O_RDONLY with piece NULL refused", m->ctx);
	if (!sieffs_open(v, "/f", SIEFFS_O_WRONLY, m->e.ram->pieces[0], h)) {
		int rc = sieffs_read(h, b, sizeof(b));
		if (rc >= 0)
			bb_note("%s: read on O_WRONLY returns %d (undocumented)", m->ctx, rc);
		sieffs_close(h);
	}
	REFUSED(m, sieffs_open(v, "/f", SIEFFS_O_WRONLY, NULL, h), SIEFFS_ERR_INVAL, "O_WRONLY with piece NULL");
	REFUSED(m, sieffs_open(v, "/f", SIEFFS_O_RDWR | SIEFFS_O_CREAT, NULL, h), SIEFFS_ERR_INVAL, "O_RDWR|O_CREAT with piece NULL");
	int rc = sieffs_open(v, "/new", SIEFFS_O_RDONLY | SIEFFS_O_CREAT, NULL, h);
	if (!rc) {
		CHECK(!sieffs_close(h), "%s: close of an O_RDONLY|O_CREAT file", m->ctx);
		sieffs_stat_t st;
		rc = sieffs_stat(v, "/new", &st);
		bb_note("%s: O_RDONLY|O_CREAT with piece NULL opens; after the close /new %s", m->ctx, rc ? "is not there" : "is there");
		sieffs_unlink(v, "/new");
	}
	rc = sieffs_open(v, "/f", SIEFFS_O_RDONLY | SIEFFS_O_TRUNC, NULL, h);
	if (!rc) {
		bb_note("%s: O_RDONLY|O_TRUNC opens (undocumented)", m->ctx);
		sieffs_close(h);
	}
	rc = sieffs_open(v, "/f", SIEFFS_O_RDONLY | SIEFFS_O_EXCL, NULL, h);
	if (!rc) {
		bb_note("%s: O_EXCL without O_CREAT on an existing file opens (undocumented)", m->ctx);
		sieffs_close(h);
	}
	rc = sieffs_open(v, "/f", SIEFFS_O_RDONLY | 0x100, NULL, h);
	if (!rc) {
		bb_note("%s: an unknown flag bit 0x100 is ignored (undocumented)", m->ctx);
		sieffs_close(h);
	}
	rc = sieffs_open(v, "/f", 3, m->e.ram->pieces[0], h);
	if (!rc) {
		bb_note("%s: access mode 3 opens (undocumented)", m->ctx);
		sieffs_close(h);
	}
	intact(m);
}

static void g_kinds(void *arg) {
	mu_t *m = setup(*(int *)arg, "files and directories");
	sieffs_volume_t *v = &m->e.ram->vol;
	sieffs_file_t *h = &m->e.ram->files[0];
	sieffs_dir_t *d = &m->e.ram->dirs[0];
	REFUSED(m, sieffs_open(v, "/d", SIEFFS_O_RDONLY, NULL, h), 0, "open of a directory");
	REFUSED(m, sieffs_open(v, "/d", SIEFFS_O_RDWR, m->e.ram->pieces[0], h), 0, "open of a directory for writing");
	REFUSED(m, sieffs_open(v, "/d", SIEFFS_O_RDWR | SIEFFS_O_TRUNC, m->e.ram->pieces[0], h), 0, "O_TRUNC open of a directory");
	REFUSED(m, sieffs_opendir(v, "/f", d), SIEFFS_ERR_NOTDIR, "opendir of a file");
	REFUSED(m, sieffs_mkdir(v, "/f"), SIEFFS_ERR_EXIST, "mkdir of an existing file");
	REFUSED(m, sieffs_mkdir(v, "/d"), SIEFFS_ERR_EXIST, "mkdir of an existing directory");
	REFUSED(m, sieffs_rmdir(v, "/f"), SIEFFS_ERR_NOTDIR, "rmdir of a file");
	REFUSED(m, sieffs_unlink(v, "/d"), 0, "unlink of a directory");
	REFUSED(m, sieffs_rmdir(v, "/d"), SIEFFS_ERR_NOTEMPTY, "rmdir of a directory not empty");
	REFUSED(m, sieffs_mkdir(v, "/f/x"), 0, "mkdir under a file");
	REFUSED(m, sieffs_open(v, "/f/x", SIEFFS_O_WRONLY | SIEFFS_O_CREAT, m->e.ram->pieces[0], h), 0, "create under a file");
	REFUSED(m, sieffs_rename(v, "/d", "/d/g/x"), 0, "rename of a directory under a file in it");
	REFUSED(m, sieffs_rename(v, "/d", "/d/sub"), SIEFFS_ERR_INVAL, "rename of a directory into itself");
	REFUSED(m, sieffs_rename(v, "/nothing", "/x"), SIEFFS_ERR_NOENT, "rename of nothing");
	REFUSED(m, sieffs_unlink(v, "/nothing"), SIEFFS_ERR_NOENT, "unlink of nothing");
	REFUSED(m, sieffs_unlink(v, "/"), 0, "unlink of the root");
	REFUSED(m, sieffs_rmdir(v, "/"), 0, "rmdir of the root");
	REFUSED(m, sieffs_rename(v, "/", "/r"), 0, "rename of the root");
	REFUSED(m, sieffs_open(v, "/", SIEFFS_O_RDONLY, NULL, h), 0, "open of the root");
	REFUSED(m, sieffs_set_attr(v, "/", SIEFFS_ATTR_HIDDEN), 0, "set_attr on the root");
	intact(m);
}

static void g_ranges(void *arg) {
	mu_t *m = setup(*(int *)arg, "positions and sizes");
	sieffs_volume_t *v = &m->e.ram->vol;
	sieffs_file_t *h = &m->e.ram->files[0];
	CHECK(!sieffs_open(v, "/f", SIEFFS_O_RDWR, m->e.ram->pieces[0], h), "%s: open", m->ctx);
	sieffs_seek(h, 100, SIEFFS_SEEK_SET);
	REFUSED(m, sieffs_seek(h, -1, SIEFFS_SEEK_SET), 0, "seek to -1");
	REFUSED(m, sieffs_seek(h, -101, SIEFFS_SEEK_CUR), 0, "SEEK_CUR below 0");
	REFUSED(m, sieffs_seek(h, INT32_MIN, SIEFFS_SEEK_CUR), 0, "SEEK_CUR of INT32_MIN");
	REFUSED(m, sieffs_seek(h, INT32_MAX, SIEFFS_SEEK_END), 0, "SEEK_END past 2 GiB - 1");
	REFUSED(m, sieffs_seek(h, 0, 7), 0, "seek with whence 7");
	CHECK(sieffs_seek(h, 0, SIEFFS_SEEK_CUR) == 100, "%s: refused seeks moved the position to %d", m->ctx, sieffs_seek(h, 0, SIEFFS_SEEK_CUR));
	CHECK(sieffs_write(h, "", 0) == 0, "%s: a write of 0 bytes", m->ctx);
	CHECK(sieffs_read(h, NULL, 0) == 0, "%s: a read of 0 bytes", m->ctx);
	/* A length the buffer is not: refused before the buffer is read, or ASan says. */
	uint8_t *small = malloc(8);
	memset(small, 1, 8);
	REFUSED(m, sieffs_write(h, small, 0xFFFFFFFFu), SIEFFS_ERR_RANGE, "a write of 0xFFFFFFFF bytes");
	REFUSED(m, sieffs_write(h, small, 0x80000000u), SIEFFS_ERR_RANGE, "a write of 2 GiB");
	CHECK(sieffs_seek(h, INT32_MAX - 4, SIEFFS_SEEK_SET) == INT32_MAX - 4, "%s: seek to 2 GiB - 5", m->ctx);
	REFUSED(m, sieffs_write(h, small, 8), SIEFFS_ERR_RANGE, "a write whose end passes 2 GiB - 1");
	CHECK(sieffs_seek(h, 0, SIEFFS_SEEK_CUR) == INT32_MAX - 4, "%s: the refused write moved the position", m->ctx);
	free(small);
	sieffs_seek(h, 0, SIEFFS_SEEK_SET);
	int rc = sieffs_truncate(h, 0x80000000u);
	CHECK(rc < 0, "%s: truncate to 2 GiB returned %s", m->ctx, bb_err(rc));
	rc = sieffs_truncate(h, 0x7FFFFFFFu);
	CHECK(rc == SIEFFS_ERR_RANGE || rc == SIEFFS_ERR_NOSPC || rc == 0, "%s: truncate to 2 GiB - 1 returned %s", m->ctx, bb_err(rc));
	int crc = sieffs_close(h);
	bb_note("%s: truncate to 2 GiB - 1 returns %s, the close %s", m->ctx, bb_err(rc), bb_err(crc));
	{
		char why[300];
		sieffs_stat_t st;
		sieffs_stat(v, "/f", &st);
		m->e.fsck_orphans_ok = rc == SIEFFS_ERR_NOSPC || crc == SIEFFS_ERR_NOSPC;
		if (env_image_problem(&m->e, why, sizeof(why), NULL))
			bb_fail(__FILE__, __LINE__, "%s: after truncate(2 GiB - 1) (%s, close %s), /f %u bytes: %s", m->ctx, bb_err(rc), bb_err(crc), st.size, why);
		m->e.fsck_orphans_ok = 0;
		if (st.size != sizeof(m->data)) {
			bb_note("%s: /f is %u bytes after truncate(2 GiB - 1)", m->ctx, st.size);
			/* intact() wants the old /f back. */
			env_put(&m->e, "/f", m->data, sizeof(m->data));
		}
	}
	intact(m);
}

static void g_attrs(void *arg) {
	mu_t *m = setup(*(int *)arg, "attributes");
	sieffs_volume_t *v = &m->e.ram->vol;
	sieffs_dir_t *d = &m->e.ram->dirs[0];
	sieffs_stat_t st;
	int rc = sieffs_set_attr(v, "/d/g", SIEFFS_ATTR_DIR);
	sieffs_stat(v, "/d/g", &st);
	CHECK(rc < 0 || !(st.attributes & SIEFFS_ATTR_DIR), "%s: set_attr(DIR) on a file made it a directory (attributes %04x)", m->ctx, st.attributes);
	CHECK(sieffs_opendir(v, "/d/g", d) < 0, "%s: a file opens as a directory after set_attr(DIR)", m->ctx);
	rc = sieffs_set_attr(v, "/d", 0);
	sieffs_stat(v, "/d", &st);
	CHECK(rc < 0 || (st.attributes & SIEFFS_ATTR_DIR), "%s: set_attr(0) on a directory cleared DIR (attributes %04x)", m->ctx, st.attributes);
	if (!sieffs_opendir(v, "/d", d))
		sieffs_closedir(d);
	else
		bb_fail(__FILE__, __LINE__, "%s: a directory does not open after set_attr(0)", m->ctx);
	rc = sieffs_set_attr(v, "/d/g", 0x8000);
	sieffs_stat(v, "/d/g", &st);
	CHECK(rc < 0 || !(st.attributes & 0x8000), "%s: set_attr(0x8000) marked a file as the root", m->ctx);
	CHECK(!sieffs_set_attr(v, "/d/g", SIEFFS_ATTR_READONLY | SIEFFS_ATTR_HIDDEN), "%s: set_attr(READONLY|HIDDEN)", m->ctx);
	sieffs_stat(v, "/d/g", &st);
	CHECK((st.attributes & 0x7) == 3, "%s: set_attr(READONLY|HIDDEN) shows %04x", m->ctx, st.attributes);
	CHECK(!sieffs_set_attr(v, "/d/g", 0), "%s: set_attr(0)", m->ctx);
	uint32_t t[] = {sieffs_fat_time(1970, 1, 1, 0, 0, 0), sieffs_fat_time(2200, 13, 0, 25, 61, 99), sieffs_fat_time(1980, 0, 32, 24, 60, 60)};
	CHECK(t[1] == sieffs_fat_time(2107, 12, 31, 23, 59, 58), "%s: upper FAT time clamp", m->ctx);
	for (int i = 0; i < 3; i++)
		bb_note("%s: sieffs_fat_time of out-of-range fields %d: %08x", m->ctx, i, t[i]);
	intact(m);
}

static void g_readonly(void *arg) {
	mu_t *m = setup(*(int *)arg, "a read-only mount");
	env_unmount(&m->e);
	env_mount(&m->e, 1);
	sieffs_volume_t *v = &m->e.ram->vol;
	sieffs_file_t *h = &m->e.ram->files[0];
	REFUSED(m, sieffs_mkdir(v, "/x"), SIEFFS_ERR_ROFS, "mkdir");
	REFUSED(m, sieffs_rmdir(v, "/d"), SIEFFS_ERR_ROFS, "rmdir");
	REFUSED(m, sieffs_unlink(v, "/f"), SIEFFS_ERR_ROFS, "unlink");
	REFUSED(m, sieffs_rename(v, "/f", "/g"), SIEFFS_ERR_ROFS, "rename");
	REFUSED(m, sieffs_set_attr(v, "/f", 1), SIEFFS_ERR_ROFS, "set_attr");
	REFUSED(m, sieffs_set_time(v, "/f", 12345), SIEFFS_ERR_ROFS, "set_time");
	REFUSED(m, sieffs_open(v, "/f", SIEFFS_O_WRONLY, m->e.ram->pieces[0], h), SIEFFS_ERR_ROFS, "open for writing");
	REFUSED(m, sieffs_open(v, "/n", SIEFFS_O_WRONLY | SIEFFS_O_CREAT, m->e.ram->pieces[0], h), SIEFFS_ERR_ROFS, "create");
	REFUSED(m, sieffs_format(v), SIEFFS_ERR_ROFS, "format");
	env_mark_t mk = env_mark(&m->e);
	int rc = sieffs_gc(v, 0);
	CHECK(rc <= 0 && env_writes_since(&m->e, mk) == 0, "%s: gc on a read-only mount: %d, %ld writes", m->ctx, rc, env_writes_since(&m->e, mk));
	env_unmount(&m->e);
	env_mount(&m->e, 0);
	intact(m);
}

static void g_config(void *arg) {
	mu_t *m = setup(*(int *)arg, "configurations");
	env_unmount(&m->e);
	env_mount(&m->e, 0);
	env_ram_t *r = m->e.ram;
	/* A mount over a volume still mounted. */
	sieffs_config_t cfg = r->cfg;
	int rc = sieffs_mount(&r->vol, &m->e.ff.flash, &cfg);
	bb_note("%s: a mount over a mounted volume returns %s", m->ctx, bb_err(rc));
	env_unmount(&m->e);
	static const struct {
		const char *what;
		int field;
		uint32_t val;
	} bad[] = {
		{"index n 1000 (not a power of two)", 0, 1000}, {"index n 0", 0, 0}, {"a name of 9 bytes", 1, 0}, {"chunk_size 128", 2, 128},
		{"chunk_size 3000", 2, 3000}, {"chunk_size 8192", 2, 8192}, {"scratch NULL", 3, 0}, {"scan_first past the blocks", 4, 1000},
		{"index keys NULL", 5, 0}, {"blocks NULL", 6, 0},
	};
	for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		sieffs_volume_t v = {0};
		cfg = r->cfg;
		switch (bad[i].field) {
		case 0: cfg.index.n = bad[i].val; break;
		case 1: cfg.name = "FFS_0xxxx"; break;
		case 2: cfg.chunk_size = bad[i].val; break;
		case 3: cfg.scratch = NULL; break;
		case 4: cfg.scan_first = bad[i].val; break;
		case 5: cfg.index.keys = NULL; break;
		default: cfg.blocks = NULL; break;
		}
		env_mark_t mk = env_mark(&m->e);
		rc = sieffs_mount(&v, &m->e.ff.flash, &cfg);
		/* A volume with record 0 takes its piece size from it (W3): chunk_size is not read there. */
		if (bad[i].field == 2 && rc == 0)
			bb_note("%s: %s mounts a volume that has record 0", m->ctx, bad[i].what);
		else
			CHECK(rc == SIEFFS_ERR_INVAL, "%s: a mount with %s returned %s, INVAL expected", m->ctx, bad[i].what, bb_err(rc));
		CHECK(env_writes_since(&m->e, mk) == 0, "%s: a mount with %s wrote", m->ctx, bad[i].what);
		if (rc == 0)
			sieffs_unmount(&v);
	}
	env_mount(&m->e, 0);
	intact(m);
}

void t15_misuse(void) {
	static void (*const groups[])(void *) = {g_handles, g_garbage, g_modes, g_kinds, g_ranges, g_attrs, g_readonly, g_config};
	static const char *const names[] = {"bad handles", "a 0xA5 handle", "open modes", "files and directories", "positions and sizes", "attributes", "read-only mount", "configurations"};
	for (int layout = 0; layout < 2; layout++)
		for (unsigned g = 0; g < sizeof(groups) / sizeof(groups[0]); g++) {
			char what[80];
			snprintf(what, sizeof(what), "T15 %s %s", bb_layout_name(layout), names[g]);
			bb_isolated(what, groups[g], &layout);
		}
}
