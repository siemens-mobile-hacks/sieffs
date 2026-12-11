/* SPDX-License-Identifier: MIT */
/*
 * The reference model (test-plan §1.2): a tree of directories and files with the driver's
 * documented semantics. A file's committed bytes are what stat(), readdir and other handles see;
 * a write handle has its private view, committed by flush and close (sieffs.h, W3). A file
 * created by a writing open is unlisted until its first flush or close.
 */
#ifndef BB_MODEL_H
#define BB_MODEL_H

#include "view.h"
#include "env.h"

#define M_NODES 512

typedef struct mnode {
	int used;
	int parent;
	char name[SIEFFS_NAME_MAX * 4 + 1];
	int is_dir;
	uint8_t *data;
	uint32_t size;
	uint16_t attr;
	int attr_known;
	int unlisted;
	int writer;   /* handle slot writing it, -1 */
	int readers;  /* reader handles open on it */
} mnode_t;

typedef struct mhandle {
	int open;
	int node;
	int flags;
	uint32_t pos;
	int writing;
	uint8_t *priv;   /* writer: the private view */
	uint32_t psize;
	int tainted;     /* the private view is not known (a write the driver refused part way) */
	int relaxed;     /* reader of a file that had a writer: reads checked against a set */
	uint32_t serial; /* writer: the tag serial of its writes, */
	uint32_t *gens;  /* and the generations it wrote since its open: what others may see of */
	int ngens;       /* the pieces it completed on the way */
} mhandle_t;

typedef struct model {
	mnode_t n[M_NODES];
	mhandle_t h[ENV_FILES];
} model_t;

/* Whether b at off of the file at path is a byte one of its writers wrote since its open. */
int model_writer_byte(const model_t *m, const char *path, uint32_t off, uint8_t b);
int model_handle_byte(const mhandle_t *h, uint32_t off, uint8_t b);
void model_add_gen(mhandle_t *h, uint32_t gen);

void model_init(model_t *m);
void model_free(model_t *m);
void model_copy(model_t *dst, const model_t *src);

/* Lookup: 0 and *node, or a negative code (NOENT, NOTDIR). *parent is the directory the last
 * name would be in (when it exists), *last the last name. Unlisted nodes are not found unless
 * with_unlisted. */
int model_lookup(const model_t *m, const char *path, int *node, int *parent, const char **last, int with_unlisted);
/* A child of dir by name, by the firmware's fold. */
int model_child(const model_t *m, int dir, const char *name, int with_unlisted);
void model_path(const model_t *m, int node, char *out, size_t n);
/* Whether node or anything under it has a handle open, or is unlisted. */
int model_busy(const model_t *m, int node);
int model_is_under(const model_t *m, int node, int dir);
int model_has_children(const model_t *m, int dir, int with_unlisted);

int model_new_node(model_t *m, int parent, const char *name, int is_dir);
void model_remove(model_t *m, int node);
void model_set_data(mnode_t *n, const uint8_t *data, uint32_t size);
void model_commit(model_t *m, int slot);
void model_close(model_t *m, int slot);
/* Closes every handle (committing writers), as an unmount after closing all files leaves it. */
void model_close_all(model_t *m);

/* The committed state as a view; with_priv: writers' private views in place of the committed
 * bytes, and their unlisted files in it (a writer's truncate lists a new file before its flush,
 * which the docs do not say: T14 pins that down; the random runs take either). */
void model_view(const model_t *m, view_t *v, int with_priv);
/* Rebuilds the model from a view: all handles closed. */
void model_from_view(model_t *m, const view_t *v);

/*
 * Whether an observed view is one a cut or failure of a call may leave: before and after are
 * the model before the call and after it completed. Paths whose state is the same in both
 * (committed and private) must be identical; the others may be either state, or per byte any of
 * them or zero. rename_from/rename_to: the call was a rename, the node must be found once.
 */
int model_allowed(const model_t *before, const model_t *after, const view_t *obs, const char *rename_from, const char *rename_to, char *why,
                  size_t n);

#endif
