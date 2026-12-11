/* SPDX-License-Identifier: MIT */
/*
 * Written from doc/stock-ffs.md (F1-F12, W2, M2, D3) and node-sie-ffs's reading of the SGOLD2
 * layout (a 16-byte header at the block's start, data packed after it, 16-byte FIT entries
 * growing down from the block's end), not from the driver's sources.
 */
#include <stdlib.h>
#include <string.h>
#include "fsck.h"
#include "hash.h"

#define MAXID 0x10000u

typedef struct rec {
	uint32_t block, fit, size, offset;
	uint8_t valid;
} rec_t;

typedef struct ctx {
	const uint8_t *img;
	const fsck_opts_t *o;
	fsck_report_t *r;
	int elka;
	uint32_t bs;
	rec_t *recs;         /* MAXID, by id */
	uint8_t *reached;    /* MAXID */
	uint8_t *via;        /* MAXID: a header reached through a live entry */
	uint32_t chunk;
} ctx_t;

static uint32_t g32(const uint8_t *b) {
	return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

static uint16_t g16(const uint8_t *b) {
	return (uint16_t)(b[0] | b[1] << 8);
}

static void err(ctx_t *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#include <stdarg.h>
static void err(ctx_t *c, const char *fmt, ...) {
	va_list ap;
	if (c->r->errors < 8) {
		va_start(ap, fmt);
		vsnprintf(c->r->msg[c->r->errors], sizeof(c->r->msg[0]), fmt, ap);
		va_end(ap);
	}
	c->r->errors++;
}

static int torn_left(ctx_t *c) {
	if (!c->o->torn_ok)
		return 0;
	c->r->torn_left++;
	return 1;
}

static uint32_t round_state(uint32_t v) {
	uint32_t cl = ~v, h = 0;
	int level;
	if (!cl)
		return 0xFFFFFFFFu;
	while (cl >> 1) {
		cl >>= 1;
		h++;
	}
	level = (int)(h | 1u);
	return level < 31 ? ~((1u << (level + 1)) - 1u) : 0;
}

/* F3: the part of a record in the data area. */
static uint32_t head_size(uint32_t size) {
	uint32_t tail = size & 0x3FFu;
	if (size <= 0x200u)
		return 0;
	if ((size & 0x1C00u) && tail && tail <= 0x200u)
		return size & ~0x3FFu;
	return size;
}

static uint32_t fit_size(const ctx_t *c, uint32_t size) {
	uint32_t head;
	if (!c->elka)
		return 16;
	head = head_size(size);
	if (head == size)
		return 32;
	return (1 + (size - head + 15) / 16) * 32;
}

/* Reads a record's bytes (F4 for the inline part). */
static void read_record(const ctx_t *c, const rec_t *rec, uint8_t *out) {
	const uint8_t *b = c->img + (size_t)rec->block * c->bs;
	if (!c->elka) {
		memcpy(out, b + rec->offset, rec->size);
		return;
	}
	uint32_t head = head_size(rec->size), n = rec->size - head;
	memcpy(out, b + rec->offset, head);
	for (uint32_t o = 0; o < n; o++) {
		uint32_t slot = (n - 1 - o) / 16;
		uint32_t addr = rec->fit - 32 * (slot + 1) + 16 - (n - 16 * slot - o);
		out[head + o] = b[addr];
	}
}

static int all_ff(const uint8_t *p, uint32_t n) {
	for (uint32_t i = 0; i < n; i++)
		if (p[i] != 0xFF)
			return 0;
	return 1;
}

static void scan_block(ctx_t *c, uint32_t bi) {
	const uint8_t *b = c->img + (size_t)bi * c->bs;
	uint32_t unit = c->elka ? 32 : 16;
	uint32_t off = c->elka ? c->bs - 64 : c->bs - 16;
	uint32_t data_end = c->elka ? 0 : 16;
	while (off >= unit) {
		uint32_t raw = g32(b + off), st = round_state(raw), id = g32(b + off + 4), size = g32(b + off + 8), offset = g32(b + off + 12);
		if (raw == 0xFFFFFFFFu) {
			if (!all_ff(b + off, 16))
				err(c, "block %u: free FIT entry at 0x%x is not erased", bi, off);
			break;
		}
		if (!c->o->raw && raw != 0xFFFFFFC0u && raw != 0xFFFFFF00u) {
			int incomplete = st == 0xFFFFFFFCu || st == 0xFFFFFFF0u;
			if (incomplete && c->o->incomplete_ok)
				c->r->incomplete++;
			else
				err(c, "block %u: FIT entry at 0x%x in state %08x", bi, off, raw);
		}
		if (size > (c->elka ? 0x1000u : 0xFFFFu)) {
			if (st != 0xFFFFFFFCu)
				err(c, "block %u: FIT entry at 0x%x of size %u", bi, off, size);
			break;
		}
		if (c->elka) {
			uint32_t head = head_size(size), n = size - head, m = (n + 15) / 16;
			if (!all_ff(b + off + 16, 16))
				err(c, "block %u: second 16 bytes of the entry slot at 0x%x not erased (F4)", bi, off);
			if (off < 32 * m) {
				err(c, "block %u: inline part of the entry at 0x%x runs out of the block", bi, off);
				break;
			}
			for (uint32_t s = 1; s <= m; s++)
				if (!all_ff(b + off - 32 * s + 16, 16))
					err(c, "block %u: second 16 bytes of an inline slot of the entry at 0x%x not erased (F4)", bi, off);
			if (m) {
				uint32_t low = n - 16 * (m - 1);
				if (!all_ff(b + off - 32 * m, 16 - low) && st == 0xFFFFFFC0u)
					err(c, "block %u: the lowest inline run of the entry at 0x%x is not right-justified in FF (F4)", bi, off);
			}
			if (head) {
				if (offset % 1024)
					err(c, "block %u: data area offset 0x%x of the entry at 0x%x not on 1 KiB", bi, offset, off);
				if (offset + ((head + 1023) & ~1023u) > off - 32 * m)
					err(c, "block %u: data of the entry at 0x%x (0x%x+%u) runs into the FIT", bi, off, offset, head);
				else if (offset + ((head + 1023) & ~1023u) > data_end)
					data_end = offset + ((head + 1023) & ~1023u);
			}
		} else if (st == 0xFFFFFF00u && size == 0 && offset == 0) {
			/* An entry a cut left at FFFFFFFC, zeroed and deleted by a mount (W2). */
		} else {
			if (offset < 16 || offset + size > off) {
				err(c, "block %u: record of the entry at 0x%x outside its block's data (0x%x+%u)", bi, off, offset, size);
			} else if (offset + size > data_end) {
				data_end = offset + size;
			}
			if ((offset & 1) && !c->o->raw)
				err(c, "block %u: record at odd offset 0x%x (the driver starts each on a word)", bi, offset);
		}
		if (st == 0xFFFFFFC0u) {
			c->r->valid++;
			if (id & 0xFF000000u)
				err(c, "block %u: valid entry at 0x%x with id %08x", bi, off, id);
			id &= 0xFFFFFFu;
			if (id >= MAXID || id >= (c->o->id_limit ? c->o->id_limit : 0xFFFFu)) {
				err(c, "block %u: valid record of id 0x%x past the limit", bi, id);
			} else if (c->recs[id].valid) {
				if (!c->o->raw)
					err(c, "id 0x%x valid twice: block %u and block %u", id, c->recs[id].block, bi);
			} else {
				c->recs[id].valid = 1;
				c->recs[id].block = bi;
				c->recs[id].fit = off;
				c->recs[id].size = size;
				c->recs[id].offset = offset;
				if (id > c->r->max_id)
					c->r->max_id = id;
			}
		} else if (st == 0xFFFFFF00u) {
			c->r->deleted++;
		}
		if (fit_size(c, size) > off) {
			off = 0;
			break;
		}
		off -= fit_size(c, size);
	}
	/* M2: the free slot at off, where the next entry would go, lies wholly above the data. */
	if (off != (c->elka ? c->bs - 64 : c->bs - 16) && off < data_end)
		err(c, "block %u: no free slot between data (0x%x) and the lowest entry (M2)", bi, data_end);
}

static int get(ctx_t *c, uint32_t id, uint8_t *buf, uint32_t *size) {
	if (id >= MAXID || !c->recs[id].valid)
		return -1;
	read_record(c, &c->recs[id], buf);
	*size = c->recs[id].size;
	return 0;
}

typedef struct qent {
	uint32_t id;
	char path[VIEW_PATH];
} qent_t;

static void walk_file(ctx_t *c, uint32_t hid, const uint8_t *h, const char *path, view_t *view) {
	uint32_t size = g32(h + 16), chunk = c->chunk;
	uint32_t npieces = (size + chunk - 1) / chunk;
	uint8_t *data = calloc(size ? size : 1, 1);
	uint8_t rec[4096], part[4096];
	uint32_t rs, k = 0, did = hid + 1, prev = hid, next = g32(h + 8);
	for (;;) {
		c->reached[did < MAXID ? did : 0] = 1;
		if (!get(c, did, rec, &rs)) {
			if (rs > chunk)
				err(c, "%s: piece %u of %u bytes, larger than a piece", path, k, rs);
			else if (k >= npieces && rs && !c->o->cut)
				err(c, "%s: piece %u (%u bytes) past the size %u", path, k, rs, size);
			else if (k + 1 < npieces && rs != chunk)
				err(c, "%s: piece %u of %u bytes is not the last and not whole (rule 8)", path, k, rs);
			else if (k + 1 == npieces && rs != size - k * chunk && !(c->o->cut && rs > size - k * chunk))
				err(c, "%s: last piece %u has %u bytes, the size says %u (rule 8)", path, k, rs, size - k * chunk);
			if (k < npieces)
				memcpy(data + k * chunk, rec, rs < size - k * chunk ? rs : size - k * chunk);
		}
		if (next == 0xFFFFFFFFu)
			break;
		k++;
		if (k >= npieces && !c->o->cut) {
			err(c, "%s: chain longer than its %u pieces", path, npieces);
			break;
		}
		if (next >= MAXID || next & 1) {
			if (!torn_left(c))
				err(c, "%s: part id 0x%x", path, next);
			break;
		}
		if (get(c, next, part, &rs)) {
			err(c, "%s: part 0x%x missing", path, next);
			break;
		}
		c->reached[next] = 1;
		if (rs != 12 || g32(part) != next || g32(part + 4) != prev)
			err(c, "%s: part 0x%x is [%x %x %x] size %u, prev should be 0x%x", path, next, g32(part), g32(part + 4), g32(part + 8), rs, prev);
		prev = next;
		did = next + 1;
		next = g32(part + 8);
	}
	if (view) {
		vnode_t *n = view_add(view, path, 0, data, size);
		n->attr = g16(h + 24);
		n->time = g32(h + 20);
	}
	free(data);
}

static void walk_tree(ctx_t *c, view_t *view) {
	qent_t *q = malloc(sizeof(qent_t) * 4096);
	int qh = 0, qt = 0, qcap = 4096;
	uint8_t hdr[4096], drec[4096], part[4096];
	uint32_t hs;
	q[qt].id = 10;
	strcpy(q[qt].path, "");
	qt++;
	c->reached[10] = 1;
	c->via[10] = 1;
	if (get(c, 10, hdr, &hs) || hs < 30 || g16(hdr + 24) != 0x8010 || g16(hdr + 26) != 1 || g16(hdr + 28) != '\\')
		err(c, "root header (id 10) missing or not F12's");
	while (qh < qt) {
		qent_t cur = q[qh++];
		uint32_t did = cur.id + 1, prev = cur.id, next, nrec = 0, live = 0;
		uint16_t names[64][SIEFFS_NAME_MAX];
		int nlens[64], nnames = 0;
		if (get(c, cur.id, hdr, &hs))
			continue;
		next = g32(hdr + 8);
		for (;;) {
			uint32_t rs;
			nrec++;
			if (did >= MAXID) {
				err(c, "%s/: directory record id 0x%x", cur.path, did);
				break;
			}
			c->reached[did] = 1;
			if (get(c, did, drec, &rs)) {
				err(c, "%s/: directory record 0x%x missing", cur.path, did);
			} else if (rs != 256) {
				err(c, "%s/: directory record 0x%x of %u bytes", cur.path, did, rs);
			} else {
				for (int e = 0; e < 32; e++) {
					uint32_t id = g32(drec + 8 * e), hw = g32(drec + 8 * e + 4);
					uint16_t h = (uint16_t)hw;
					c->r->entries++;
					if (id == 0xFFFFFFFFu && hw == 0xFFFFFFFFu)
						continue;
					if (id == 0 && hw == 0xFFFF0000u)
						continue;
					if (hw >> 16 != 0xFFFF) {
						err(c, "%s/: entry %u.%d [%08x %08x]: hash word's high half", cur.path, did, e, id, hw);
						continue;
					}
					if (id == 0) {
						if (!c->o->raw)
							err(c, "%s/: entry %u.%d of id 0 with a live hash %04x (D3)", cur.path, did, e, h);
						continue;
					}
					if (h == 0) {
						if (!c->o->raw)
							err(c, "%s/: entry %u.%d of id 0x%x with its hash cleared (D3)", cur.path, did, e, id);
						continue;
					}
					if (id == 0xFFFFFFFFu || h == 0xFFFF) {
						if (!torn_left(c))
							err(c, "%s/: entry %u.%d [%08x %08x] half free", cur.path, did, e, id, hw);
						continue;
					}
					uint8_t eh[4096];
					uint32_t ehs;
					if (id >= MAXID || get(c, id, eh, &ehs)) {
						if (!c->o->raw)
							if (!torn_left(c))
								err(c, "%s/: entry of id 0x%x leads to no record", cur.path, id);
						continue;
					}
					if (ehs < 28 || g32(eh) != id || g32(eh + 4) != 0xFFFFFFFFu || 28u + 2u * g16(eh + 26) != ehs) {
						err(c, "%s/: entry of id 0x%x leads to a record that is not a header (F6)", cur.path, id);
						continue;
					}
					uint16_t nl = g16(eh + 26), nm[SIEFFS_NAME_MAX + 1];
					if (nl > SIEFFS_NAME_MAX || nl == 0) {
						err(c, "%s/: header 0x%x with a name of %u units", cur.path, id, nl);
						continue;
					}
					for (int i = 0; i < nl; i++)
						nm[i] = g16(eh + 28 + 2 * i);
					if (g32(eh + 12) != cur.id || ffs_hash(nm, nl) != h) {
						c->r->stale_entries++;
						continue;
					}
					if (id & 1)
						err(c, "%s/: header id 0x%x is odd (F10)", cur.path, id);
					if (c->via[id]) {
						err(c, "%s/: header 0x%x has two live entries", cur.path, id);
						continue;
					}
					c->via[id] = 1;
					c->reached[id] = 1;
					live++;
					for (int i = 0; i < nnames; i++)
						if (ffs_same_name(names[i], nlens[i], nm, nl))
							err(c, "%s/: two entries of the same name (by fold)", cur.path);
					if (nnames < 64) {
						memcpy(names[nnames], nm, nl * 2);
						nlens[nnames++] = nl;
					}
					char name8[SIEFFS_NAME_MAX * 4 + 1], path[VIEW_PATH];
					int z = 0;
					while (z < nl && nm[z])
						z++;
					utf16_to_utf8(nm, z, name8, sizeof(name8));
					snprintf(path, sizeof(path), "%s/%s", cur.path, name8);
					if (g16(eh + 24) & SIEFFS_ATTR_DIR) {
						if (view) {
							vnode_t *n = view_add(view, path, 1, NULL, 0);
							n->attr = g16(eh + 24);
							n->time = g32(eh + 20);
						}
						if (qt == qcap) {
							qcap *= 2;
							q = realloc(q, sizeof(qent_t) * (size_t)qcap);
						}
						q[qt].id = id;
						snprintf(q[qt].path, sizeof(q[qt].path), "%s", path);
						qt++;
					} else {
						walk_file(c, id, eh, path, view);
					}
				}
			}
			if (next == 0xFFFFFFFFu)
				break;
			if (next >= MAXID || (next & 1) || get(c, next, part, &rs) || rs != 12) {
				err(c, "%s/: directory part 0x%x missing or not a part", cur.path, next);
				break;
			}
			if (c->reached[next]) {
				err(c, "%s/: directory chain loops at 0x%x", cur.path, next);
				break;
			}
			c->reached[next] = 1;
			if (g32(part) != next || g32(part + 4) != prev)
				err(c, "%s/: part 0x%x is [%x %x], prev should be 0x%x", cur.path, next, g32(part), g32(part + 4), prev);
			prev = next;
			did = next + 1;
			next = g32(part + 8);
		}
		if (nrec > c->r->dir_records_max || (nrec == c->r->dir_records_max && live > c->r->dir_live_max)) {
			c->r->dir_records_max = nrec;
			c->r->dir_live_max = live;
		}
	}
	free(q);
}

int fsck_image(const uint8_t *img, const fsck_opts_t *o, fsck_report_t *rep, view_t *view) {
	ctx_t c;
	int c0 = 0;
	memset(rep, 0, sizeof(*rep));
	memset(&c, 0, sizeof(c));
	c.img = img;
	c.o = o;
	c.r = rep;
	c.elka = o->layout == SIEFFS_LAYOUT_ELKA;
	c.bs = o->block_size;
	c.recs = calloc(MAXID, sizeof(rec_t));
	c.reached = calloc(MAXID, 1);
	c.via = calloc(MAXID, 1);
	rep->erase_min = 0xFFFFFFFFu;
	if (view)
		view_clear(view);
	for (uint32_t bi = 0; bi < o->nblocks; bi++) {
		const uint8_t *h = img + (size_t)bi * c.bs + (c.elka ? c.bs - 32 : 0);
		uint8_t want[8] = {0};
		uint32_t st = g32(h + 12);
		for (int i = 0; i < 8 && o->name[i]; i++)
			want[i] = (uint8_t)o->name[i];
		if (memcmp(h, want, 8)) {
			if (!o->raw)
				err(&c, "block %u: header does not name the volume", bi);
			continue;
		}
		if (g16(h + 10) != 0)
			err(&c, "block %u: header bytes 10-11 are %04x, not 0 (F1)", bi, g16(h + 10));
		if (c.elka && !all_ff(h + 16, 16))
			err(&c, "block %u: header's last 16 bytes not erased (F1)", bi);
		if (g16(h + 8) < rep->erase_min)
			rep->erase_min = g16(h + 8);
		if (g16(h + 8) > rep->erase_max)
			rep->erase_max = g16(h + 8);
		if (st == 0xFFFFFFC0u) {
			c0++;
		} else if (st != 0xFFFFFFF0u) {
			if (!o->raw)
				err(&c, "block %u: header state %08x", bi, st);
			if ((round_state(st) & 0xAAAAAAAAu) != 0xAAAAAAA0u && (round_state(st) & 0xAAAAAAAAu) != 0xAAAAAA80u)
				continue;
		}
		scan_block(&c, bi);
	}
	if (c0 > 1)
		err(&c, "%d blocks being reclaimed", c0);
	{
		uint8_t r0[4096];
		uint32_t s;
		static const uint32_t ids[] = {0, 1, 3, 4, 10, 11};
		for (unsigned i = 0; i < 6; i++)
			if (!c.recs[ids[i]].valid)
				err(&c, "record %u missing (M1)", ids[i]);
		c.chunk = o->chunk_size;
		if (!get(&c, 0, r0, &s)) {
			uint32_t piece = g32(r0 + 4);
			if (s != 20 || g32(r0) != 0x400 || g32(r0 + 8) != 0x001A0100u || g32(r0 + 12) != 0x00A0000Cu)
				err(&c, "record 0 is not F11's (size %u)", s);
			else if (g32(r0 + 16) != (piece == 4096 ? 0x80003615u : 0x0D360080u))
				err(&c, "record 0's last word %08x for pieces of %u (F11)", g32(r0 + 16), piece);
			if (o->chunk_size && piece != o->chunk_size)
				err(&c, "record 0 says pieces of %u, the volume was made with %u", piece, o->chunk_size);
			c.chunk = piece;
		}
		if (c.chunk < 256 || c.chunk > 4096 || (c.chunk & (c.chunk - 1)))
			c.chunk = 2048;
		if (!get(&c, 1, r0, &s) && s != 160)
			err(&c, "record 1 of %u bytes (J1: 160)", s);
		if (!get(&c, 3, r0, &s) && s != 8)
			err(&c, "record 3 of %u bytes (M1: 8)", s);
		if (!get(&c, 4, r0, &s) && s != 100)
			err(&c, "record 4 of %u bytes (J1: 100)", s);
	}
	for (int i = 0; i <= 4; i++)
		c.reached[i] = 1;
	walk_tree(&c, view);
	for (uint32_t id = 0; id < MAXID; id++)
		if (c.recs[id].valid && !c.reached[id]) {
			rep->orphans++;
			if (!o->raw && !o->orphans_ok)
				if (!torn_left(&c))
					err(&c, "record 0x%x (%u bytes) is not reachable from the root", id, c.recs[id].size);
		}
	if (view)
		view_sort(view);
	free(c.recs);
	free(c.reached);
	free(c.via);
	return rep->errors;
}

void fsck_print(const fsck_report_t *rep, FILE *out) {
	for (int i = 0; i < rep->errors && i < 8; i++)
		fprintf(out, "    fsck: %s\n", rep->msg[i]);
	if (rep->errors > 8)
		fprintf(out, "    fsck: ... %d errors\n", rep->errors);
}

int fsck_find_record(const uint8_t *img, const fsck_opts_t *o, uint32_t id, fsck_record_t *out) {
	ctx_t c;
	fsck_report_t rep;
	fsck_opts_t ro = *o;
	ro.raw = 1;
	memset(&rep, 0, sizeof(rep));
	memset(&c, 0, sizeof(c));
	c.img = img;
	c.o = &ro;
	c.r = &rep;
	c.elka = o->layout == SIEFFS_LAYOUT_ELKA;
	c.bs = o->block_size;
	c.recs = calloc(MAXID, sizeof(rec_t));
	for (uint32_t bi = 0; bi < o->nblocks; bi++)
		scan_block(&c, bi);
	int r = -1;
	if (id < MAXID && c.recs[id].valid) {
		out->id = id;
		out->size = c.recs[id].size;
		out->block = c.recs[id].block;
		out->fit = c.recs[id].fit;
		read_record(&c, &c.recs[id], out->data);
		r = 0;
	}
	free(c.recs);
	return r;
}
