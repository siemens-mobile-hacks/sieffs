/* SPDX-License-Identifier: MIT */
/*
 * A volume's visible state as a flat list of paths with their contents: what the driver shows
 * through its API, what the image checker reads off the flash, what the model holds.
 */
#ifndef BB_VIEW_H
#define BB_VIEW_H

#include "bb.h"

#define VIEW_PATH 1024

typedef struct vnode {
	char path[VIEW_PATH];   /* "/a/b", names as kept */
	uint8_t is_dir;
	uint32_t size;
	uint8_t *data;          /* size bytes, files only */
	uint16_t attr;
	uint32_t time;
} vnode_t;

typedef struct view {
	vnode_t *n;
	int count, cap;
	int err;                /* the walk could not read something */
	char why[256];
} view_t;

void view_init(view_t *v);
void view_free(view_t *v);
void view_clear(view_t *v);
vnode_t *view_add(view_t *v, const char *path, int is_dir, const uint8_t *data, uint32_t size);
void view_sort(view_t *v);
vnode_t *view_find(const view_t *v, const char *path);
void view_copy(view_t *dst, const view_t *src);
/* 0 when equal (paths, kinds, sizes, bytes); else 1 with the first difference in why. */
int view_diff(const view_t *a, const view_t *b, char *why, size_t n);
void view_print(const view_t *v, FILE *out);

/* The driver's view through its API: readdir from the root, stat and read of every file. */
int view_from_driver(sieffs_volume_t *vol, view_t *out);

#endif
