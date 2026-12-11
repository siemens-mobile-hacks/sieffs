/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "rops.h"
#include "tests.h"

static const char *const paths[] = {
	"/a", "/A", "/b", "/Жж", "/жЖ", "/D", "/d", "/F",
	"/D/a", "/D/b", "/D/E", "/D/e", "/D/E/a", "/D/E/c", "/F/a", "/F/b",
	"/F/D", "/x/a", "/a/b", "/D/E/F",
	"/name-of-a-hundred-characters-0123456789-0123456789-0123456789-0123456789-0123456789-0123456789-xyz",
	"/D/ЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖЖ",
	"/c", "/D/c",
};
#define NPATHS ((int)(sizeof(paths) / sizeof(paths[0])))
#define NSLOTS 8
#define TMP_SLOT (ENV_FILES - 2)
#define MODEL_CAP (64u << 20)

const char *rops_path(int i) {
	return paths[i % NPATHS];
}

int rops_npaths(void) {
	return NPATHS;
}

typedef struct ent {
	char name[SIEFFS_NAME_MAX * 4 + 1];
	uint32_t size;
	int is_dir;
} ent_t;

typedef struct runner {
	const rcfg_t *c;
	env_t e, sh;
	model_t m, before, after;
	rng_t rng;
	char why[700];
	int failed;
	int faulted;          /* a fault was injected since the last mount: ROFS is accepted */
	int remount_at;
	rstats_t st;
	uint8_t *wbuf, *rbuf;
	uint32_t wlen;
	const void *wptr;
	sieffs_stat_t stat;
	ent_t ents[256];
	int nents;
	view_t v1, v2;
	const char *ren_from, *ren_to;
	int last_rc, drove;
} runner_t;

static int fail(runner_t *r, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#include <stdarg.h>
static int fail(runner_t *r, const char *fmt, ...) {
	va_list ap;
	if (r->failed)
		return 1;
	r->failed = 1;
	va_start(ap, fmt);
	vsnprintf(r->why, sizeof(r->why), fmt, ap);
	va_end(ap);
	return 1;
}

static int reveal(runner_t *r, int node, int idx);
static int reveal_view(runner_t *r, const view_t *v, int idx);

static sieffs_volume_t *V(runner_t *r) {
	return &r->e.ram->vol;
}

static const char *opname(int k) {
	static const char *const names[] = {"open", "close", "flush", "read", "write", "seek", "trunc", "unlink", "mkdir", "rmdir",
	                                    "rename", "stat", "readdir", "setattr", "settime", "statvfs", "gc", "clock", "remount", "walk"};
	return k < OP__N ? names[k] : "?";
}

/* ---------------------------------------------------------------------------------------------
 * The driver side: one call, its arguments from the op (and r->wbuf for writes).
 */
static int drive_raw(runner_t *r, const op_t *op);
static void rops_print_one(const op_t *o, FILE *out);
static int rops_trace;

static int drive(runner_t *r, const op_t *op) {
	r->last_rc = drive_raw(r, op);
	r->drove = 1;
	return r->last_rc;
}

static int drive_raw(runner_t *r, const op_t *op) {
	env_ram_t *ram = r->e.ram;
	sieffs_file_t *f = &ram->files[op->slot % NSLOTS];
	switch (op->kind) {
	case OP_OPEN: {
		int acc = op->flags & 3;
		return sieffs_open(&ram->vol, paths[op->p1 % NPATHS], op->flags, acc ? ram->pieces[op->slot % NSLOTS] : NULL, f);
	}
	case OP_CLOSE: return sieffs_close(f);
	case OP_FLUSH: return sieffs_flush(f);
	case OP_READ: return sieffs_read(f, r->rbuf, (uint32_t)op->a);
	case OP_WRITE: return sieffs_write(f, r->wptr, r->wlen);
	case OP_SEEK: return sieffs_seek(f, op->a, op->whence);
	case OP_TRUNC: return sieffs_truncate(f, (uint32_t)op->a);
	case OP_UNLINK: return sieffs_unlink(&ram->vol, paths[op->p1 % NPATHS]);
	case OP_MKDIR: return sieffs_mkdir(&ram->vol, paths[op->p1 % NPATHS]);
	case OP_RMDIR: return sieffs_rmdir(&ram->vol, paths[op->p1 % NPATHS]);
	case OP_RENAME: return sieffs_rename(&ram->vol, paths[op->p1 % NPATHS], paths[op->p2 % NPATHS]);
	case OP_STAT: return sieffs_stat(&ram->vol, paths[op->p1 % NPATHS], &r->stat);
	case OP_READDIR: {
		sieffs_dirent_t de;
		int rc = sieffs_opendir(&ram->vol, paths[op->p1 % NPATHS], &ram->dirs[0]);
		r->nents = 0;
		if (rc)
			return rc;
		while ((rc = sieffs_readdir(&ram->dirs[0], &de)) == 1 && r->nents < 256) {
			ent_t *x = &r->ents[r->nents++];
			snprintf(x->name, sizeof(x->name), "%s", de.name);
			x->size = de.size;
			x->is_dir = de.is_dir;
		}
		sieffs_closedir(&ram->dirs[0]);
		return rc < 0 ? rc : 0;
	}
	case OP_SETATTR: return sieffs_set_attr(&ram->vol, paths[op->p1 % NPATHS], (uint16_t)op->a);
	case OP_SETTIME: return sieffs_set_time(&ram->vol, paths[op->p1 % NPATHS], (uint32_t)op->a);
	case OP_GC: return sieffs_gc(&ram->vol, (uint32_t)op->a);
	default: return 0;
	}
}

/* Whether the call can write to the flash (a read can flush a pending piece). */
static int may_write(const op_t *op) {
	switch (op->kind) {
	case OP_CLOSE: case OP_FLUSH: case OP_READ: case OP_WRITE: case OP_TRUNC: case OP_UNLINK: case OP_MKDIR:
	case OP_RMDIR: case OP_RENAME: case OP_SETATTR: case OP_SETTIME: case OP_GC: case OP_OPEN:
		return 1;
	default:
		return 0;
	}
}

/* ---------------------------------------------------------------------------------------------
 * Result codes against what the model expects.
 */
enum { X_OK, X_ERR, X_NOSPC, X_ROFS, X_BAD };

static int expect(runner_t *r, const op_t *op, int idx, int rc, int exp, int strict, int may_nospc) {
	if (rc == SIEFFS_ERR_ROFS && r->faulted && exp >= 0)
		return X_ROFS;
	if (exp >= 0) {
		if (rc == exp)
			return X_OK;
		if (rc == SIEFFS_ERR_NOSPC && may_nospc)
			return X_NOSPC;
		fail(r, "op %d %s %s: returned %s (%d), expected %d", idx, opname(op->kind), op->kind == OP_RENAME ? paths[op->p2 % NPATHS] : paths[op->p1 % NPATHS],
		     bb_err(rc), rc, exp);
		return X_BAD;
	}
	if (rc >= 0 || (strict && rc != exp)) {
		fail(r, "op %d %s %s: returned %s, expected %s%s", idx, opname(op->kind), paths[op->p1 % NPATHS], bb_err(rc), strict ? "" : "an error like ",
		     bb_err(exp));
		return X_BAD;
	}
	return X_ERR;
}

/* ---------------------------------------------------------------------------------------------
 * Checks of the visible state.
 */
static int check_walk(runner_t *r, const char *ctx) {
	char why[400];
	view_from_driver(V(r), &r->v1);
	if (r->v1.err)
		return fail(r, "%s: walk: %s", ctx, r->v1.why);
	if (model_allowed(&r->m, &r->m, &r->v1, NULL, NULL, why, sizeof(why)))
		return fail(r, "%s: driver and model differ: %s", ctx, why);
	return reveal_view(r, &r->v1, -1);
}

static int writers_open(const runner_t *r) {
	for (int i = 0; i < ENV_FILES; i++)
		if (r->m.h[i].open && r->m.h[i].writing)
			return 1;
	return 0;
}

static int any_open(const runner_t *r) {
	for (int i = 0; i < ENV_FILES; i++)
		if (r->m.h[i].open)
			return 1;
	return 0;
}

/* The image as a cut right after this call would leave it, mounted by the driver (T17): it
 * mounts, its view is the model's, fsck and fw_model are clean. */
static int check_shadow(runner_t *r, const char *ctx) {
	char why[400];
	int rc;
	ff_load(&r->sh.ff, r->e.ff.sim.data);
	r->sh.ff.sim.failed = 0;
	rc = env_mount(&r->sh, 0);
	if (rc)
		return fail(r, "%s: the driver does not mount the image a cut now would leave: %s", ctx, bb_err(rc));
	view_from_driver(&r->sh.ram->vol, &r->v2);
	if (r->v2.err)
		return fail(r, "%s: walk of the image a cut now would leave: %s", ctx, r->v2.why);
	if (model_allowed(&r->m, &r->m, &r->v2, NULL, NULL, why, sizeof(why)))
		return fail(r, "%s: the image a cut now would leave reads otherwise: %s", ctx, why);
	if (env_image_problem(&r->sh, why, sizeof(why), NULL))
		return fail(r, "%s: the image a cut now would leave, after the driver's mount: %s", ctx, why);
	env_unmount(&r->sh);
	return 0;
}

static int check_quiet(runner_t *r, const char *ctx) {
	char why[400];
	view_t fv;
	if (check_walk(r, ctx))
		return 1;
	if (writers_open(r))
		return 0;
	view_init(&fv);
	if (env_image_problem(&r->e, why, sizeof(why), &fv)) {
		view_free(&fv);
		return fail(r, "%s: %s", ctx, why);
	}
	if (!r->faulted && view_diff(&r->v1, &fv, why, sizeof(why))) {
		view_free(&fv);
		return fail(r, "%s: the driver and the image checker differ: %s", ctx, why);
	}
	view_free(&fv);
	return 0;
}

/* Reads a file's bytes through the driver (TMP_SLOT): -1 when it is not there. */
static int read_file(runner_t *r, const char *path, uint8_t **data, uint32_t *size) {
	sieffs_file_t *f = &r->e.ram->files[TMP_SLOT];
	sieffs_stat_t st;
	int rc = sieffs_stat(V(r), path, &st);
	*data = NULL;
	*size = 0;
	if (rc)
		return -1;
	if (sieffs_open(V(r), path, SIEFFS_O_RDONLY, NULL, f))
		return -2;
	*data = malloc(st.size + 1);
	uint32_t got = 0;
	while (got < st.size) {
		rc = sieffs_read(f, *data + got, st.size - got);
		if (rc <= 0)
			break;
		got += (uint32_t)rc;
	}
	sieffs_close(f);
	*size = got;
	return got == st.size ? 0 : -3;
}

/* Whether the bytes a file shows are its committed bytes, zeros, or bytes its writer w wrote
 * since its open (a piece it completed on the way): else the index of the first other byte. */
static long foreign_byte(const mnode_t *n, const mhandle_t *w, const uint8_t *d, uint32_t s) {
	for (uint32_t i = 0; i < s; i++) {
		if (d[i] == 0 || (i < n->size && d[i] == n->data[i]))
			continue;
		if (w && ((w->priv && i < w->psize && d[i] == w->priv[i]) || model_handle_byte(w, i, d[i])))
			continue;
		return (long)i;
	}
	return -1;
}

/* The file is whatever the driver now shows (after a refused write, or its writer's truncate,
 * read or close), which must be made of the committed bytes, the writer's and zeros; the model
 * takes it. what says why, for the failure. */
static int adopt(runner_t *r, int node, const mhandle_t *w, int idx, const char *what) {
	char path[VIEW_PATH];
	uint8_t *d;
	uint32_t s;
	mnode_t *n = &r->m.n[node];
	model_path(&r->m, node, path, sizeof(path));
	int rc = read_file(r, path, &d, &s);
	if (rc == -1) {
		free(d);
		if (n->unlisted) {
			if (n->writer < 0)
				model_remove(&r->m, node);
			return 0;
		}
		return fail(r, "op %d: %s: %s is gone", idx, what, path);
	}
	if (rc) {
		free(d);
		return fail(r, "op %d: %s: %s does not read (%d)", idx, what, path, rc);
	}
	long bad = foreign_byte(n, w, d, s);
	if (bad >= 0) {
		uint8_t b = d[bad];
		free(d);
		return fail(r, "op %d: %s: %s byte %ld is %02x: stale or foreign", idx, what, path, bad, b);
	}
	model_set_data(n, d, s);
	n->unlisted = 0;
	free(d);
	return 0;
}

/* A writer's pieces are on the flash as it completes them (W1), and its truncate writes the
 * header: the model takes what another handle sees, which must be the writer's bytes. */
static int sync_committed(runner_t *r, int node, int idx) {
	mnode_t *n = &r->m.n[node];
	const mhandle_t *w = n->writer >= 0 ? &r->m.h[n->writer] : NULL;
	if (!w)
		return 0;
	return adopt(r, node, w, idx, "open for writing, seen through another handle");
}

/* Closes slot s in the model without committing, and makes the model take what the driver shows. */
static int close_adopt(runner_t *r, int s, int idx, const char *what) {
	mhandle_t hc = r->m.h[s];
	int node = hc.node;
	r->m.h[s].priv = NULL;
	r->m.h[s].gens = NULL;
	r->m.h[s].writing = 0;
	r->m.n[node].readers++;
	model_close(&r->m, s);
	r->m.n[node].writer = -1;
	int ret = adopt(r, node, &hc, idx, what);
	free(hc.priv);
	free(hc.gens);
	return ret;
}

/* The driver shows a file the model holds unlisted (its writer truncated or read it): it must
 * show the writer's bytes or zeros; from now on it is listed. */
static int reveal(runner_t *r, int node, int idx) {
	mnode_t *n = &r->m.n[node];
	if (!n->unlisted)
		return 0;
	const mhandle_t *w = n->writer >= 0 ? &r->m.h[n->writer] : NULL;
	if (!w)
		return fail(r, "op %d: a file created and never flushed, with no writer, is found", idx);
	return adopt(r, node, w, idx, "created, not flushed, found");
}

static int reveal_view(runner_t *r, const view_t *v, int idx) {
	char p[VIEW_PATH];
	for (int i = 1; i < M_NODES; i++) {
		mnode_t *n = &r->m.n[i];
		if (!n->used || !n->unlisted)
			continue;
		model_path(&r->m, i, p, sizeof(p));
		if (view_find(v, p) && reveal(r, i, idx))
			return 1;
	}
	return 0;
}

/* A close or flush refused with NOSPC leaves the pieces it wrote with nothing leading to them
 * until the next mount (T9 asserts it): tolerated in the random runs up to that mount. */
static void nospc_close(runner_t *r) {
	r->e.fsck_orphans_ok = 1;
	r->st.nospc_leaks++;
}

/* Where a refused write leaves the position is not documented: anywhere from where it started
 * to its end; the model takes it. */
static int nospc_pos(runner_t *r, int s, int idx, uint32_t len) {
	mhandle_t *h = &r->m.h[s];
	int p = sieffs_seek(&r->e.ram->files[s], 0, SIEFFS_SEEK_CUR);
	if (p < 0 || (uint32_t)p < h->pos || (uint64_t)p > (uint64_t)h->pos + len)
		return fail(r, "op %d: after a write of %u from %u refused with NOSPC the position is %s (%d)", idx, len, h->pos, bb_err(p), p);
	if ((uint32_t)p == h->pos)
		r->st.nospc_stay++;
	h->pos = (uint32_t)p;
	return sync_committed(r, h->node, idx);
}

static int close_all(runner_t *r, int idx) {
	for (int s = 0; s < NSLOTS; s++) {
		mhandle_t *h = &r->m.h[s];
		if (!h->open)
			continue;
		int rc = sieffs_close(&r->e.ram->files[s]);
		if (rops_trace || bb_env_int("BB_TRACE", 0))
			fprintf(stderr, "        -> %-9s (remount's close[%d])\n", bb_err(rc), s);
		if (rc == SIEFFS_ERR_NOSPC && h->writing)
			nospc_close(r);
		if (h->writing && (rc == SIEFFS_ERR_NOSPC || (rc == SIEFFS_ERR_ROFS && r->faulted) || h->tainted)) {
			if (close_adopt(r, s, idx, "closed after a refused write"))
				return 1;
		} else if (rc) {
			return fail(r, "op %d: close of slot %d: %s", idx, s, bb_err(rc));
		} else {
			model_close(&r->m, s);
		}
	}
	return 0;
}

static int do_remount(runner_t *r, int idx) {
	char ctx[64], why[400];
	int rc;
	snprintf(ctx, sizeof(ctx), "op %d remount", idx);
	if (close_all(r, idx))
		return 1;
	if (check_quiet(r, ctx))
		return 1;
	view_copy(&r->v2, &r->v1);
	rc = env_unmount(&r->e);
	if (rc && !(r->faulted && rc == SIEFFS_ERR_ROFS))
		return fail(r, "%s: unmount: %s", ctx, bb_err(rc));
	env_mark_t mk = env_mark(&r->e);
	rc = env_mount(&r->e, 0);
	if (rc)
		return fail(r, "%s: mount: %s", ctx, bb_err(rc));
	if (!r->faulted && !r->e.fsck_orphans_ok && (env_writes_since(&r->e, mk) || V(r)->repairs || V(r)->mended || V(r)->readonly))
		return fail(r, "%s: mount after a clean unmount wrote %ld ops (repairs %u, mended %u, readonly %d)", ctx, env_writes_since(&r->e, mk),
		            V(r)->repairs, V(r)->mended, V(r)->readonly);
	r->faulted = 0;
	r->e.fsck_orphans_ok = 0;
	r->e.fsck_incomplete_ok = 0;
	if (check_quiet(r, ctx))
		return 1;
	if (view_diff(&r->v2, &r->v1, why, sizeof(why)))
		return fail(r, "%s: the remount changed the view: %s", ctx, why);
	r->st.remounts++;
	return 0;
}

/* ---------------------------------------------------------------------------------------------
 * One op against the driver and the model.
 */
static int exec(runner_t *r, const op_t *op, int idx) {
	model_t *m = &r->m;
	int s = op->slot % NSLOTS;
	mhandle_t *h = &m->h[s];
	const char *path = paths[op->p1 % NPATHS];
	int node, parent, rc, x;
	const char *last;
	r->ren_from = r->ren_to = NULL;

	switch (op->kind) {
	case OP_OPEN: {
		int acc = op->flags & 3, writing = acc != 0, creat = op->flags & SIEFFS_O_CREAT, exp = 0, strict = 0, un = -1, newnode = 0;
		if (h->open)
			return -1;
		int lr = model_lookup(m, path, &node, &parent, &last, 0);
		if (parent >= 0 && node < 0)
			un = model_child(m, parent, last, 1);
		if (lr == SIEFFS_ERR_NOTDIR || (lr && parent < 0)) {
			exp = SIEFFS_ERR_NOENT;
		} else if (node >= 0) {
			if (m->n[node].is_dir)
				exp = SIEFFS_ERR_ISDIR;
			else if (creat && (op->flags & SIEFFS_O_EXCL))
				exp = SIEFFS_ERR_EXIST, strict = 1;
			else if (writing && m->n[node].writer >= 0)
				exp = SIEFFS_ERR_BUSY, strict = 1;
		} else if (un >= 0) {
			if (writing && creat)
				exp = SIEFFS_ERR_BUSY, strict = 1;
			else
				exp = SIEFFS_ERR_NOENT;
		} else if (creat && writing) {
			newnode = 1;
		} else {
			exp = SIEFFS_ERR_NOENT;
		}
		rc = drive(r, op);
		if (un >= 0 && !writing && rc == 0) {
			if (reveal(r, un, idx))
				return 1;
			node = un;
			exp = 0;
		}
		x = expect(r, op, idx, rc, exp, strict, newnode);
		if (x == X_BAD)
			return 1;
		if (x != X_OK)
			return 0;
		if (newnode) {
			node = model_new_node(m, parent, last, 0);
			if (node < 0)
				return fail(r, "model full");
			m->n[node].unlisted = 1;
		}
		memset(h, 0, sizeof(*h));
		h->open = 1;
		h->node = node;
		h->flags = op->flags;
		h->writing = writing;
		if (writing) {
			uint32_t keep = (op->flags & SIEFFS_O_TRUNC) ? 0 : m->n[node].size;
			h->priv = malloc(keep ? keep : 1);
			memcpy(h->priv, m->n[node].data, keep);
			h->psize = keep;
			h->serial = (uint32_t)node + 1;
			m->n[node].writer = s;
			for (int i = 0; i < ENV_FILES; i++)
				if (m->h[i].open && !m->h[i].writing && m->h[i].node == node)
					m->h[i].relaxed = 1;
		} else {
			m->n[node].readers++;
			if (m->n[node].writer >= 0)
				h->relaxed = 1;
		}
		return 0;
	}
	case OP_CLOSE:
	case OP_FLUSH: {
		if (!h->open)
			return -1;
		rc = drive(r, op);
		if (!h->writing) {
			if (op->kind == OP_CLOSE) {
				if (rc)
					return fail(r, "op %d close of a reader: %s", idx, bb_err(rc));
				model_close(m, s);
			}
			return 0;
		}
		node = h->node;
		if (rc == 0 && !h->tainted) {
			if (op->kind == OP_CLOSE)
				model_close(m, s);
			else
				model_commit(m, s);
			return 0;
		}
		if (rc && rc != SIEFFS_ERR_NOSPC && !(rc == SIEFFS_ERR_ROFS && r->faulted))
			return fail(r, "op %d %s of slot %d: %s", idx, opname(op->kind), s, bb_err(rc));
		if (rc == SIEFFS_ERR_NOSPC) {
			r->st.nospc++;
			nospc_close(r);
		}
		if (op->kind == OP_CLOSE)
			return close_adopt(r, s, idx, "close refused or after a refused write");
		h->tainted = 1;
		return adopt(r, node, h, idx, "flush refused or after a refused write");
	}
	case OP_READ: {
		uint32_t len = (uint32_t)op->a;
		if (!h->open)
			return -1;
		rc = drive(r, op);
		if (h->writing && (h->flags & 3) == SIEFFS_O_WRONLY) {
			/* Asserted on its own in T15 (a write-only handle reads after a truncate). */
			if (rc > 0) {
				r->st.wronly_reads++;
				h->pos += (uint32_t)rc;
			}
			return 0;
		}
		if (h->writing && rc >= 0 && sync_committed(r, h->node, idx))
			return 1;
		if (h->writing && h->tainted) {
			if (rc > 0)
				h->pos += (uint32_t)rc;
			return 0;
		}
		if (rc < 0) {
			if (rc == SIEFFS_ERR_NOSPC && h->writing) {
				r->st.nospc++;
				return 0;
			}
			if (rc == SIEFFS_ERR_ROFS && r->faulted)
				return 0;
			return fail(r, "op %d read of slot %d: %s", idx, s, bb_err(rc));
		}
		if ((uint32_t)rc > len)
			return fail(r, "op %d read returned %d for %u", idx, rc, len);
		if (h->writing) {
			uint32_t want = h->pos >= h->psize ? 0 : h->psize - h->pos;
			if (want > len)
				want = len;
			if ((uint32_t)rc != want)
				return fail(r, "op %d writer's read at %u of %u returned %d, expected %u", idx, h->pos, len, rc, want);
			if (memcmp(r->rbuf, h->priv + h->pos, want)) {
				uint32_t k = 0;
				while (r->rbuf[k] == h->priv[h->pos + k])
					k++;
				return fail(r, "op %d writer's read at %u: byte %u is %02x, expected %02x", idx, h->pos, h->pos + k, r->rbuf[k], h->priv[h->pos + k]);
			}
		} else {
			mnode_t *n = &m->n[h->node];
			if (h->relaxed) {
				const mhandle_t *w = n->writer >= 0 ? &m->h[n->writer] : NULL;
				for (uint32_t k = 0; k < (uint32_t)rc; k++) {
					uint32_t o = h->pos + k;
					uint8_t b = r->rbuf[k];
					if (b == 0 || (o < n->size && n->data[o] == b) || (w && w->priv && o < w->psize && w->priv[o] == b) ||
					    (w && model_handle_byte(w, o, b)))
						continue;
					return fail(r, "op %d reader's read (file being written) at %u: %02x in no allowed state", idx, o, b);
				}
			} else {
				uint32_t want = h->pos >= n->size ? 0 : n->size - h->pos;
				if (want > len)
					want = len;
				if ((uint32_t)rc != want)
					return fail(r, "op %d reader's read at %u of %u returned %d, expected %u", idx, h->pos, len, rc, want);
				if (memcmp(r->rbuf, n->data + h->pos, want))
					return fail(r, "op %d reader's read at %u: wrong bytes", idx, h->pos);
			}
		}
		h->pos += (uint32_t)rc;
		return 0;
	}
	case OP_WRITE: {
		if (!h->open)
			return -1;
		uint32_t len = (uint32_t)op->a;
		rc = drive(r, op);
		if (!h->writing) {
			if (rc >= 0)
				return fail(r, "op %d write on a read-only handle returned %d", idx, rc);
			return 0;
		}
		model_add_gen(h, (uint32_t)idx);
		if ((uint64_t)h->pos + len > 0x7FFFFFFFu) {
			if (rc != SIEFFS_ERR_RANGE)
				return fail(r, "op %d write of %u at %u returned %s, expected RANGE", idx, len, h->pos, bb_err(rc));
			return 0;
		}
		if (h->tainted || (uint64_t)h->pos + len > MODEL_CAP) {
			if (rc == SIEFFS_ERR_NOSPC) {
				r->st.nospc++;
				return nospc_pos(r, s, idx, len);
			}
			if (rc >= 0 && (uint32_t)rc != len)
				return fail(r, "op %d write of %u returned %d", idx, len, rc);
			if (rc >= 0) {
				if ((uint64_t)h->pos + len > MODEL_CAP)
					h->tainted = 1;
				else {
					if (h->pos + len > h->psize) {
						h->priv = realloc(h->priv, h->pos + len);
						if (h->pos > h->psize)
							memset(h->priv + h->psize, 0, h->pos - h->psize);
						h->psize = h->pos + len;
					}
					if (r->wptr)
						memcpy(h->priv + h->pos, r->wptr, len);
					else
						memset(h->priv + h->pos, 0, len);
				}
				h->pos += len;
				return sync_committed(r, h->node, idx);
			}
			return 0;
		}
		x = expect(r, op, idx, rc, (int)len, 0, 1);
		if (x == X_BAD)
			return 1;
		if (x == X_ROFS)
			return 0;
		/* NOSPC: the intended bytes stay the private view's, as the set the file may show. */
		if (x == X_NOSPC) {
			r->st.nospc++;
			h->tainted = 1;
		}
		if (h->pos + len > h->psize) {
			h->priv = realloc(h->priv, h->pos + len ? h->pos + len : 1);
			if (h->pos > h->psize)
				memset(h->priv + h->psize, 0, h->pos - h->psize);
			h->psize = h->pos + len;
		}
		if (r->wptr)
			memcpy(h->priv + h->pos, r->wptr, len);
		else
			memset(h->priv + h->pos, 0, len);
		if (x == X_NOSPC)
			return nospc_pos(r, s, idx, len);
		h->pos += len;
		return sync_committed(r, h->node, idx);
	}
	case OP_SEEK: {
		if (!h->open)
			return -1;
		int64_t base = 0;
		int known = 1;
		rc = drive(r, op);
		if (op->whence == SIEFFS_SEEK_CUR)
			base = h->pos;
		else if (op->whence == SIEFFS_SEEK_END) {
			if (h->writing)
				base = h->psize, known = !h->tainted;
			else
				base = m->n[h->node].size, known = !h->relaxed;
		}
		int64_t np = base + op->a;
		if (!known) {
			if (rc >= 0)
				h->pos = (uint32_t)rc;
			return 0;
		}
		if (np < 0 || np > 0x7FFFFFFF) {
			if (rc != SIEFFS_ERR_RANGE)
				return fail(r, "op %d seek to %lld returned %s, expected RANGE", idx, (long long)np, bb_err(rc));
			return 0;
		}
		if (rc != (int)np)
			return fail(r, "op %d seek (%d, whence %d) from %u returned %s (%d), expected %lld", idx, op->a, op->whence, h->pos, bb_err(rc), rc,
			            (long long)np);
		h->pos = (uint32_t)np;
		return 0;
	}
	case OP_TRUNC: {
		if (!h->open)
			return -1;
		uint32_t size = (uint32_t)op->a;
		rc = drive(r, op);
		if (!h->writing) {
			if (rc >= 0)
				return fail(r, "op %d truncate on a read-only handle returned %d", idx, rc);
			return 0;
		}
		if (size > 0x7FFFFFFFu) {
			if (rc >= 0)
				return fail(r, "op %d truncate to %u returned %d", idx, size, rc);
			return 0;
		}
		if (h->tainted || size > MODEL_CAP) {
			if (rc == SIEFFS_ERR_NOSPC)
				r->st.nospc++;
			if (rc == 0 && size > MODEL_CAP)
				h->tainted = 1;
			if (rc == 0 && size <= MODEL_CAP) {
				h->priv = realloc(h->priv, size ? size : 1);
				if (size > h->psize)
					memset(h->priv + h->psize, 0, size - h->psize);
				h->psize = size;
			}
			if (rc == 0 && size <= MODEL_CAP)
				return sync_committed(r, h->node, idx);
			return 0;
		}
		x = expect(r, op, idx, rc, 0, 0, 1);
		if (x == X_BAD)
			return 1;
		if (x == X_ROFS)
			return 0;
		if (x == X_NOSPC) {
			r->st.nospc++;
			h->tainted = 1;
		}
		if (sync_committed(r, h->node, idx))
			return 1;
		{
			/* Not documented: a truncate below the position moves it to the new end. Either is taken. */
			int p = sieffs_seek(&r->e.ram->files[s], 0, SIEFFS_SEEK_CUR);
			if (p != (int)h->pos && !(h->pos > size && p == (int)size))
				return fail(r, "op %d truncate to %u from position %u left the position at %d", idx, size, h->pos, p);
			h->pos = (uint32_t)p;
		}
		h->priv = realloc(h->priv, size ? size : 1);
		if (size > h->psize)
			memset(h->priv + h->psize, 0, size - h->psize);
		h->psize = size;
		return 0;
	}
	case OP_UNLINK: {
		int exp = 0;
		int lr = model_lookup(m, path, &node, &parent, &last, 0);
		if (node >= 0 && model_busy(m, node))
			return -1;
		if (node < 0 && parent >= 0 && model_child(m, parent, last, 1) >= 0)
			return -1;
		if (lr || node < 0)
			exp = SIEFFS_ERR_NOENT;
		else if (m->n[node].is_dir)
			exp = SIEFFS_ERR_ISDIR;
		rc = drive(r, op);
		x = expect(r, op, idx, rc, exp, 0, 0);
		if (x == X_BAD)
			return 1;
		if (x == X_OK && exp == 0)
			model_remove(m, node);
		return 0;
	}
	case OP_MKDIR: {
		int exp = 0, strict = 0;
		int lr = model_lookup(m, path, &node, &parent, &last, 1);
		if (node >= 0)
			exp = SIEFFS_ERR_EXIST, strict = 1;
		else if (lr == SIEFFS_ERR_NOTDIR || parent < 0)
			exp = SIEFFS_ERR_NOENT;
		rc = drive(r, op);
		x = expect(r, op, idx, rc, exp, strict, 1);
		if (x == X_BAD)
			return 1;
		if (x == X_NOSPC)
			r->st.nospc++;
		if (x == X_OK && exp == 0 && model_new_node(m, parent, last, 1) < 0)
			return fail(r, "model full");
		return 0;
	}
	case OP_RMDIR: {
		int exp = 0, strict = 0;
		int lr = model_lookup(m, path, &node, &parent, &last, 0);
		if (node > 0 && model_busy(m, node) && !model_has_children(m, node, 1))
			return -1;
		if (node > 0 && model_has_children(m, node, 0) == 0 && model_has_children(m, node, 1) && model_busy(m, node)) {
			/* only an unlisted file in it: NOTEMPTY (differences.md) */
		}
		if (lr || node < 0)
			exp = SIEFFS_ERR_NOENT;
		else if (!m->n[node].is_dir)
			exp = SIEFFS_ERR_NOTDIR;
		else if (model_has_children(m, node, 1))
			exp = SIEFFS_ERR_NOTEMPTY, strict = 1;
		rc = drive(r, op);
		x = expect(r, op, idx, rc, exp, strict, 1);
		if (x == X_BAD)
			return 1;
		if (x == X_NOSPC)
			r->st.nospc++;
		if (x == X_OK && exp == 0)
			model_remove(m, node);
		return 0;
	}
	case OP_RENAME: {
		const char *to = paths[op->p2 % NPATHS];
		int dnode, dparent, exp = 0, either = 0;
		const char *dlast;
		int lr = model_lookup(m, path, &node, &parent, &last, 0);
		int dr = model_lookup(m, to, &dnode, &dparent, &dlast, 0);
		if (node > 0 && model_busy(m, node))
			return -1;
		if (node < 0 && parent >= 0 && model_child(m, parent, last, 1) >= 0)
			return -1;
		if (dnode > 0 && model_busy(m, dnode))
			return -1;
		if (dnode < 0 && dparent >= 0 && model_child(m, dparent, dlast, 1) >= 0)
			return -1;
		if (node == 0 || dnode == 0)
			return -1;
		if (lr || node < 0)
			exp = SIEFFS_ERR_NOENT;
		else if (dr == SIEFFS_ERR_NOTDIR || dparent < 0)
			exp = SIEFFS_ERR_NOENT;
		else if (m->n[node].is_dir && model_is_under(m, dparent, node))
			exp = SIEFFS_ERR_INVAL;
		else if (dnode == node)
			either = 1;
		else if (dnode >= 0) {
			if (m->n[node].is_dir != m->n[dnode].is_dir)
				exp = m->n[dnode].is_dir ? SIEFFS_ERR_ISDIR : SIEFFS_ERR_NOTDIR;
			else if (m->n[dnode].is_dir && model_has_children(m, dnode, 1))
				exp = SIEFFS_ERR_NOTEMPTY;
			else
				either = 1; /* D1 says refused; the driver replaces: either is taken */
		}
		r->ren_from = path;
		r->ren_to = to;
		rc = drive(r, op);
		if (either && rc < 0 && rc != SIEFFS_ERR_NOSPC)
			return 0;
		x = expect(r, op, idx, rc, exp, 0, 1);
		if (x == X_BAD)
			return 1;
		if (x == X_NOSPC)
			r->st.nospc++;
		if (x != X_OK || exp)
			return 0;
		if (dnode >= 0 && dnode != node)
			model_remove(m, dnode);
		m->n[node].parent = dparent;
		snprintf(m->n[node].name, sizeof(m->n[node].name), "%s", dlast);
		return 0;
	}
	case OP_STAT: {
		int lr = model_lookup(m, path, &node, &parent, &last, 0);
		rc = drive(r, op);
		if (lr && rc == 0 && parent >= 0 && (node = model_child(m, parent, last, 1)) >= 0) {
			if (reveal(r, node, idx))
				return 1;
			lr = 0;
		}
		x = expect(r, op, idx, rc, lr ? SIEFFS_ERR_NOENT : 0, 0, 0);
		if (x != X_OK || lr)
			return x == X_BAD;
		mnode_t *n = &m->n[node];
		if (strcmp(r->stat.name, n->name))
			return fail(r, "op %d stat %s: name '%s', expected '%s'", idx, path, r->stat.name, n->name);
		if (!!(r->stat.attributes & SIEFFS_ATTR_DIR) != n->is_dir)
			return fail(r, "op %d stat %s: attributes %x for a %s", idx, path, r->stat.attributes, n->is_dir ? "directory" : "file");
		if (n->attr_known && r->stat.attributes != n->attr)
			return fail(r, "op %d stat %s: attributes %x, set %x", idx, path, r->stat.attributes, n->attr);
		if (!n->is_dir && n->writer < 0 && r->stat.size != n->size)
			return fail(r, "op %d stat %s: size %u, expected %u", idx, path, r->stat.size, n->size);
		return 0;
	}
	case OP_READDIR: {
		int lr = model_lookup(m, path, &node, &parent, &last, 0);
		int exp = lr ? SIEFFS_ERR_NOENT : (!m->n[node].is_dir ? SIEFFS_ERR_NOTDIR : 0);
		rc = drive(r, op);
		x = expect(r, op, idx, rc, exp, 0, 0);
		if (x != X_OK || exp)
			return x == X_BAD;
		for (int k = 0; k < r->nents; k++) {
			int c = model_child(m, node, r->ents[k].name, 1);
			if (c >= 0 && m->n[c].unlisted && reveal(r, c, idx))
				return 1;
		}
		int count = 0;
		for (int i = 1; i < M_NODES; i++) {
			mnode_t *n = &m->n[i];
			if (!n->used || n->parent != node || n->unlisted)
				continue;
			count++;
			int found = 0;
			for (int k = 0; k < r->nents; k++)
				if (!strcmp(r->ents[k].name, n->name)) {
					found++;
					if (r->ents[k].is_dir != n->is_dir || (!n->is_dir && n->writer < 0 && r->ents[k].size != n->size))
						return fail(r, "op %d readdir %s: %s listed as %s of %u bytes", idx, path, n->name, r->ents[k].is_dir ? "dir" : "file",
						            r->ents[k].size);
				}
			if (found != 1)
				return fail(r, "op %d readdir %s: %s listed %d times", idx, path, n->name, found);
		}
		if (count != r->nents)
			return fail(r, "op %d readdir %s: %d entries, expected %d", idx, path, r->nents, count);
		return 0;
	}
	case OP_SETATTR:
	case OP_SETTIME: {
		int lr = model_lookup(m, path, &node, &parent, &last, 0);
		if (node >= 0 && model_busy(m, node))
			return -1;
		if (node < 0 && parent >= 0 && model_child(m, parent, last, 1) >= 0)
			return -1;
		if (op->kind == OP_SETATTR && node >= 0 && m->n[node].is_dir)
			return -1;
		rc = drive(r, op);
		x = expect(r, op, idx, rc, lr ? SIEFFS_ERR_NOENT : 0, 0, 1);
		if (x == X_BAD)
			return 1;
		if (x == X_NOSPC)
			r->st.nospc++;
		if (x == X_OK && !lr && op->kind == OP_SETATTR) {
			m->n[node].attr = (uint16_t)op->a;
			m->n[node].attr_known = 1;
		}
		return 0;
	}
	case OP_STATVFS: {
		uint32_t total, freeb;
		sieffs_statvfs(V(r), &total, &freeb);
		if (freeb > total)
			return fail(r, "op %d statvfs: free %u > total %u", idx, freeb, total);
		return 0;
	}
	case OP_GC:
		rc = drive(r, op);
		if (rc < 0 && !(r->faulted && rc == SIEFFS_ERR_ROFS))
			return fail(r, "op %d gc: %s", idx, bb_err(rc));
		return 0;
	case OP_CLOCK:
		sieffs_set_clock(V(r), (uint32_t)op->a);
		return 0;
	case OP_REMOUNT:
		return do_remount(r, idx);
	case OP_WALK: {
		char ctx[32];
		snprintf(ctx, sizeof(ctx), "op %d walk", idx);
		return check_walk(r, ctx);
	}
	}
	return -1;
}

static void prepare(runner_t *r, const op_t *op, int idx) {
	const mhandle_t *h = &r->m.h[op->slot % NSLOTS];
	r->wlen = op->kind == OP_WRITE ? (uint32_t)op->a : 0;
	r->wptr = r->wbuf;
	if (op->kind == OP_WRITE) {
		/* write(NULL) over a whole piece keeps its old bytes (T6 asserts it): the random runs
		 * write a buffer of zeros instead unless BB_NULL_WRITES=1, not to stop at it. */
		if ((op->b & 1) && bb_env_int("BB_NULL_WRITES", 0))
			r->wptr = NULL;
		else if (op->b & 1)
			memset(r->wbuf, 0, r->wlen);
		else
			tag_fill(r->wbuf, r->wlen, h->serial, (uint32_t)idx, h->pos);
	}
}

/* ---------------------------------------------------------------------------------------------
 * T2: a cut of power at op k of the call, checked on a copy of the image.
 */
static int check_cut(runner_t *r, const op_t *op, int idx, long k, int torn, int keep) {
	char why[400], ctx[96];
	int rc, clean;
	snprintf(ctx, sizeof(ctx), "op %d %s, %s at flash op %ld", idx, opname(op->kind), torn ? "torn cut" : "cut", k);
	ff_load(&r->sh.ff, r->e.ff.sim.data);
	r->sh.ff.sim.failed = 0;
	if (!torn && env_fw(&r->sh, &clean, why, sizeof(why)))
		return fail(r, "%s: the firmware would not boot on the cut image: %s", ctx, why);
	env_mark_t mk = env_mark(&r->sh);
	rc = env_mount(&r->sh, 1);
	if (rc)
		return fail(r, "%s: readonly mount: %s", ctx, bb_err(rc));
	if (env_writes_since(&r->sh, mk))
		return fail(r, "%s: a readonly mount wrote %ld ops", ctx, env_writes_since(&r->sh, mk));
	view_from_driver(&r->sh.ram->vol, &r->v2);
	if (r->v2.err)
		return fail(r, "%s: readonly walk: %s", ctx, r->v2.why);
	if (model_allowed(&r->before, &r->after, &r->v2, r->ren_from, r->ren_to, why, sizeof(why)))
		return fail(r, "%s: readonly mount shows a state neither before nor after: %s", ctx, why);
	env_unmount(&r->sh);
	rc = env_mount(&r->sh, 0);
	if (rc)
		return fail(r, "%s: mount: %s", ctx, bb_err(rc));
	if (r->sh.ram->vol.readonly && !torn)
		return fail(r, "%s: mounts read only", ctx);
	view_from_driver(&r->sh.ram->vol, &r->v2);
	if (r->v2.err)
		return fail(r, "%s: walk: %s", ctx, r->v2.why);
	if (model_allowed(&r->before, &r->after, &r->v2, r->ren_from, r->ren_to, why, sizeof(why)))
		return fail(r, "%s: the mount shows a state neither before nor after: %s", ctx, why);
	if (!r->sh.ram->vol.readonly && env_image_problem(&r->sh, why, sizeof(why), NULL))
		return fail(r, "%s: after the mount's repairs: %s", ctx, why);
	if (r->sh.ff.d3_hazards)
		return fail(r, "%s: the mount's repairs left a D3 hazard at 0x%x", ctx, r->sh.ff.d3_where);
	env_unmount(&r->sh);
	view_copy(&r->v1, &r->v2);
	mk = env_mark(&r->sh);
	rc = env_mount(&r->sh, 0);
	if (rc)
		return fail(r, "%s: second mount: %s", ctx, bb_err(rc));
	if (env_writes_since(&r->sh, mk))
		return fail(r, "%s: the second mount wrote %ld ops (repairs %u mended %u): repairs not idempotent", ctx, env_writes_since(&r->sh, mk),
		            r->sh.ram->vol.repairs, r->sh.ram->vol.mended);
	view_from_driver(&r->sh.ram->vol, &r->v2);
	if (view_diff(&r->v1, &r->v2, why, sizeof(why)))
		return fail(r, "%s: the second mount reads otherwise: %s", ctx, why);
	if (!keep)
		env_unmount(&r->sh);
	r->st.cuts++;
	return 0;
}

static int sweep(runner_t *r, const op_t *op, int idx, long nops) {
	long ks[64];
	int nk = 0, cont = -1;
	int maxk = r->c->cut_samples;
	if (nops <= maxk) {
		for (long k = 0; k < nops; k++)
			ks[nk++] = k;
	} else {
		ks[nk++] = 0;
		ks[nk++] = nops - 1;
		while (nk < maxk && nk < 64)
			ks[nk++] = (long)rng_below(&r->rng, (uint32_t)nops);
	}
	if (rng_chance(&r->rng, (uint32_t)r->c->continue_pct))
		cont = (int)rng_below(&r->rng, (uint32_t)nk);
	model_copy(&r->after, &r->m);
	env_snap(&r->e, 1);
	r->st.sweeps++;
	for (int i = 0; i < nk; i++) {
		int torn = rng_chance(&r->rng, 30);
		env_restore(&r->e, 0);
		ff_arm(&r->e.ff, torn ? FF_TORN_CUT : FF_CUT, ks[i], rng_next(&r->rng));
		drive(r, op);
		ff_power_on(&r->e.ff);
		if (check_cut(r, op, idx, ks[i], torn, i == cont))
			return 1;
		if (i == cont) {
			/* Go on from the state the cut left, as the mount left it. */
			env_unmount(&r->sh);
			ff_load(&r->e.ff, r->sh.ff.sim.data);
			memcpy(r->e.ff.erase_count, r->sh.ff.erase_count, sizeof(long) * r->e.c.nblocks);
			int rc = env_mount(&r->e, 0);
			if (rc)
				return fail(r, "op %d: mount of the continued cut state: %s", idx, bb_err(rc));
			model_from_view(&r->m, &r->v1);
			r->e.fsck_cut = 1;
			r->faulted = 0;
			return 0;
		}
	}
	env_restore(&r->e, 1);
	return 0;
}

/* ---------------------------------------------------------------------------------------------
 * T3: the call with one flash operation failing.
 */
static int fault_trial(runner_t *r, const op_t *op, int idx, long dp, long de, long dr) {
	ff_kind_t kinds[5];
	long counts[5];
	int nk = 0, rc, s = op->slot % NSLOTS;
	char why[400], ctx[96];
	if (dp) {
		kinds[nk] = FF_PROG_FAIL, counts[nk++] = dp;
		kinds[nk] = FF_PROG_PARTIAL, counts[nk++] = dp;
	}
	if (de) {
		kinds[nk] = FF_ERASE_FAIL, counts[nk++] = de;
		kinds[nk] = FF_ERASE_PARTIAL, counts[nk++] = de;
	}
	if (dr)
		kinds[nk] = FF_READ_FAIL, counts[nk++] = dr;
	if (!nk)
		return 0;
	int which = (int)rng_below(&r->rng, (uint32_t)nk);
	long at = (long)rng_below(&r->rng, (uint32_t)counts[which]);
	static const char *const kname[] = {"none", "PROG_FAIL", "PROG_PARTIAL", "ERASE_FAIL", "ERASE_PARTIAL", "READ_FAIL"};
	snprintf(ctx, sizeof(ctx), "op %d %s with %s at its flash op %ld", idx, opname(op->kind), kname[kinds[which]], at);
	model_copy(&r->after, &r->m);
	model_copy(&r->m, &r->before);
	env_restore(&r->e, 0);
	ff_arm(&r->e.ff, kinds[which], at, rng_next(&r->rng));
	rc = drive(r, op);
	ff_disarm(&r->e.ff);
	if (bb_env_int("BB_TRACE", 0) >= 2)
		fprintf(stderr, "  fault: %s -> %s\n", ctx, bb_err(rc));
	r->st.faults++;
	r->faulted = 1;
	r->e.fsck_cut = 1;
	r->e.fsck_incomplete_ok = 1;
	if (rc < 0) {
		r->st.fault_errors++;
		/* Records a refused call had written, or had still to delete, stay until the next
		 * mount, as after NOSPC (doc/differences.md); a refused read may hide where they are. */
		r->e.fsck_orphans_ok = 1;
	}
	if (r->e.ff.sim.failed)
		return fail(r, "%s: flash rules broken: %s", ctx, r->e.ff.sim.why);
	/* The live volume and the flash say the same. */
	view_from_driver(V(r), &r->v1);
	if (r->v1.err)
		return fail(r, "%s: walk after the failure: %s", ctx, r->v1.why);
	ff_load(&r->sh.ff, r->e.ff.sim.data);
	if (env_mount(&r->sh, 1))
		return fail(r, "%s: readonly mount of the image the failure left", ctx);
	view_from_driver(&r->sh.ram->vol, &r->v2);
	env_unmount(&r->sh);
	if (view_diff(&r->v1, &r->v2, why, sizeof(why)))
		return fail(r, "%s: RAM and flash out of step: live vs remounted: %s", ctx, why);
	if (model_allowed(&r->before, &r->after, &r->v1, r->ren_from, r->ren_to, why, sizeof(why)))
		return fail(r, "%s: returned %s, the volume shows a state neither before nor after: %s", ctx, bb_err(rc), why);
	if (rc >= 0) {
		/* The driver got over it: the call's effect is the model's after. */
		model_copy(&r->m, &r->after);
		return check_walk(r, ctx);
	}
	/* Take what the volume shows for the files, keep the handles. */
	for (int i = 1; i < M_NODES; i++) {
		mnode_t *n = &r->m.n[i];
		char p[VIEW_PATH];
		if (!n->used || n->unlisted)
			continue;
		model_path(&r->m, i, p, sizeof(p));
		const vnode_t *v = view_find(&r->v1, p);
		if (!v) {
			if (!model_busy(&r->m, i))
				model_remove(&r->m, i);
			continue;
		}
		if (!n->is_dir)
			model_set_data(n, v->data, v->size);
	}
	for (int i = 0; i < r->v1.count; i++) {
		int nd, pa;
		const char *la;
		const vnode_t *v = &r->v1.n[i];
		if (model_lookup(&r->m, v->path, &nd, &pa, &la, 1) == SIEFFS_ERR_NOENT && pa >= 0) {
			nd = model_new_node(&r->m, pa, strrchr(v->path, '/') + 1, v->is_dir);
			if (nd >= 0 && !v->is_dir)
				model_set_data(&r->m.n[nd], v->data, v->size);
		} else if (nd >= 0 && r->m.n[nd].unlisted && !r->m.n[nd].is_dir) {
			r->m.n[nd].unlisted = 0;
			model_set_data(&r->m.n[nd], v->data, v->size);
		}
	}
	if (op->kind == OP_WRITE || op->kind == OP_TRUNC || op->kind == OP_FLUSH || op->kind == OP_READ || op->kind == OP_CLOSE) {
		mhandle_t *h = &r->m.h[s];
		if (h->open && h->writing) {
			h->tainted = 1;
			/* the private view the call meant, for the set the file may show */
			const mhandle_t *ah = &r->after.h[s];
			if (ah->open && ah->priv) {
				free(h->priv);
				h->priv = malloc(ah->psize ? ah->psize : 1);
				memcpy(h->priv, ah->priv, ah->psize);
				h->psize = ah->psize;
				for (int g = h->ngens; g < ah->ngens; g++)
					model_add_gen(h, ah->gens[g]);
			}
		}
		if (h->open && op->kind != OP_CLOSE) {
			/* Where a failed call leaves the position is not documented: between where it was and
			 * where the call meant to leave it; the model takes it. */
			uint32_t lo = h->pos < r->after.h[s].pos ? h->pos : r->after.h[s].pos;
			uint32_t hi = h->pos < r->after.h[s].pos ? r->after.h[s].pos : h->pos;
			int p = sieffs_seek(&r->e.ram->files[s], 0, SIEFFS_SEEK_CUR);
			if (p < 0 || (uint32_t)p < lo || (uint32_t)p > hi)
				return fail(r, "%s: after the failure the position is %s (%d), not between %u and %u", ctx, bb_err(p), p, lo, hi);
			h->pos = (uint32_t)p;
		}
		if (op->kind == OP_CLOSE && h->open) {
			/* The close failed: the handle must still close, or say it is closed. */
			sieffs_close(&r->e.ram->files[s]);
			if (h->writing) {
				if (close_adopt(r, s, idx, "closed again after a failed close"))
					return 1;
			} else {
				model_close(&r->m, s);
			}
		}
	}
	if (r->e.ff.sim.failed)
		return fail(r, "%s: flash rules broken after: %s", ctx, r->e.ff.sim.why);
	r->remount_at = idx + 30;
	return 0;
}

/* ---------------------------------------------------------------------------------------------
 */
static int run_one(runner_t *r, const op_t *op_in, int idx) {
	int rc;
	op_t opc = *op_in;
	const op_t *op = &opc;
	/* Opens fail often: a handle op on a closed slot goes to the next open one, or opens one when
	 * none is; an open of a busy slot goes to the next free one. */
	int want_open = opc.kind != OP_OPEN;
	if (opc.kind <= OP_TRUNC && r->m.h[opc.slot % NSLOTS].open != want_open) {
		int t = 1;
		while (t < NSLOTS && r->m.h[(opc.slot + t) % NSLOTS].open != want_open)
			t++;
		if (t < NSLOTS)
			opc.slot = (uint8_t)((opc.slot + t) % NSLOTS);
		else if (want_open) {
			opc.kind = OP_OPEN;
			opc.flags = SIEFFS_O_RDWR | SIEFFS_O_CREAT;
		}
	}
	int sweepable = r->c->mode == RM_CUTS && may_write(op) && rng_chance(&r->rng, (uint32_t)r->c->sweep_pct);
	int faultable = r->c->mode == RM_FAULTS && (may_write(op) || op->kind == OP_STAT || op->kind == OP_READDIR) &&
	                rng_chance(&r->rng, (uint32_t)r->c->fault_pct);
	char ctx[48];
	prepare(r, op, idx);
	if (sweepable || faultable) {
		model_copy(&r->before, &r->m);
		env_snap(&r->e, 0);
	}
	long p0 = r->e.ff.programs, e0 = r->e.ff.erases, rd0 = r->e.ff.reads, nospc0 = r->st.nospc;
	r->drove = 0;
	rc = exec(r, op, idx);
	if (r->st.nospc != nospc0) {
		r->e.fsck_orphans_ok = 1;
		/* T9's bug (a refused call leaves the size behind the chain), let through on request. */
		if (bb_env_int("BB_ALLOW_KNOWN", 0))
			r->e.fsck_cut = 1;
	}
	if (rops_trace || bb_env_int("BB_TRACE", 0)) {
		char rcs[24] = "";
		if (rc < 0)
			snprintf(rcs, sizeof(rcs), "(skipped)");
		else if (r->drove && r->last_rc >= 0)
			snprintf(rcs, sizeof(rcs), "-> %d", r->last_rc);
		else if (r->drove)
			snprintf(rcs, sizeof(rcs), "-> %s", bb_err(r->last_rc));
		fprintf(stderr, "    %3d %-12s ", idx, rcs);
		rops_print_one(op, stderr);
	}
	if (rc < 0) {
		r->st.skipped++;
		return 0;
	}
	if (rc)
		return 1;
	r->st.ops++;
	long dp = r->e.ff.programs - p0, de = r->e.ff.erases - e0, dr = r->e.ff.reads - rd0;
	snprintf(ctx, sizeof(ctx), "op %d %s", idx, opname(op->kind));
	if (!env_rules_ok_quiet(&r->e, r->why, sizeof(r->why)))
		return fail(r, "%s: %s", ctx, r->why);
	if (sweepable && dp + de > 0) {
		if (sweep(r, op, idx, dp + de))
			return 1;
	} else if (faultable) {
		if (fault_trial(r, op, idx, dp, de, dr))
			return 1;
	}
	/* T17: the firmware would boot on the image as this call left it, and change nothing; after a
	 * refused program it may have to mend the slot the program was in (differences.md). */
	{
		char why[400];
		int clean;
		if (env_fw(&r->e, &clean, why, sizeof(why)) || (!clean && !r->faulted))
			return fail(r, "%s: fw_model on the image the call left: %s", ctx, why);
	}
	if (r->c->check_every && idx % r->c->check_every == r->c->check_every - 1) {
		if (check_shadow(r, ctx))
			return 1;
		if (check_quiet(r, ctx))
			return 1;
	}
	if ((r->remount_at && idx >= r->remount_at) || (!any_open(r) && rng_chance(&r->rng, (uint32_t)r->c->remount_pct))) {
		r->remount_at = 0;
		if (do_remount(r, idx))
			return 1;
	}
	return 0;
}

int rops_run(const rcfg_t *c, const op_t *ops, int n, char *why, size_t wn, int *at, rstats_t *st) {
	runner_t *r = calloc(1, sizeof(runner_t));
	int bad = 0, i = 0;
	r->c = c;
	rng_seed(&r->rng, c->seed ^ 0xC0FFEEull);
	env_init(&r->e, &c->ec);
	env_init(&r->sh, &c->ec);
	r->sh.fsck_cut = 1;
	/* The torn leftovers T2 reports, let through on request to look past them. */
	r->e.fsck_torn_ok = r->sh.fsck_torn_ok = bb_env_int("BB_ALLOW_KNOWN", 0);
	model_init(&r->m);
	model_init(&r->before);
	model_init(&r->after);
	view_init(&r->v1);
	view_init(&r->v2);
	r->wbuf = malloc(5 * 4096 + 64);
	r->rbuf = malloc(5 * 4096 + 64);
	if (env_format_fresh(&r->e)) {
		fail(r, "format failed");
		bad = 1;
	}
	for (; i < n && !bad; i++)
		bad = run_one(r, &ops[i], i);
	if (!bad) {
		i = n;
		bad = do_remount(r, n);
	}
	if (bad) {
		snprintf(why, wn, "%s", r->why);
		*at = i - 1;
	}
	if (st) {
		st->ops += r->st.ops;
		st->skipped += r->st.skipped;
		st->nospc += r->st.nospc;
		st->sweeps += r->st.sweeps;
		st->cuts += r->st.cuts;
		st->faults += r->st.faults;
		st->fault_errors += r->st.fault_errors;
		st->remounts += r->st.remounts;
		st->wronly_reads += r->st.wronly_reads;
		st->nospc_leaks += r->st.nospc_leaks;
		st->nospc_stay += r->st.nospc_stay;
	}
	env_unmount(&r->e);
	env_unmount(&r->sh);
	env_free(&r->e);
	env_free(&r->sh);
	model_free(&r->m);
	model_free(&r->before);
	model_free(&r->after);
	view_free(&r->v1);
	view_free(&r->v2);
	free(r->wbuf);
	free(r->rbuf);
	free(r);
	return bad;
}

/* ---------------------------------------------------------------------------------------------
 * Generation.
 */
rcfg_t rops_config(uint64_t seed, int layout, int mode, int profile) {
	rcfg_t c;
	rng_t g;
	static const uint32_t chunks[] = {256, 512, 1024, 2048, 4096};
	static const uint32_t bss[] = {65536, 131072, 262144};
	static const uint32_t limits[] = {0, 0x200, 0xC00, 0};
	memset(&c, 0, sizeof(c));
	rng_seed(&g, seed);
	c.seed = seed;
	c.mode = mode;
	c.profile = profile;
	c.ec.layout = (sieffs_layout_t)layout;
	c.ec.chunk_size = chunks[rng_below(&g, 5)];
	c.ec.block_size = bss[rng_below(&g, profile == PROF_FILL ? 1 : 3)];
	c.ec.nblocks = rng_range(&g, 3, profile == PROF_FILL ? 5 : 8);
	c.ec.index_n = 64u << rng_below(&g, 7);
	c.ec.id_limit = limits[rng_below(&g, 4)];
	{
		uint32_t sf = rng_below(&g, 3);
		c.ec.scan_first = sf == 0 ? 0 : sf == 1 ? 1 : c.ec.nblocks - 1;
	}
	c.ec.region_rules = layout == SIEFFS_LAYOUT_ELKA;
	c.cut_samples = mode == RM_CUTS ? 6 : 0;
	c.sweep_pct = 35;
	c.fault_pct = 25;
	c.continue_pct = 25;
	c.check_every = 10;
	c.remount_pct = 2;
	return c;
}

static uint32_t gen_len(rng_t *g, uint32_t chunk) {
	switch (rng_below(g, 6)) {
	case 0: return rng_below(g, 17);
	case 1: return chunk - 1 + rng_below(g, 3);
	case 2: return 2 * chunk + rng_below(g, 3) - 1;
	case 3: return 1024 + rng_below(g, 3) - 1;
	default: return rng_below(g, 3 * chunk + 1);
	}
}

op_t *rops_generate(const rcfg_t *c, int n) {
	op_t *ops = calloc((size_t)n, sizeof(op_t));
	rng_t g;
	int open[NSLOTS] = {0};
	uint32_t chunk = c->ec.chunk_size;
	static const int w_default[OP__N] = {14, 10, 3, 9, 16, 6, 4, 4, 3, 2, 5, 4, 2, 2, 1, 1, 1, 1, 1, 1};
	static const int w_multi[OP__N] = {20, 12, 4, 14, 14, 6, 4, 1, 1, 1, 1, 4, 2, 1, 1, 1, 1, 1, 1, 1};
	static const int w_fill[OP__N] = {12, 10, 2, 3, 24, 3, 3, 6, 2, 1, 2, 2, 1, 1, 1, 2, 2, 0, 1, 1};
	const int *w = c->profile == PROF_MULTI ? w_multi : c->profile == PROF_FILL ? w_fill : w_default;
	int total = 0;
	rng_seed(&g, c->seed * 31 + 7);
	for (int k = 0; k < OP__N; k++)
		total += w[k];
	for (int i = 0; i < n; i++) {
		op_t *o = &ops[i];
		int pick = (int)rng_below(&g, (uint32_t)total), k = 0;
		while (pick >= w[k])
			pick -= w[k++];
		o->kind = (uint8_t)k;
		o->p1 = (uint16_t)rng_below(&g, NPATHS);
		if (c->profile == PROF_MULTI && rng_chance(&g, 70))
			o->p1 = (uint16_t)rng_below(&g, 3);
		o->p2 = (uint16_t)rng_below(&g, NPATHS);
		o->slot = (uint8_t)rng_below(&g, NSLOTS);
		if (k != OP_OPEN && k <= OP_TRUNC) {
			/* prefer an open slot */
			for (int t = 0; t < 4 && !open[o->slot]; t++)
				o->slot = (uint8_t)rng_below(&g, NSLOTS);
		}
		switch (k) {
		case OP_OPEN: {
			int acc = (int)rng_below(&g, 3);
			if (c->profile == PROF_MULTI && rng_chance(&g, 60))
				acc = 0;
			o->flags = (uint8_t)acc;
			if (acc) {
				if (rng_chance(&g, 70))
					o->flags |= SIEFFS_O_CREAT;
				if (rng_chance(&g, 25))
					o->flags |= SIEFFS_O_TRUNC;
				if ((o->flags & SIEFFS_O_CREAT) && rng_chance(&g, 10))
					o->flags |= SIEFFS_O_EXCL;
			}
			open[o->slot] = 1;
			break;
		}
		case OP_CLOSE: open[o->slot] = 0; break;
		case OP_READ: o->a = (int32_t)gen_len(&g, chunk); break;
		case OP_WRITE:
			o->a = (int32_t)gen_len(&g, chunk);
			if (c->profile == PROF_FILL && rng_chance(&g, 50))
				o->a = (int32_t)(3 * chunk + rng_below(&g, 4096));
			if (o->a > 5 * 4096)
				o->a = 5 * 4096;
			o->b = rng_chance(&g, 10);
			break;
		case OP_SEEK:
			o->whence = (uint8_t)rng_below(&g, 3);
			switch (rng_below(&g, 8)) {
			case 0: o->a = -(int32_t)rng_below(&g, 3 * chunk); break;
			case 1: o->a = INT32_MAX - (int32_t)rng_below(&g, 4); break;
			case 2: o->a = INT32_MIN; break;
			case 3: o->a = (int32_t)(chunk * rng_below(&g, 4)) + (int32_t)rng_below(&g, 3) - 1; break;
			default: o->a = (int32_t)rng_below(&g, 4 * chunk); break;
			}
			if (o->whence == SIEFFS_SEEK_SET && o->a < 0 && o->a != INT32_MIN && rng_chance(&g, 70))
				o->a = -o->a;
			break;
		case OP_TRUNC:
			switch (rng_below(&g, 5)) {
			case 0: o->a = 0; break;
			case 1: o->a = (int32_t)(chunk * rng_below(&g, 4)) + (int32_t)rng_below(&g, 3) - 1; break;
			case 2: o->a = (int32_t)rng_below(&g, 17); break;
			default: o->a = (int32_t)rng_below(&g, 4 * chunk); break;
			}
			if (o->a < 0)
				o->a = 0;
			break;
		case OP_SETATTR: {
			static const int32_t attrs[] = {0, SIEFFS_ATTR_HIDDEN, SIEFFS_ATTR_SYSTEM, SIEFFS_ATTR_ARCHIVE, SIEFFS_ATTR_ARCHIVE | SIEFFS_ATTR_HIDDEN};
			o->a = attrs[rng_below(&g, 5)];
			break;
		}
		case OP_SETTIME:
		case OP_CLOCK: o->a = (int32_t)sieffs_fat_time(2000 + rng_below(&g, 60), (uint8_t)rng_range(&g, 1, 12), (uint8_t)rng_range(&g, 1, 28), (uint8_t)rng_below(&g, 24), (uint8_t)rng_below(&g, 60), (uint8_t)rng_below(&g, 60)); break;
		case OP_GC: o->a = (int32_t)rng_below(&g, 3); break;
		case OP_REMOUNT: memset(open, 0, sizeof(open)); break;
		}
	}
	return ops;
}

void rops_print(const op_t *ops, int n, FILE *out) {
	for (int i = 0; i < n; i++) {
		fprintf(out, "    /* %3d */ {OP_%s, %u, 0x%x, %u, %u, %u, %d, %u}, ", i, opname(ops[i].kind), ops[i].slot, ops[i].flags, ops[i].whence,
		        ops[i].p1, ops[i].p2, ops[i].a, ops[i].b);
		rops_print_one(&ops[i], out);
	}
}

static void rops_print_one(const op_t *o, FILE *out) {
	{
		fprintf(out, "/* ");
		switch (o->kind) {
		case OP_OPEN: fprintf(out, "open[%u] %s flags %x", o->slot, paths[o->p1 % NPATHS], o->flags); break;
		case OP_RENAME: fprintf(out, "rename %s -> %s", paths[o->p1 % NPATHS], paths[o->p2 % NPATHS]); break;
		case OP_READ: case OP_WRITE: case OP_TRUNC: fprintf(out, "%s[%u] %d%s", opname(o->kind), o->slot, o->a, o->kind == OP_WRITE && (o->b & 1) ? " NULL" : ""); break;
		case OP_SEEK: fprintf(out, "seek[%u] %d whence %u", o->slot, o->a, o->whence); break;
		case OP_CLOSE: case OP_FLUSH: fprintf(out, "%s[%u]", opname(o->kind), o->slot); break;
		default: fprintf(out, "%s %s", opname(o->kind), paths[o->p1 % NPATHS]); break;
		}
		fprintf(out, " */\n");
	}
}

/* A failure's class: its message without the words that hold digits. */
static void failure_key(const char *why, char *key, size_t n) {
	size_t o = 0;
	const char *p = why;
	while (*p && o + 1 < n) {
		const char *end = strchr(p, ' ');
		size_t len = end ? (size_t)(end - p) : strlen(p);
		int digit = 0;
		for (size_t i = 0; i < len; i++)
			if (p[i] >= '0' && p[i] <= '9')
				digit = 1;
		if (!digit && o + len + 1 < n) {
			memcpy(key + o, p, len);
			o += len;
			key[o++] = ' ';
		}
		p = end ? end + 1 : p + len;
	}
	key[o] = 0;
}

static char shrink_key[700];

static int still_fails(const rcfg_t *c, const op_t *ops, int n) {
	char why[700], key[700];
	int at;
	if (!rops_run(c, ops, n, why, sizeof(why), &at, NULL))
		return 0;
	failure_key(why, key, sizeof(key));
	return !strcmp(key, shrink_key);
}

/* ddmin over the op list, then smaller lengths, keeping the failure's class. */
int rops_shrink(const rcfg_t *c, op_t *ops, int n, int budget) {
	int runs = 0;
	op_t *cand = malloc(sizeof(op_t) * (size_t)n);
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	int gran = 2;
	while (n >= 2 && runs < budget) {
		int chunk = (n + gran - 1) / gran, reduced = 0;
		for (int start = 0; start < n && runs < budget; start += chunk) {
			int m = 0;
			for (int i = 0; i < n; i++)
				if (i < start || i >= start + chunk)
					cand[m++] = ops[i];
			runs++;
			if (m && still_fails(c, cand, m)) {
				memcpy(ops, cand, sizeof(op_t) * (size_t)m);
				n = m;
				gran = gran > 2 ? gran - 1 : 2;
				reduced = 1;
				break;
			}
		}
		clock_gettime(CLOCK_MONOTONIC, &t1);
		if (t1.tv_sec - t0.tv_sec > 60)
			break;
		if (!reduced) {
			if (chunk == 1)
				break;
			gran = gran * 2 > n ? n : gran * 2;
		}
	}
	/* Halve sizes while it still fails. */
	for (int i = 0; i < n && runs < budget; i++) {
		while ((ops[i].kind == OP_WRITE || ops[i].kind == OP_READ) && ops[i].a > 1 && runs < budget) {
			op_t keep = ops[i];
			ops[i].a /= 2;
			runs++;
			if (!still_fails(c, ops, n)) {
				ops[i] = keep;
				break;
			}
		}
	}
	free(cand);
	return n;
}

int rops_seed(const rcfg_t *c, int nops, rstats_t *st) {
	char why[700];
	int at;
	op_t *ops = rops_generate(c, nops);
	int bad = rops_run(c, ops, nops, why, sizeof(why), &at, st);
	if (bad) {
		bb_fail(__FILE__, __LINE__, "%s chunk %u bs %u nblocks %u index %u id_limit 0x%x scan_first %u mode %d profile %d: %s",
		        bb_layout_name(c->ec.layout), c->ec.chunk_size, c->ec.block_size, c->ec.nblocks, c->ec.index_n, c->ec.id_limit,
		        c->ec.scan_first, c->mode, c->profile, why);
		if (!bb_env_int("BB_NOSHRINK", 0)) {
			failure_key(why, shrink_key, sizeof(shrink_key));
			int n = rops_shrink(c, ops, at + 1 < nops ? at + 1 : nops, bb_env_int("BB_SHRINK_RUNS", 60));
			char why2[700];
			int at2;
			if (rops_run(c, ops, n, why2, sizeof(why2), &at2, NULL)) {
				fprintf(stderr, "  shrunk to %d ops (rerun with BB_SEED=%llu; this list fails with: %s); the calls and what they returned:\n", n,
				        (unsigned long long)c->seed, why2);
				rops_trace = 1;
				rops_run(c, ops, n, why2, sizeof(why2), &at2, NULL);
				rops_trace = 0;
			}
		}
	}
	free(ops);
	return bad;
}
