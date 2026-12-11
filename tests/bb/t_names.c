/* SPDX-License-Identifier: MIT */
/*
 * T10: names and paths. Name lengths in UTF-16 units from characters of each UTF-8 length,
 * path lengths, invalid UTF-8, the characters the firmware treats specially, '.' and '..',
 * empty components, the root, and the stat/readdir name buffers at their largest.
 */
#include <stdlib.h>
#include <string.h>
#include "tests.h"

static const char *const ch[4] = {"a", "\xC3\xA9", "\xE4\xB8\xAD", "\xF0\x9F\x98\x80"};
static const int units[4] = {1, 1, 1, 2};

/* "/" + k characters of class c + (tail) */
static void make_name(char *p, int c, int k, const char *tail) {
	strcpy(p, "/");
	for (int i = 0; i < k; i++)
		strcat(p, ch[c]);
	strcat(p, tail);
}

static int listed(env_t *e, const char *dir, const char *name, int *n_entries) {
	sieffs_dir_t *d = &e->ram->dirs[0];
	sieffs_dirent_t de;
	int found = 0;
	*n_entries = 0;
	if (sieffs_opendir(&e->ram->vol, dir, d))
		return -1;
	while (sieffs_readdir(d, &de) == 1) {
		(*n_entries)++;
		found += !strcmp(de.name, name);
	}
	sieffs_closedir(d);
	return found;
}

static void lengths(env_t *e, const char *L) {
	char p[700];
	sieffs_stat_t st;
	for (int c = 0; c < 4; c++) {
		int max = 126 / units[c];
		for (int k = max - 1; k <= max + 1; k++) {
			make_name(p, c, k, "");
			int u = k * units[c], rc = env_put(e, p, (const uint8_t *)"n", 1);
			if (u <= 126) {
				CHECK(rc == 0, "T10 %s: a name of %d units of %d-byte characters: %s", L, u, (int)strlen(ch[c]), bb_err(rc));
				if (rc == 0) {
					CHECK(!sieffs_stat(&e->ram->vol, p, &st) && !strcmp(st.name, p + 1), "T10 %s: stat of a name of %d units gives another name", L, u);
					int n, f = listed(e, "/", p + 1, &n);
					CHECK(f == 1, "T10 %s: readdir lists a name of %d units %d times", L, u, f);
					sieffs_unlink(&e->ram->vol, p);
				}
			} else
				CHECK(rc == SIEFFS_ERR_NAMETOOLONG, "T10 %s: a name of %d units of %d-byte characters: %s, NAMETOOLONG expected", L, u,
				      (int)strlen(ch[c]), bb_err(rc));
		}
	}
	/* 62 astral + 1 BMP + 1 ASCII = 126 units; one more ASCII is 127. */
	make_name(p, 3, 62, "\xC3\xA9" "b");
	CHECK(!env_put(e, p, NULL, 0), "T10 %s: 62 astral + 2 = 126 units refused", L);
	sieffs_unlink(&e->ram->vol, p);
	make_name(p, 3, 62, "\xC3\xA9" "bc");
	CHECK(env_put(e, p, NULL, 0) == SIEFFS_ERR_NAMETOOLONG, "T10 %s: 62 astral + 3 = 127 units accepted", L);
	/* Paths of 511 and 512 bytes: directories of 100 bytes, then a file name to the length. */
	static char dir[5200], lp[5200];
	dir[0] = 0;
	for (int i = 0; i < 4; i++) {
		strcat(dir, "/");
		for (int k = 0; k < 99; k++)
			strcat(dir, "d");
		CHECK(!sieffs_mkdir(&e->ram->vol, dir), "T10 %s: mkdir of %zu bytes", L, strlen(dir));
	}
	static const int lens[] = {510, 511, 512, 513, 700, 1000};
	for (unsigned li = 0; li < sizeof(lens) / sizeof(lens[0]); li++) {
		int len = lens[li];
		/* Directories of 100 bytes until the rest is a name of at most 120 units. */
		int mk = 0;
		snprintf(lp, sizeof(lp), "%s", dir);
		while (len - (int)strlen(lp) - 1 > 120) {
			size_t at = strlen(lp);
			lp[at] = '/';
			memset(lp + at + 1, 'e', 99);
			lp[at + 100] = 0;
			mk = sieffs_mkdir(&e->ram->vol, lp);
			if (mk && mk != SIEFFS_ERR_EXIST)
				break;
		}
		if (mk && mk != SIEFFS_ERR_EXIST) {
			CHECK(len > 511, "T10 %s: mkdir in a path of %d bytes: %s", L, len, bb_err(mk));
			continue;
		}
		strcat(lp, "/");
		while ((int)strlen(lp) < len)
			strcat(lp, "f");
		int rc = env_put(e, lp, NULL, 0);
		if (len <= 511)
			CHECK(rc == 0, "T10 %s: a path of %d bytes: %s", L, len, bb_err(rc));
		else
			CHECK(rc == SIEFFS_ERR_INVAL || rc == SIEFFS_ERR_NAMETOOLONG, "T10 %s: a path of %d bytes: %s", L, len, bb_err(rc));
		if (!rc)
			sieffs_unlink(&e->ram->vol, lp);
	}
}

static void bad_utf8(env_t *e, const char *L) {
	static const struct {
		const char *s, *what;
	} bad[] = {
		{"/a\xC0\xAF" "b", "an overlong '/' (C0 AF)"},
		{"/a\xE0\x80\xAF" "b", "an overlong '/' (E0 80 AF)"},
		{"/a\xC1\xBF", "an overlong (C1 BF)"},
		{"/a\xED\xA0\x80", "an encoded high surrogate"},
		{"/a\xED\xBF\xBF", "an encoded low surrogate"},
		{"/a\x80" "b", "a lone continuation byte"},
		{"/a\xBF", "a lone continuation byte at the end"},
		{"/a\xE4\xB8", "a sequence cut at the end"},
		{"/a\xF0\x9F\x98", "a 4-byte sequence cut at the end"},
		{"/a\xE4" "b", "a sequence cut by an ASCII byte"},
		{"/a\xF5\x80\x80\x80", "F5"},
		{"/a\xFF", "FF"},
		{"/a\xFE", "FE"},
		{"/a\xF4\x90\x80\x80", "above U+10FFFF"},
		{"/a\xF8\x88\x80\x80\x80", "a 5-byte sequence"},
	};
	sieffs_file_t *h = &e->ram->files[0];
	for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		env_mark_t m = env_mark(e);
		int rc = sieffs_open(&e->ram->vol, bad[i].s, SIEFFS_O_WRONLY | SIEFFS_O_CREAT, e->ram->pieces[0], h);
		if (!rc)
			sieffs_close(h);
		CHECK(rc == SIEFFS_ERR_INVAL, "T10 %s: a path with %s: %s, INVAL expected", L, bad[i].what, bb_err(rc));
		CHECK(rc == 0 || env_writes_since(e, m) == 0, "T10 %s: a refused path with %s wrote", L, bad[i].what);
		rc = sieffs_mkdir(&e->ram->vol, bad[i].s);
		CHECK(rc == SIEFFS_ERR_INVAL, "T10 %s: mkdir of a path with %s: %s, INVAL expected", L, bad[i].what, bb_err(rc));
		sieffs_stat_t st;
		rc = sieffs_stat(&e->ram->vol, bad[i].s, &st);
		CHECK(rc < 0, "T10 %s: stat of a path with %s found something", L, bad[i].what);
	}
	/* An embedded NUL ends the C string: "/nul\0x" is "/nul". */
	CHECK(!env_put(e, "/nul\0x", NULL, 0), "T10 %s: /nul", L);
	sieffs_stat_t st;
	CHECK(!sieffs_stat(&e->ram->vol, "/nul", &st), "T10 %s: a path with a NUL is not cut there", L);
	sieffs_unlink(&e->ram->vol, "/nul");
}

static void specials(env_t *e, const char *L) {
	sieffs_stat_t st;
	sieffs_volume_t *v = &e->ram->vol;
	/* The firmware takes '\' as a separator (D2): a name with one is not a name it can reach. */
	static const char *const sp[] = {"/a\\b", "/a*b", "/a?b", "/a:b"};
	for (int i = 0; i < 4; i++) {
		int rc = env_put(e, sp[i], NULL, 0);
		if (i == 0)
			CHECK(rc < 0, "T10 %s: a name with '\\' is accepted (the firmware splits it there, D2), not refused nor documented", L);
		else
			bb_note("T10 %s: a name with '%c': %s", L, sp[i][2], bb_err(rc));
		if (!rc)
			sieffs_unlink(v, sp[i]);
	}
	/* '.' and '..' are ordinary names (differences.md). */
	CHECK(!sieffs_mkdir(v, "/p"), "T10 %s: mkdir /p", L);
	CHECK(!env_put(e, "/p/f", (const uint8_t *)"p", 1), "T10 %s: /p/f", L);
	int rc = sieffs_mkdir(v, "/p/..");
	CHECK(rc == 0, "T10 %s: mkdir /p/..: %s", L, bb_err(rc));
	rc = sieffs_mkdir(v, "/p/.");
	CHECK(rc == 0, "T10 %s: mkdir /p/.: %s", L, bb_err(rc));
	CHECK(!env_put(e, "/p/../x", (const uint8_t *)"xx", 2), "T10 %s: /p/../x", L);
	CHECK(sieffs_stat(v, "/x", &st) == SIEFFS_ERR_NOENT, "T10 %s: /p/../x is /x", L);
	CHECK(!sieffs_stat(v, "/p/../x", &st) && st.size == 2, "T10 %s: stat /p/../x", L);
	CHECK(sieffs_stat(v, "/p/./f", &st) == SIEFFS_ERR_NOENT, "T10 %s: /p/./f is /p/f", L);
	int n, f = listed(e, "/p", "..", &n);
	CHECK(f == 1 && n == 3, "T10 %s: /p lists '..' %d times, %d entries", L, f, n);
	/* Empty components, no leading slash: refused, or the same file as the plain path. */
	static const char *const odd[] = {"//p/f", "/p//f", "/p/f/", "p/f", ""};
	for (int i = 0; i < 5; i++) {
		rc = sieffs_stat(v, odd[i], &st);
		if (!odd[i][0])
			CHECK(rc < 0 || (st.name[0] == 0 && (st.attributes & SIEFFS_ATTR_DIR)), "T10 %s: stat \"\" finds %s", L, st.name);
		else
			CHECK(rc < 0 || (st.size == 1 && !strcmp(st.name, "f")), "T10 %s: stat \"%s\" finds another file (%s, size %u)", L, odd[i], st.name,
			      st.size);
		bb_note("T10 %s: stat \"%s\": %s", L, odd[i], bb_err(rc));
		env_mark_t m = env_mark(e);
		rc = sieffs_mkdir(v, odd[i]);
		CHECK(rc < 0, "T10 %s: mkdir \"%s\" made something", L, odd[i]);
		CHECK(env_writes_since(e, m) == 0, "T10 %s: mkdir \"%s\" wrote", L, odd[i]);
	}
	/* The root. */
	CHECK(!sieffs_stat(v, "/", &st) && st.name[0] == 0 && (st.attributes & SIEFFS_ATTR_DIR), "T10 %s: stat of the root", L);
	CHECK(sieffs_mkdir(v, "/") < 0, "T10 %s: mkdir of the root", L);
	CHECK(sieffs_rename(v, "/p", "/") < 0, "T10 %s: rename onto the root", L);
}

static void buffers(env_t *e, const char *L) {
	char p[700];
	sieffs_stat_t *st = malloc(sizeof(*st));
	sieffs_dirent_t *de = malloc(sizeof(*de));
	CHECK(!sieffs_mkdir(&e->ram->vol, "/b"), "T10 %s: mkdir /b", L);
	for (int c = 2; c < 4; c++) {
		snprintf(p, sizeof(p), "/b");
		make_name(p + 2, c, 126 / units[c], "");
		CHECK(!env_put(e, p, NULL, 0), "T10 %s: a longest name of %d-byte characters", L, (int)strlen(ch[c]));
		memset(st, 0xEE, sizeof(*st));
		CHECK(!sieffs_stat(&e->ram->vol, p, st) && strlen(st->name) == strlen(p + 3) && !strcmp(st->name, p + 3),
		      "T10 %s: stat name of the longest name of %d-byte characters", L, (int)strlen(ch[c]));
		sieffs_dir_t *d = &e->ram->dirs[0];
		int ok = 0;
		if (!sieffs_opendir(&e->ram->vol, "/b", d)) {
			memset(de, 0xEE, sizeof(*de));
			while (sieffs_readdir(d, de) == 1)
				ok |= !strcmp(de->name, p + 3);
			sieffs_closedir(d);
		}
		CHECK(ok, "T10 %s: readdir name of the longest name of %d-byte characters", L, (int)strlen(ch[c]));
		sieffs_unlink(&e->ram->vol, p);
	}
	free(st);
	free(de);
}

void t10_names(void) {
	for (int layout = 0; layout < 2; layout++) {
		env_cfg_t c = env_default((sieffs_layout_t)layout);
		env_t e;
		const char *L = bb_layout_name(layout);
		char why[300];
		env_init(&e, &c);
		CHECK(!env_format_fresh(&e), "T10 format");
		lengths(&e, L);
		bad_utf8(&e, L);
		specials(&e, L);
		buffers(&e, L);
		if (env_image_problem(&e, why, sizeof(why), NULL))
			bb_fail(__FILE__, __LINE__, "T10 %s: %s", L, why);
		env_remount_check(&e, "T10");
		env_unmount(&e);
		env_free(&e);
	}
}
