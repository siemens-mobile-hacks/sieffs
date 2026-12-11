/* SPDX-License-Identifier: MIT */
#include <stdlib.h>
#include <string.h>
#include "view.h"

void view_init(view_t *v) {
	memset(v, 0, sizeof(*v));
}

void view_clear(view_t *v) {
	for (int i = 0; i < v->count; i++)
		free(v->n[i].data);
	v->count = 0;
	v->err = 0;
	v->why[0] = 0;
}

void view_free(view_t *v) {
	view_clear(v);
	free(v->n);
	memset(v, 0, sizeof(*v));
}

vnode_t *view_add(view_t *v, const char *path, int is_dir, const uint8_t *data, uint32_t size) {
	vnode_t *n;
	if (v->count == v->cap) {
		v->cap = v->cap ? v->cap * 2 : 64;
		v->n = realloc(v->n, (size_t)v->cap * sizeof(*v->n));
	}
	n = &v->n[v->count++];
	memset(n, 0, sizeof(*n));
	snprintf(n->path, sizeof(n->path), "%s", path);
	n->is_dir = (uint8_t)is_dir;
	n->size = size;
	if (!is_dir) {
		n->data = malloc(size ? size : 1);
		if (data && size)
			memcpy(n->data, data, size);
		else if (size)
			memset(n->data, 0, size);
	}
	return n;
}

static int cmp(const void *a, const void *b) {
	return strcmp(((const vnode_t *)a)->path, ((const vnode_t *)b)->path);
}

void view_sort(view_t *v) {
	if (v->count > 1)
		qsort(v->n, (size_t)v->count, sizeof(*v->n), cmp);
}

vnode_t *view_find(const view_t *v, const char *path) {
	for (int i = 0; i < v->count; i++)
		if (!strcmp(v->n[i].path, path))
			return &v->n[i];
	return NULL;
}

void view_copy(view_t *dst, const view_t *src) {
	view_clear(dst);
	for (int i = 0; i < src->count; i++) {
		vnode_t *n = view_add(dst, src->n[i].path, src->n[i].is_dir, src->n[i].data, src->n[i].size);
		n->attr = src->n[i].attr;
		n->time = src->n[i].time;
	}
	dst->err = src->err;
	memcpy(dst->why, src->why, sizeof(dst->why));
}

int view_diff(const view_t *a, const view_t *b, char *why, size_t n) {
	for (int i = 0; i < a->count; i++) {
		const vnode_t *x = &a->n[i], *y = view_find(b, x->path);
		if (!y) {
			snprintf(why, n, "%s only in the first", x->path);
			return 1;
		}
		if (x->is_dir != y->is_dir) {
			snprintf(why, n, "%s: a directory in one, a file in the other", x->path);
			return 1;
		}
		if (x->is_dir)
			continue;
		if (x->size != y->size) {
			snprintf(why, n, "%s: size %u vs %u", x->path, x->size, y->size);
			return 1;
		}
		for (uint32_t k = 0; k < x->size; k++)
			if (x->data[k] != y->data[k]) {
				snprintf(why, n, "%s: byte %u: %02x vs %02x", x->path, k, x->data[k], y->data[k]);
				return 1;
			}
	}
	for (int i = 0; i < b->count; i++)
		if (!view_find(a, b->n[i].path)) {
			snprintf(why, n, "%s only in the second", b->n[i].path);
			return 1;
		}
	return 0;
}

void view_print(const view_t *v, FILE *out) {
	for (int i = 0; i < v->count; i++)
		fprintf(out, "    %s%s %u\n", v->n[i].path, v->n[i].is_dir ? "/" : "", v->n[i].size);
}

static void join(char *out, size_t n, const char *dir, const char *name) {
	snprintf(out, n, "%s/%s", strcmp(dir, "/") ? dir : "", name);
}

static int walk(sieffs_volume_t *vol, const char *dir, view_t *out, int depth) {
	sieffs_dir_t d;
	sieffs_dirent_t e;
	char path[VIEW_PATH];
	int r, count = 0;
	if (depth > 64) {
		out->err = 1;
		snprintf(out->why, sizeof(out->why), "%s: deeper than 64", dir);
		return -1;
	}
	r = sieffs_opendir(vol, dir, &d);
	if (r) {
		out->err = 1;
		snprintf(out->why, sizeof(out->why), "opendir %s: %s", dir, bb_err(r));
		return r;
	}
	while ((r = sieffs_readdir(&d, &e)) == 1) {
		sieffs_stat_t st;
		join(path, sizeof(path), dir, e.name);
		if (++count > 100000) {
			out->err = 1;
			snprintf(out->why, sizeof(out->why), "%s: readdir does not end", dir);
			break;
		}
		r = sieffs_stat(vol, path, &st);
		if (r) {
			out->err = 1;
			snprintf(out->why, sizeof(out->why), "stat of listed %s: %s", path, bb_err(r));
			continue;
		}
		if (!!(st.attributes & SIEFFS_ATTR_DIR) != !!e.is_dir || (!e.is_dir && st.size != e.size) || strcmp(st.name, e.name)) {
			out->err = 1;
			snprintf(out->why, sizeof(out->why), "%s: readdir (dir %d size %u) and stat (attr %x size %u name %s) disagree", path, e.is_dir, e.size,
			         st.attributes, st.size, st.name);
		}
		if (e.is_dir) {
			vnode_t *n = view_add(out, path, 1, NULL, 0);
			n->attr = st.attributes;
			n->time = st.time;
			walk(vol, path, out, depth + 1);
		} else {
			sieffs_file_t f;
			uint8_t *buf = malloc(e.size + 1);
			uint32_t got = 0;
			r = sieffs_open(vol, path, SIEFFS_O_RDONLY, NULL, &f);
			if (r) {
				out->err = 1;
				snprintf(out->why, sizeof(out->why), "open of listed %s: %s", path, bb_err(r));
			} else {
				while (got <= e.size) {
					r = sieffs_read(&f, buf + got, e.size + 1 - got);
					if (r <= 0)
						break;
					got += (uint32_t)r;
				}
				if (r < 0) {
					out->err = 1;
					snprintf(out->why, sizeof(out->why), "read of %s: %s at %u", path, bb_err(r), got);
				} else if (got != e.size) {
					out->err = 1;
					snprintf(out->why, sizeof(out->why), "read of %s: %u bytes, listed %u", path, got, e.size);
				}
				sieffs_close(&f);
			}
			vnode_t *n = view_add(out, path, 0, buf, got > e.size ? e.size : got);
			n->attr = st.attributes;
			n->time = st.time;
			free(buf);
		}
	}
	if (r < 0) {
		out->err = 1;
		snprintf(out->why, sizeof(out->why), "readdir %s: %s", dir, bb_err(r));
	}
	sieffs_closedir(&d);
	return 0;
}

int view_from_driver(sieffs_volume_t *vol, view_t *out) {
	view_clear(out);
	walk(vol, "/", out, 0);
	view_sort(out);
	return out->err ? -1 : 0;
}
