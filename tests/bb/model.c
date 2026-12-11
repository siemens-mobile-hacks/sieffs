/* SPDX-License-Identifier: MIT */
#include <stdlib.h>
#include <string.h>
#include "model.h"
#include "hash.h"
#include "tests.h"

void model_add_gen(mhandle_t *h, uint32_t gen) {
	if (!(h->ngens & 31))
		h->gens = realloc(h->gens, sizeof(uint32_t) * (size_t)(h->ngens + 32));
	h->gens[h->ngens++] = gen;
}

int model_handle_byte(const mhandle_t *h, uint32_t off, uint8_t b) {
	for (int i = 0; i < h->ngens; i++)
		if (tag_byte(h->serial, h->gens[i], off) == b)
			return 1;
	return 0;
}

int model_writer_byte(const model_t *m, const char *path, uint32_t off, uint8_t b) {
	int node, parent;
	const char *last;
	if (model_lookup(m, path, &node, &parent, &last, 1) || node < 0 || m->n[node].writer < 0)
		return 0;
	return model_handle_byte(&m->h[m->n[node].writer], off, b);
}

void model_init(model_t *m) {
	memset(m, 0, sizeof(*m));
	m->n[0].used = 1;
	m->n[0].parent = -1;
	m->n[0].is_dir = 1;
	m->n[0].writer = -1;
	for (int i = 0; i < ENV_FILES; i++)
		m->h[i].node = -1;
}

void model_free(model_t *m) {
	for (int i = 0; i < M_NODES; i++)
		free(m->n[i].data);
	for (int i = 0; i < ENV_FILES; i++)
	{
		free(m->h[i].priv);
		free(m->h[i].gens);
	}
	memset(m, 0, sizeof(*m));
}

static uint8_t *dup(const uint8_t *d, uint32_t n) {
	uint8_t *p = malloc(n ? n : 1);
	if (d && n)
		memcpy(p, d, n);
	return p;
}

void model_copy(model_t *dst, const model_t *src) {
	model_free(dst);
	memcpy(dst, src, sizeof(*dst));
	for (int i = 0; i < M_NODES; i++)
		if (src->n[i].data)
			dst->n[i].data = dup(src->n[i].data, src->n[i].size);
	for (int i = 0; i < ENV_FILES; i++)
		if (src->h[i].priv)
			dst->h[i].priv = dup(src->h[i].priv, src->h[i].psize);
	for (int i = 0; i < ENV_FILES; i++)
		if (src->h[i].gens) {
			dst->h[i].gens = malloc(sizeof(uint32_t) * (size_t)((src->h[i].ngens + 32) & ~31));
			memcpy(dst->h[i].gens, src->h[i].gens, sizeof(uint32_t) * (size_t)src->h[i].ngens);
		}
}

static int same(const char *a, const char *b) {
	uint16_t ua[SIEFFS_NAME_MAX * 2], ub[SIEFFS_NAME_MAX * 2];
	int na = utf8_to_utf16(a, ua, SIEFFS_NAME_MAX * 2), nb = utf8_to_utf16(b, ub, SIEFFS_NAME_MAX * 2);
	return na >= 0 && nb >= 0 && ffs_same_name(ua, na, ub, nb);
}

int model_child(const model_t *m, int dir, const char *name, int with_unlisted) {
	for (int i = 1; i < M_NODES; i++)
		if (m->n[i].used && m->n[i].parent == dir && (with_unlisted || !m->n[i].unlisted) && same(m->n[i].name, name))
			return i;
	return -1;
}

int model_lookup(const model_t *m, const char *path, int *node, int *parent, const char **last, int with_unlisted) {
	static char comp[SIEFFS_PATH_MAX + 8];
	int cur = 0;
	const char *p = path;
	*node = -1;
	*parent = -1;
	*last = "";
	if (*p != '/')
		return SIEFFS_ERR_INVAL;
	while (*p == '/')
		p++;
	if (!*p) {
		*node = 0;
		return 0;
	}
	for (;;) {
		const char *end = strchr(p, '/');
		size_t len = end ? (size_t)(end - p) : strlen(p);
		memcpy(comp, p, len);
		comp[len] = 0;
		if (!m->n[cur].is_dir)
			return SIEFFS_ERR_NOTDIR;
		*parent = cur;
		*last = p;
		int c = model_child(m, cur, comp, with_unlisted);
		if (!end || !end[1]) {
			*node = c;
			return c < 0 ? SIEFFS_ERR_NOENT : 0;
		}
		if (c < 0) {
			*parent = -1;
			return SIEFFS_ERR_NOENT;
		}
		cur = c;
		p = end + 1;
	}
}

void model_path(const model_t *m, int node, char *out, size_t n) {
	char tmp[VIEW_PATH];
	if (node == 0) {
		snprintf(out, n, "/");
		return;
	}
	out[0] = 0;
	while (node > 0) {
		snprintf(tmp, sizeof(tmp), "/%s%s", m->n[node].name, out);
		snprintf(out, n, "%s", tmp);
		node = m->n[node].parent;
	}
}

int model_is_under(const model_t *m, int node, int dir) {
	while (node >= 0) {
		if (node == dir)
			return 1;
		node = m->n[node].parent;
	}
	return 0;
}

int model_busy(const model_t *m, int node) {
	for (int i = 1; i < M_NODES; i++)
		if (m->n[i].used && model_is_under(m, i, node) && (m->n[i].writer >= 0 || m->n[i].readers || m->n[i].unlisted))
			return 1;
	return 0;
}

int model_has_children(const model_t *m, int dir, int with_unlisted) {
	for (int i = 1; i < M_NODES; i++)
		if (m->n[i].used && m->n[i].parent == dir && (with_unlisted || !m->n[i].unlisted))
			return 1;
	return 0;
}

int model_new_node(model_t *m, int parent, const char *name, int is_dir) {
	for (int i = 1; i < M_NODES; i++)
		if (!m->n[i].used) {
			mnode_t *n = &m->n[i];
			memset(n, 0, sizeof(*n));
			n->used = 1;
			n->parent = parent;
			snprintf(n->name, sizeof(n->name), "%s", name);
			n->is_dir = is_dir;
			n->writer = -1;
			n->attr = is_dir ? SIEFFS_ATTR_DIR : 0;
			if (!is_dir)
				n->data = dup(NULL, 0);
			return i;
		}
	return -1;
}

void model_remove(model_t *m, int node) {
	free(m->n[node].data);
	memset(&m->n[node], 0, sizeof(m->n[node]));
}

void model_set_data(mnode_t *n, const uint8_t *data, uint32_t size) {
	uint8_t *d = dup(data, size);
	free(n->data);
	n->data = d;
	n->size = size;
}

void model_commit(model_t *m, int slot) {
	mhandle_t *h = &m->h[slot];
	if (!h->open || !h->writing || h->node < 0)
		return;
	mnode_t *n = &m->n[h->node];
	model_set_data(n, h->priv, h->psize);
	n->unlisted = 0;
}

void model_close(model_t *m, int slot) {
	mhandle_t *h = &m->h[slot];
	if (!h->open)
		return;
	if (h->writing) {
		model_commit(m, slot);
		m->n[h->node].writer = -1;
	} else if (h->node >= 0) {
		m->n[h->node].readers--;
	}
	free(h->priv);
	free(h->gens);
	memset(h, 0, sizeof(*h));
	h->node = -1;
}

void model_close_all(model_t *m) {
	for (int i = 0; i < ENV_FILES; i++)
		model_close(m, i);
}

void model_view(const model_t *m, view_t *v, int with_priv) {
	char path[VIEW_PATH];
	view_clear(v);
	for (int i = 1; i < M_NODES; i++) {
		const mnode_t *n = &m->n[i];
		int listed = 1;
		if (!n->used)
			continue;
		for (int p = i; p > 0; p = m->n[p].parent)
			if (m->n[p].unlisted && !(with_priv && m->n[p].writer >= 0))
				listed = 0;
		if (!listed)
			continue;
		model_path(m, i, path, sizeof(path));
		if (with_priv && n->writer >= 0 && !m->h[n->writer].tainted) {
			const mhandle_t *h = &m->h[n->writer];
			view_add(v, path, 0, h->priv, h->psize)->attr = n->attr;
		} else {
			view_add(v, path, n->is_dir, n->data, n->size)->attr = n->attr;
		}
	}
	view_sort(v);
}

void model_from_view(model_t *m, const view_t *v) {
	model_free(m);
	model_init(m);
	for (int i = 0; i < v->count; i++) {
		const vnode_t *x = &v->n[i];
		char parent[VIEW_PATH];
		const char *slash = strrchr(x->path, '/');
		int node, par;
		const char *last;
		snprintf(parent, sizeof(parent), "%.*s", (int)(slash - x->path), x->path);
		if (!parent[0])
			strcpy(parent, "/");
		if (model_lookup(m, parent, &par, &node, &last, 1) || par < 0)
			continue;
		int k = model_new_node(m, par, slash + 1, x->is_dir);
		if (k < 0)
			continue;
		if (!x->is_dir)
			model_set_data(&m->n[k], x->data, x->size);
		m->n[k].attr = x->attr;
	}
}

typedef struct cand {
	const vnode_t *v[4];
	int nv, absent;
} cand_t;

int model_allowed(const model_t *before, const model_t *after, const view_t *obs, const char *rename_from, const char *rename_to, char *why,
                  size_t n) {
	view_t vs[4];
	int bad = 0;
	for (int i = 0; i < 4; i++)
		view_init(&vs[i]);
	model_view(before, &vs[0], 0);
	model_view(after, &vs[1], 0);
	model_view(before, &vs[2], 1);
	model_view(after, &vs[3], 1);
	/* Every path any of them or the observed view has. */
	view_t all;
	view_init(&all);
	for (int k = 0; k < 4; k++)
		for (int i = 0; i < vs[k].count; i++)
			if (!view_find(&all, vs[k].n[i].path))
				view_add(&all, vs[k].n[i].path, 1, NULL, 0);
	for (int i = 0; i < obs->count && !bad; i++) {
		if (!view_find(&all, obs->n[i].path)) {
			snprintf(why, n, "%s appeared (in no allowed state)", obs->n[i].path);
			bad = 1;
		}
	}
	for (int i = 0; i < all.count && !bad; i++) {
		const char *p = all.n[i].path;
		const vnode_t *o = view_find(obs, p);
		cand_t c = {{0}, 0, 0};
		int identical = 1;
		for (int k = 0; k < 4; k++) {
			const vnode_t *x = view_find(&vs[k], p);
			if (!x)
				c.absent = 1;
			else
				c.v[c.nv++] = x;
		}
		if (c.absent && c.nv)
			identical = 0;
		for (int k = 1; k < c.nv && identical; k++) {
			const vnode_t *a = c.v[0], *b = c.v[k];
			if (a->is_dir != b->is_dir || a->size != b->size || (!a->is_dir && memcmp(a->data, b->data, a->size)))
				identical = 0;
		}
		if (!o) {
			if (!c.absent) {
				snprintf(why, n, "%s is missing", p);
				bad = 1;
			}
			continue;
		}
		/* A writer whose bytes the model lost track of may have put them there: the bytes are
		 * checked one by one below. */
		int nt, pt;
		const char *lt;
		int tainted = !model_lookup(before, p, &nt, &pt, &lt, 1) && nt >= 0 && before->n[nt].writer >= 0 &&
		              before->h[before->n[nt].writer].tainted;
		if (identical && !tainted) {
			const vnode_t *a = c.v[0];
			if (a->is_dir != o->is_dir || a->size != o->size || (!a->is_dir && memcmp(a->data, o->data, a->size))) {
				snprintf(why, n, "%s changed (untouched by the call): size %u, expected %u", p, o->size, a->size);
				bad = 1;
			}
			continue;
		}
		int kind_ok = 0, size_ok = 0;
		for (int k = 0; k < c.nv; k++) {
			if (c.v[k]->is_dir == o->is_dir)
				kind_ok = 1;
			if (c.v[k]->size == o->size)
				size_ok = 1;
		}
		if (!kind_ok) {
			snprintf(why, n, "%s is a %s in no allowed state", p, o->is_dir ? "directory" : "file");
			bad = 1;
			continue;
		}
		if (o->is_dir)
			continue;
		int nb, np;
		const char *nl;
		int written = (!model_lookup(before, p, &nb, &np, &nl, 1) && nb >= 0 && before->n[nb].writer >= 0) ||
		              (!model_lookup(after, p, &nb, &np, &nl, 1) && nb >= 0 && after->n[nb].writer >= 0);
		if (!size_ok && !(c.absent && o->size == 0) && !written) {
			snprintf(why, n, "%s has size %u, in no allowed state", p, o->size);
			bad = 1;
			continue;
		}
		for (uint32_t b = 0; b < o->size && !bad; b++) {
			int ok = o->data[b] == 0 || model_writer_byte(before, p, b, o->data[b]) || model_writer_byte(after, p, b, o->data[b]);
			for (int k = 0; k < c.nv && !ok; k++)
				if (!c.v[k]->is_dir && b < c.v[k]->size && c.v[k]->data[b] == o->data[b])
					ok = 1;
			if (!ok) {
				snprintf(why, n, "%s byte %u is %02x, in no allowed state (stale or foreign)", p, b, o->data[b]);
				bad = 1;
			}
		}
	}
	if (!bad && rename_from && rename_to) {
		const vnode_t *f = view_find(obs, rename_from), *t = view_find(obs, rename_to);
		const vnode_t *t0 = view_find(&vs[0], rename_to);
		if (strcmp(rename_from, rename_to)) {
			if (f && t && !t0) {
				snprintf(why, n, "rename: both %s and %s are there", rename_from, rename_to);
				bad = 1;
			} else if (!f && !t && view_find(&vs[0], rename_from)) {
				snprintf(why, n, "rename: neither %s nor %s is there", rename_from, rename_to);
				bad = 1;
			}
		}
	}
	for (int i = 0; i < 4; i++)
		view_free(&vs[i]);
	view_free(&all);
	return bad;
}
