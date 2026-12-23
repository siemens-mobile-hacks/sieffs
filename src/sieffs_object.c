/* SPDX-License-Identifier: MIT */
/*
 * Files and directories: headers, chains of parts, directory entries, and the API on them
 * (doc/stock-ffs.md, F6 to F10, D1, D2).
 */
#include <string.h>
#include "sieffs_internal.h"

static uint32_t get32(const uint8_t *b) {
	return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

static uint16_t get16(const uint8_t *b) {
	return (uint16_t)((uint32_t)b[0] | (uint32_t)b[1] << 8);
}

static void put32(uint8_t *b, uint32_t v) {
	b[0] = (uint8_t)v;
	b[1] = (uint8_t)(v >> 8);
	b[2] = (uint8_t)(v >> 16);
	b[3] = (uint8_t)(v >> 24);
}

static void put16(uint8_t *b, uint16_t v) {
	b[0] = (uint8_t)v;
	b[1] = (uint8_t)(v >> 8);
}

/* ---------------------------------------------------------------- headers */

int obj_hdr_read(const sieffs_volume_t *vol, uint32_t id, sieffs_hdr_t *hdr) {
	if (vol->layout == SIEFFS_LAYOUT_SGOLD)
		return sg_hdr_read(vol, id, hdr);
	rec_loc_t loc;
	uint8_t *b = vol->scratch + SCRATCH_IMAGE;
	int r = st_locate(vol, id, &loc);
	if (r)
		return r;
	if (loc.size < HDR_SIZE || loc.size > HDR_SIZE + 2 * SIEFFS_NAME_MAX)
		return SIEFFS_ERR_INVAL;
	r = st_read_record(vol, &loc, 0, b, loc.size);
	if (r)
		return r;
	hdr->id = get32(b);
	hdr->next = get32(b + 8);
	hdr->parent = get32(b + 12);
	hdr->size = get32(b + 16);
	hdr->time = get32(b + 20);
	hdr->attr = get16(b + 24);
	hdr->name.len = get16(b + 26);
	/* A header is 28 bytes and its name, without a terminator (F6). */
	if (hdr->id != id || get32(b + 4) != ID_NONE || hdr->name.len > SIEFFS_NAME_MAX ||
	    HDR_SIZE + 2u * hdr->name.len != loc.size)
		return SIEFFS_ERR_INVAL;
	b += HDR_SIZE;
	for (uint32_t i = 0; i < hdr->name.len; i++)
		hdr->name.units[i] = get16(b + 2 * i);
	return r;
}

/* Writes the header as a new record; the old one's entry is marked deleted with it (W1). */
int obj_hdr_write(sieffs_volume_t *vol, const sieffs_hdr_t *hdr) {
	if (vol->layout == SIEFFS_LAYOUT_SGOLD)
		return sg_hdr_write(vol, hdr);
	uint8_t *b = vol->scratch;
	put32(b, hdr->id);
	put32(b + 4, ID_NONE);
	put32(b + 8, hdr->next);
	put32(b + 12, hdr->parent);
	put32(b + 16, hdr->size);
	put32(b + 20, hdr->time);
	put16(b + 24, hdr->attr);
	put16(b + 26, hdr->name.len);
	for (uint32_t i = 0; i < hdr->name.len; i++)
		put16(b + HDR_SIZE + 2 * i, hdr->name.units[i]);
	return st_write_record(vol, hdr->id, b, HDR_SIZE + 2u * hdr->name.len);
}

/* Whether an id is a file's that a writing open created and has not written yet. */
static int reserved(const sieffs_volume_t *vol, uint32_t id) {
	for (uint32_t i = 0; i < SIEFFS_WRITERS; i++)
		if (vol->writers[i] && vol->writers[i]->id == (id & ~1u))
			return 1;
	return 0;
}

/* A new pair of ids: even, both free, the first from the last one given out (F10). The index has
 * room for both, or none is given. */
uint32_t obj_new_id(sieffs_volume_t *vol) {
	rec_loc_t loc;
	uint32_t id = vol->last_id + 2, end = vol->cfg.id_limit ? vol->cfg.id_limit : ID_MAX + 1;
	if (vol->nrecords + 2 > vol->nslots / 4 * 3)
		return ID_NONE;
	for (uint32_t tries = 0; tries < (end - FIRST_ID) / 2; tries++, id += 2) {
		if (id < FIRST_ID || id + 1 >= end)
			id = FIRST_ID;
		if (st_index_get(vol, id, &loc) || st_index_get(vol, id + 1, &loc) || reserved(vol, id))
			continue;
		vol->last_id = id;
		return id;
	}
	return ID_NONE;
}

/* ---------------------------------------------------------------- chains */

typedef struct part {
	uint32_t id;
	uint32_t prev;
	uint32_t next;
} part_t;

static int part_read(const sieffs_volume_t *vol, uint32_t id, part_t *p) {
	if (vol->layout == SIEFFS_LAYOUT_SGOLD) {
		p->id = id;
		return sg_part_read(vol, id, &p->prev, &p->next);
	}
	rec_loc_t loc;
	uint8_t b[PART_SIZE];
	int r = st_locate(vol, id, &loc);
	if (r)
		return r;
	if (loc.size != PART_SIZE)
		return SIEFFS_ERR_INVAL;
	r = st_read_record(vol, &loc, 0, b, PART_SIZE);
	if (r)
		return r;
	p->id = get32(b);
	p->prev = get32(b + 4);
	p->next = get32(b + 8);
	/* A valid part-sized entry that contradicts its own id is not evidence
	 * of a torn link. Do not discard a chain based on that payload. */
	if (p->id != id && vol->verify_reads) {
		((sieffs_volume_t *)vol)->read_errors++;
		return SIEFFS_ERR_IO;
	}
	return p->id == id ? SIEFFS_OK : SIEFFS_ERR_INVAL;
}

uint32_t obj_piece_record(const sieffs_volume_t *vol, const sieffs_hdr_t *hdr, uint32_t piece, uint32_t *part) {
	uint32_t next = hdr->next, cur = ID_NONE, data = hdr->id + 1;
	part_t p;
	if (part)
		*part = ID_NONE;
	for (uint32_t k = 1; k <= piece; k++) {
		if (next > ID_MAX || part_read(vol, next, &p))
			return ID_NONE;
		cur = next;
		next = p.next;
	}
	if (piece) {
		if (part)
			*part = cur;
		data = cur + 1;
	}
	rec_loc_t loc;
	return st_locate(vol, data, &loc) == SIEFFS_OK ? data : ID_NONE;
}

/* Patches the next of a header or a part, at the same offset in both (F6, F7), to a part's id. */
static int patch_link(sieffs_volume_t *vol, const rec_loc_t *loc, uint32_t part) {
	if (vol->layout == SIEFFS_LAYOUT_SGOLD) {
		uint8_t link[2];
		put16(link, (uint16_t)part);
		return st_patch_record(vol, loc, 14, link, sizeof(link));
	}
#if HDR_SIZE + 2 * SIEFFS_NAME_MAX > ELKA_INLINE_MAX
	/* At 243 units the ELKA header moves into a single-program
	 * region. Publish its first link by replacing the entire header. */
	if (vol->layout == SIEFFS_LAYOUT_ELKA && loc->size > ELKA_INLINE_MAX) {
		uint8_t *h = vol->scratch;
		if (loc->size > HDR_SIZE + 2 * SIEFFS_NAME_MAX)
			return SIEFFS_ERR_INVAL;
		int r = st_read_record(vol, loc, 0, h, loc->size);
		if (r)
			return r;
		put32(h + 8, part);
		return st_write_record(vol, loc->id, h, loc->size);
	}
#endif
	uint8_t b[4];
	put32(b, part);
	return st_patch_record(vol, loc, 8, b, 4);
}

static int delete_if_present(sieffs_volume_t *vol, uint32_t id) {
	rec_loc_t loc;
	int r = st_locate(vol, id, &loc);
	if (r == SIEFFS_ERR_NOENT)
		return SIEFFS_OK;
	return r ? r : st_delete_record(vol, &loc);
}

/* Deletes every record of a chain: the header, then the data and parts (F7). */
int obj_records_delete(sieffs_volume_t *vol, const sieffs_hdr_t *hdr) {
	uint32_t next = hdr->next;
	part_t p;
	int r = delete_if_present(vol, hdr->id);
	if (!r)
		r = delete_if_present(vol, hdr->id + 1);
	for (uint32_t k = 0; !r && k < 0x10000 && next <= ID_MAX; k++) {
		r = part_read(vol, next, &p);
		if (r)
			return r == SIEFFS_ERR_NOENT || r == SIEFFS_ERR_INVAL ? SIEFFS_OK : r;
		r = delete_if_present(vol, p.id);
		if (!r)
			r = delete_if_present(vol, p.id + 1);
		next = p.next;
	}
	return r;
}

/* ---------------------------------------------------------------- directories */



/* A read-only mount can expose the same entry stock would restore without
 * writing it. The record and slot are established during mount only. */
void dir_project(const sieffs_volume_t *vol, uint32_t data_id, uint8_t *data) {
	if (data_id == vol->replay.data && vol->replay.child) {
		uint8_t *e = data + vol->replay.slot * ENTRY_SIZE;
		put32(e, vol->replay.child);
		put32(e + 4, 0xFFFF0000u | vol->replay.hash);
	}
}

int dir_load(dir_it_t *it, uint32_t data_id) {
	rec_loc_t loc;
	int r = st_locate(it->vol, data_id, &loc);
	if (r)
		return r;
	if (loc.size != DIR_RECORD)
		return SIEFFS_ERR_INVAL;
	r = st_read_record(it->vol, &loc, 0, it->rec, DIR_RECORD);
	if (!r) {
		dir_project(it->vol, data_id, it->rec);
		it->data_id = data_id;
	}
	return r;
}

static int dir_first(const sieffs_volume_t *vol, uint32_t parent, uint32_t next, dir_it_t *it) {
	it->vol = vol;
	it->part = parent;
	it->next_part = next;
	it->entry = 0;
	it->records = 1;
	it->err = 0;
	return dir_load(it, parent + 1);
}

int dir_start(const sieffs_volume_t *vol, const sieffs_hdr_t *dir, dir_it_t *it) {
	return dir_first(vol, dir->id, dir->next, it);
}

static int dir_advance(dir_it_t *it) {
	part_t p;
	if (it->next_part == ID_NONE)
		return 0;
	if (it->next_part > ID_MAX || ++it->records > 0x10000 || part_read(it->vol, it->next_part, &p) ||
	    dir_load(it, p.id + 1)) {
		it->err = 1;
		return 0;
	}
	it->part = p.id;
	it->next_part = p.next;
	it->entry = 0;
	return 1;
}

/* The next entry's place, or 0 at the end: free and deleted entries included. A chain that ends
 * in a record that does not read, or loops, ends with it->err set. */
int dir_next(dir_it_t *it, uint32_t *data_id, uint32_t *slot) {
	if (it->entry >= DIR_ENTRIES && !dir_advance(it))
		return 0;
	*data_id = it->data_id;
	*slot = it->entry++;
	return 1;
}

/* A directory entry: the header's id, and the name's hash with 0xFFFF above it (F8). */
int entry_taken(const dir_it_t *it, uint32_t slot) {
	uint32_t id = get32(it->rec + slot * ENTRY_SIZE);
	return id <= ID_MAX && id >= FIRST_ID;
}

/* An entry whose write a cut of power tore: its id neither erased, cleared nor an object's. */
static int entry_torn(const dir_it_t *it, uint32_t slot) {
	uint32_t id = get32(it->rec + slot * ENTRY_SIZE);
	return id != F_FREE && id != 0 && !entry_taken(it, slot);
}

/* Writes or clears an entry where it is: 8 bytes that may only clear bits. */
int entry_write(sieffs_volume_t *vol, uint32_t data_id, uint32_t slot, uint32_t id, const sieffs_name_t *name) {
	if (vol->layout == SIEFFS_LAYOUT_SGOLD)
		return sg_entry(vol, data_id, slot, id, name);
	rec_loc_t loc;
	uint8_t e[ENTRY_SIZE];
	/* Even a failed patch may have changed an entry. */
	vol->name_next = 0;
	int r = st_locate(vol, data_id, &loc);
	if (r)
		return r;
	if (!name && !id) {
		/* Cleared as the firmware clears it (FFS_ClearDirectoryEntry): the hash's low half, then
		 * the id, leaving FFFF0000. A cut between the two leaves the hash at 0, a slot the
		 * firmware frees; the other way round, an id 0 under a live hash, it does not, and can
		 * then write a new entry over slot 0 of the record. */
		static const uint8_t zero[4] = {0};
		r = st_patch_record(vol, &loc, slot * ENTRY_SIZE + 4, zero, 2);
		return r ? r : st_patch_record(vol, &loc, slot * ENTRY_SIZE, zero, 4);
	}
	put32(e, id);
	put32(e + 4, name ? 0xFFFF0000u | nm_hash(name->units, name->len) : 0);
	return st_patch_record(vol, &loc, slot * ENTRY_SIZE, e, ENTRY_SIZE);
}

static int has_entry(const sieffs_volume_t *vol, const sieffs_hdr_t *dir, uint32_t child, uint32_t word);

/*
 * Whether an entry, of hash word WORD in the directory DIR_ID, that leads to the header HDR is one
 * a rename a cut of power stopped left behind (D1): the header names another directory, or a name
 * of another hash, and the entry the header asks for is there. The file is listed and found by
 * that one. Without it, the file stays where its old entry is, under its new name, until a mount
 * mends its entries (check_entries()).
 */
int entry_stale(const sieffs_volume_t *vol, uint32_t dir_id, uint32_t word, const sieffs_hdr_t *hdr) {
	sieffs_hdr_t owner;
	uint32_t want = 0xFFFF0000u | nm_hash(hdr->name.units, hdr->name.len);
	if (hdr->parent == dir_id && word == want)
		return 0;
	if (obj_hdr_read(vol, hdr->parent, &owner) || !is_dir(&owner))
		return 0;
	return has_entry(vol, &owner, hdr->id, want) == 1;
}

/*
 * One walk of a directory's entries for the entry of NAME: by the hash the entry was given, as the
 * firmware looks a name up (D2), or with hash -1 by the header's name alone (see dir_find). On
 * the way SPOT, when given, notes where a new entry could go. NAME NULL looks for nothing: the
 * walk ends at the first free entry. 1 when found, 0 when not, or an error.
 */
static int dir_walk(const sieffs_volume_t *vol, uint32_t parent, uint32_t next, const sieffs_name_t *name, int hash,
                    uint32_t *data_id, uint32_t *slot, sieffs_hdr_t *child, dir_spot_t *spot) {
	dir_it_t it;
	int r, unread = 0;
	if (spot) {
		spot->free_data = spot->reuse_data = ID_NONE;
		spot->last = parent;
		spot->whole = 0;
	}
	r = dir_first(vol, parent, next, &it);
	if (r)
		return r == SIEFFS_ERR_NOENT ? 0 : r;
	/* Scan each record once. A reusable record needs both a cleared
	 * id and a zero hash, which may occur in different slots (D3). */
	do {
		int cleared = 0, zero_hash = 0;
		if (spot)
			spot->last = it.part;
		for (uint32_t k = 0; k < DIR_ENTRIES; k++) {
			const uint8_t *e = it.rec + k * ENTRY_SIZE;
			uint32_t word = get32(e + 4);
			int match = hash < 0 || word == (0xFFFF0000u | (uint32_t)hash);
			if (!spot && !match)
				continue;
			uint32_t id = get32(e);
			if (spot) {
				cleared |= id == 0;
				zero_hash |= (uint16_t)word == 0;
				if (spot->free_data == ID_NONE && id == F_FREE) {
					spot->free_data = it.data_id;
					spot->free_slot = k;
					if (!name)
						return 0;
				}
			}
			if (!match || !name || id < FIRST_ID || id > ID_MAX || word == 0xFFFF0000u)
				continue;
			r = obj_hdr_read(vol, id, child);
			unread |= r == SIEFFS_ERR_IO;
			if (r || !nm_equal(child->name.units, child->name.len, name->units, name->len) ||
			    entry_stale(vol, parent, word, child))
				continue;
			*data_id = it.data_id;
			*slot = k;
			return 1;
		}
		if (spot && spot->reuse_data == ID_NONE && cleared && zero_hash)
			spot->reuse_data = it.data_id;
	} while (dir_advance(&it));
	if (spot)
		spot->whole = !it.err;
	/* A name not found where something could not be read may be there. */
	return it.err || unread ? SIEFFS_ERR_IO : 0;
}

/*
 * An entry of a directory by name. The hash comes first, as the firmware looks a name up (D2).
 * A cut of power in a rename, between its new header and its new entry (D1), leaves the file
 * under its new name with its old entry only, whose hash is the old name's: the entry is then
 * found by the header's name alone, or the file would be listed and could not be opened. SPOT,
 * when given, is where a new entry of the name could go when it is not found.
 */
static int dir_find(sieffs_volume_t *vol, uint32_t parent, uint32_t next, const sieffs_name_t *name, uint32_t *data_id,
                    uint32_t *slot, sieffs_hdr_t *child, dir_spot_t *spot) {
	if (vol->layout == SIEFFS_LAYOUT_SGOLD)
		return sg_find(vol, parent, next, name, data_id, slot, child, spot);
	uint16_t hash = nm_hash(name->units, name->len);
	/* Record ids survive GC. Entry changes, id removal, format and mount
	 * discard the hints. Never shortcut recovery's search for stale entries. */
	if (!vol->by_name) {
		for (uint32_t i = 0; i < 4 && i < vol->name_next; i++) {
			const struct sieffs_name_hint *h = &vol->names[i];
			if (h->parent != parent || h->hash != hash)
				continue;
			int r = obj_hdr_read(vol, h->child, child);
			if (r == SIEFFS_ERR_IO)
				return r;
			if (r || child->parent != parent ||
			    !nm_equal(child->name.units, child->name.len, name->units, name->len))
				continue;
			*data_id = h->data;
			*slot = h->slot;
			return 1;
		}
	}
	int r = dir_walk(vol, parent, next, name, hash, data_id, slot, child, spot);
	if (r == 1 && child->parent == parent && !vol->by_name) {
		struct sieffs_name_hint *h = &vol->names[vol->name_next++ % 4];
		*h = (struct sieffs_name_hint){parent, hash, child->id, *data_id, *slot};
	}
	if (r)
		return r;
	return vol->by_name ? dir_walk(vol, parent, next, name, -1, data_id, slot, child, NULL) : 0;
}

/* Whether a directory holds nothing but free and deleted entries: 1 or 0, or an error when an entry
 * or a record of entries did not read, which may be a file's. */
int dir_empty(const sieffs_volume_t *vol, const sieffs_hdr_t *dir) {
	if (vol->layout == SIEFFS_LAYOUT_SGOLD)
		return sg_find(vol, dir->id, dir->next, NULL, NULL, NULL, NULL, NULL);
	dir_it_t it;
	uint32_t d, s, errors = vol->read_errors;
	int r = dir_start(vol, dir, &it);
	if (r)
		return r == SIEFFS_ERR_IO ? r : 0;
	while (dir_next(&it, &d, &s)) {
		sieffs_hdr_t hdr;
		if (!entry_taken(&it, s) || get32(it.rec + s * ENTRY_SIZE + 4) == 0xFFFF0000u)
			continue;
		r = obj_hdr_read(vol, get32(it.rec + s * ENTRY_SIZE), &hdr);
		if (!r)
			return 0;
		if (r == SIEFFS_ERR_IO)
			return r;
	}
	return vol->read_errors != errors ? SIEFFS_ERR_IO : 1;
}

/* Adds a record of entries to a directory's chain for its first new entry (F8), hung from LAST,
 * the chain's last record. */
static int dir_grow(sieffs_volume_t *vol, sieffs_hdr_t *dir, uint32_t last, uint32_t child, const sieffs_name_t *name) {
	uint32_t part = obj_new_id(vol);
	vol->name_next = 0;
	uint8_t *b = vol->scratch;
	rec_loc_t loc;
	part_t p;
	int r;
	if (part == ID_NONE)
		return SIEFFS_ERR_NOSPC;
	for (uint32_t i = 0; i < DIR_RECORD; i++)
		b[i] = 0xFF;
	if (name) {
		put32(b, child);
		put32(b + 4, 0xFFFF0000u | nm_hash(name->units, name->len));
	}
	r = st_write_record(vol, part + 1, b, DIR_RECORD);
	if (!r) {
		p.id = part;
		p.prev = last;
		p.next = ID_NONE;
		put32(b, p.id);
		put32(b + 4, p.prev);
		put32(b + 8, p.next);
		r = st_write_record(vol, part, b, PART_SIZE);
	}
	if (r)
		return r;
	/* The chain's last record points at the new part. */
	if (last == dir->id) {
		dir->next = part;
		return obj_hdr_write(vol, dir);
	}
	r = st_locate(vol, last, &loc);
	if (r)
		return r;
	return patch_link(vol, &loc, part);
}

/*
 * Frees a record's cleared entries for new ones, as the firmware's search for a free entry does
 * when none is left (D3): the record of entries is written anew with every entry whose hash is 0
 * made erased, and the lowest of them is the free one.
 */
static int dir_reuse(sieffs_volume_t *vol, uint32_t data_id, uint32_t *slot) {
	uint32_t lowest = DIR_ENTRIES;
	uint8_t *b = vol->scratch;
	rec_loc_t loc;
	int r = st_locate(vol, data_id, &loc);
	if (!r && loc.size != DIR_RECORD)
		r = SIEFFS_ERR_INVAL;
	if (!r)
		r = st_read_record(vol, &loc, 0, b, DIR_RECORD);
	if (r)
		return r;
	for (uint32_t k = DIR_ENTRIES; k-- > 0;) {
		if (get16(b + k * ENTRY_SIZE + 4))
			continue;
		for (uint32_t i = 0; i < ENTRY_SIZE; i++)
			b[k * ENTRY_SIZE + i] = 0xFF;
		lowest = k;
	}
	if (lowest == DIR_ENTRIES)
		return SIEFFS_ERR_IO;
	*slot = lowest;
	return st_write_record(vol, data_id, b, DIR_RECORD);
}

/* The records dir_reserve() writes, for st_reserve(). DATA is the record the entry then goes to. */
int dir_reserve_need(sieffs_volume_t *vol, uint32_t parent, const dir_spot_t *spot, rec_need_t *need,
                     uint32_t *n, uint32_t *data) {
	rec_loc_t loc;
	int r;
	*data = spot->free_data;
	if (*data != ID_NONE)
		return SIEFFS_OK;
	*data = spot->reuse_data;
	if (*data != ID_NONE) {
		need[(*n)++] = (rec_need_t){*data, DIR_RECORD};
		return SIEFFS_OK;
	}
	*data = NEED_NEW_DATA;
	need[(*n)++] = (rec_need_t){NEED_NEW_DATA, DIR_RECORD};
	need[(*n)++] = (rec_need_t){NEED_NEW_PART, PART_SIZE};
	if (spot->last != parent)
		return SIEFFS_OK;   /* the last part is patched where it is */
	if ((r = st_locate(vol, parent, &loc)))
		return r;
	need[(*n)++] = (rec_need_t){parent, loc.size};
	return SIEFFS_OK;
}

/* Prepare the destination before the journal owns a cross-directory
 * move. Replay must be able to publish the header in an existing record. */
int dir_reserve(sieffs_volume_t *vol, uint32_t parent, dir_spot_t *spot) {
	if (spot->free_data != ID_NONE)
		return 0;
	if (spot->reuse_data != ID_NONE) {
		spot->free_data = spot->reuse_data;
		return dir_reuse(vol, spot->reuse_data, &spot->free_slot);
	}
	if (!spot->whole)
		return SIEFFS_ERR_IO;
	sieffs_hdr_t dir;
	int r = obj_hdr_read(vol, parent, &dir);
	if (!r)
		r = dir_grow(vol, &dir, spot->last, ID_NONE, NULL);
	if (!r)
		r = dir_walk(vol, parent, dir.next, NULL, -1, NULL, NULL, NULL, spot);
	return r ? r : spot->free_data == ID_NONE ? SIEFFS_ERR_IO : 0;
}

/* Replace the complete directory record. An in-place hash clear followed
 * by the id clear leaves a listed but unreadable file on EL71 and S75. */
int dir_replace(sieffs_volume_t *vol, uint32_t data_id, uint32_t slot, uint32_t before,
                uint32_t child, const sieffs_name_t *name) {
	rec_loc_t loc;
	uint8_t *data = vol->scratch;
	if (slot >= DIR_ENTRIES || st_locate(vol, data_id, &loc) || loc.size != DIR_RECORD ||
	    st_read_record(vol, &loc, 0, data, DIR_RECORD))
		return SIEFFS_ERR_IO;
	uint8_t *entry = data + slot * ENTRY_SIZE;
	if (get32(entry) != before)
		return SIEFFS_ERR_IO;
	put32(entry, child);
	put32(entry + 4, 0xFFFF0000u | (name ? nm_hash(name->units, name->len) : 0));
	vol->name_next = 0;
	return st_write_record(vol, data_id, data, DIR_RECORD);
}

/* Lists a child in a directory where a walk of it found room (dir_walk()): its first free entry,
 * a cleared one freed, or a new record of entries. */
int dir_add_at(sieffs_volume_t *vol, uint32_t parent, const dir_spot_t *spot, uint32_t child, const sieffs_name_t *name) {
	uint32_t slot;
	int r;
	if (spot->free_data != ID_NONE)
		return entry_write(vol, spot->free_data, spot->free_slot, child, name);
	if (spot->reuse_data != ID_NONE) {
		r = dir_reuse(vol, spot->reuse_data, &slot);
		return r ? r : entry_write(vol, spot->reuse_data, slot, child, name);
	}
	/* A chain that does not read to its end: where it ends is not known. */
	if (!spot->whole)
		return SIEFFS_ERR_IO;
	if (vol->layout == SIEFFS_LAYOUT_SGOLD)
		return sg_extend(vol, parent, spot->last, child);
	/* Only growing the chain can require a new parent header. */
	sieffs_hdr_t dir;
	r = obj_hdr_read(vol, parent, &dir);
	return r ? r : dir_grow(vol, &dir, spot->last, child, name);
}

int dir_add(sieffs_volume_t *vol, sieffs_hdr_t *dir, uint32_t child, const sieffs_name_t *name) {
	dir_spot_t spot;
	uint32_t d, s;
	int r = vol->layout == SIEFFS_LAYOUT_SGOLD ?
	        sg_find(vol, dir->id, dir->next, NULL, NULL, NULL, NULL, &spot) :
	        dir_walk(vol, dir->id, dir->next, NULL, -1, &d, &s, NULL, &spot);
	if (r < 0)
		return r;
	return dir_add_at(vol, dir->id, &spot, child, name);
}

/* ---------------------------------------------------------------- paths */

int nm_from_utf8_n(const char *utf8, uint32_t len, sieffs_name_t *name);

int is_dir(const sieffs_hdr_t *hdr) {
	return (hdr->attr & ATTR_DIR) != 0;
}

/* Where a path leads: the directory of its last name, and that name. Every name before it must
 * be a directory that is there (D2). */
int resolve(sieffs_volume_t *vol, const char *path, path_t *p) {
	sieffs_hdr_t hdr;
	const char *s = path;
	int r;
	if (!path)
		return SIEFFS_ERR_INVAL;
	for (uint32_t n = 0; path[n]; n++)
		if (n + 1 >= SIEFFS_PATH_MAX)
			return SIEFFS_ERR_NAMETOOLONG;
	while (*s == '/')
		s++;
	r = obj_hdr_read(vol, root_id(vol), &hdr);
	if (r)
		return r;
	if (!is_dir(&hdr))
		return SIEFFS_ERR_NOTDIR;
	if (!*s)
		return SIEFFS_ERR_ISDIR;
	for (uint32_t depth = 0; ; depth++) {
		const char *e = s;
		uint32_t d, sl;
		while (*e && *e != '/')
			e++;
		r = nm_from_utf8_n(s, (uint32_t)(e - s), &p->name);
		if (r)
			return r;
		if (!obj_readable_name(&p->name))
			return SIEFFS_ERR_INVAL;
		while (*e == '/')
			e++;
		if (!*e) {
			p->dir = hdr.id;
			p->next = hdr.next;
			return SIEFFS_OK;
		}
		if (depth >= PATH_DEPTH)
			return SIEFFS_ERR_INVAL;
		r = dir_find(vol, hdr.id, hdr.next, &p->name, &d, &sl, &hdr, NULL);
		if (r <= 0)
			return r ? r : SIEFFS_ERR_NOENT;
		if (!is_dir(&hdr))
			return SIEFFS_ERR_NOTDIR;
		s = e;
	}
}

/* The header of the path's target, through its directory, and where its entry is. SPOT, when
 * given, is where a new entry of the name could go when it is not found (dir_find()). */
int lookup(sieffs_volume_t *vol, const path_t *p, sieffs_hdr_t *hdr, uint32_t *data_id, uint32_t *slot, dir_spot_t *spot) {
	/* resolve() validated the parent. The walk only needs its id and first link. */
	uint32_t d, s;
	int r = dir_find(vol, p->dir, p->next, &p->name, &d, &s, hdr, spot);
	if (r <= 0)
		return r ? r : SIEFFS_ERR_NOENT;
	if (data_id)
		*data_id = d;
	if (slot)
		*slot = s;
	return SIEFFS_OK;
}

/* A file a writing open created in the directory under the name, not written yet. */
int pending_name(const sieffs_volume_t *vol, uint32_t dir, const sieffs_name_t *name) {
	for (uint32_t i = 0; i < SIEFFS_WRITERS; i++) {
		const sieffs_file_t *f = vol->writers[i];
		if (f && f->unlisted && f->parent == dir &&
		    (vol->layout == SIEFFS_LAYOUT_SGOLD ? sg_equal(f->name, f->name_len, name) :
		     nm_equal(f->name, f->name_len, name->units, name->len)))
			return 1;
	}
	return 0;
}

/* A new file or directory: its records, then its entry (D1 has the firmware's order for a
 * rename; the firmware writes a file's data before its header, and its header before its entry).
 * One walk of the directory finds whether the name is taken and where its entry goes. */
int create(sieffs_volume_t *vol, const path_t *p, uint16_t attr, sieffs_hdr_t *hdr) {
	dir_spot_t spot;
	uint32_t d, s;
	int r = dir_find(vol, p->dir, p->next, &p->name, &d, &s, hdr, &spot);
	if (r < 0)
		return r;
	if (r || pending_name(vol, p->dir, &p->name))
		return SIEFFS_ERR_EXIST;
	if (!obj_valid_name(&p->name))
		return SIEFFS_ERR_INVAL;
	if (vol->layout == SIEFFS_LAYOUT_SGOLD && sg_encode(&p->name, NULL) < 0)
		return SIEFFS_ERR_NAMETOOLONG;
	hdr->id = obj_new_id(vol);
	if (hdr->id == ID_NONE)
		return SIEFFS_ERR_NOSPC;
	hdr->next = ID_NONE;
	hdr->parent = p->dir;
	hdr->size = 0;
	hdr->time = vol->time;
	hdr->attr = attr;
	hdr->name = p->name;
	if (attr & ATTR_DIR) {
		/* A directory always has a record of entries, all free. */
		for (uint32_t i = 0; i < DIR_RECORD; i++)
			vol->scratch[i] = 0xFF;
		r = st_write_record(vol, hdr->id + 1, vol->scratch, vol->layout == SIEFFS_LAYOUT_SGOLD ? 128u : DIR_RECORD);
		if (r)
			return r;
	}
	r = obj_hdr_write(vol, hdr);
	if (r)
		return r;
	r = dir_add_at(vol, p->dir, &spot, hdr->id, &p->name);
	if (r) {
		/* Nothing leads to the records: they are lost until a reclaim takes them. */
		obj_records_delete(vol, hdr);
		return r;
	}
	return SIEFFS_OK;
}

/* Removes a file or an empty directory whose entry is at data_id and slot (lookup()): its entry
 * first, so that nothing leads to its records, then the records. The new record of entries takes
 * the room every other write leaves for it (delete_need()). A reclaim or the firmware can have
 * used that up: the entry is then cleared where it is, as the firmware does. */
int remove_object(sieffs_volume_t *vol, uint32_t data_id, uint32_t slot, const sieffs_hdr_t *hdr) {
	vol->deleting = 1;
	int r = vol->layout == SIEFFS_LAYOUT_SGOLD ? entry_write(vol, data_id, slot, 0, NULL)
	                                             : dir_replace(vol, data_id, slot, hdr->id, 0, NULL);
	vol->deleting = 0;
	if (r == SIEFFS_ERR_NOSPC)
		r = vol->layout == SIEFFS_LAYOUT_SGOLD ? sg_clear_entry(vol, data_id, slot)
		                                       : remove_entry(vol, data_id, slot);
	if (r)
		return r;
	return obj_records_delete(vol, hdr);
}

/* Clears the entry at a place of a directory. */
int remove_entry(sieffs_volume_t *vol, uint32_t data_id, uint32_t slot) {
	return entry_write(vol, data_id, slot, 0, NULL);
}

/* ---------------------------------------------------------------- files */

/* The length of a file's piece: the last may be shorter. */
static uint32_t piece_len(const sieffs_volume_t *vol, uint32_t size, uint32_t piece) {
	uint32_t n = size - piece * vol->chunk_size;
	return n < vol->chunk_size ? n : vol->chunk_size;
}

static int check_file(sieffs_file_t *file, int writing) {
	if (!file || file->open != 1 || !handle_live(file->vol, file->gen))
		return SIEFFS_ERR_INVAL;
	if (!file->writing &&
	    (!file->seen_ok || file->seen != file->vol->changes || (file->incarnation & 0xFFFF0000u) != file->vol->reader_epoch) &&
	    file->incarnation != st_reader_tag(file->vol, file->id, 0))
		return SIEFFS_ERR_NOENT;
	if (writing && !file->writing)
		return SIEFFS_ERR_INVAL;
	return SIEFFS_OK;
}

static int file_hdr(sieffs_file_t *file, sieffs_hdr_t *hdr, int writing) {
	int r = check_file(file, writing);
	if (r)
		return r;
	if (writing) {
		r = st_writable(file->vol);
		if (r)
			return r;
	}
	if (file->unlisted) {
		/* Not on the flash yet: an empty file, as its header will be until it is written. */
		hdr->id = file->id;
		hdr->next = ID_NONE;
		hdr->parent = file->parent;
		hdr->size = 0;
		hdr->time = file->vol->time;
		hdr->attr = file->attributes;
		hdr->name.len = file->name_len;
		for (uint32_t i = 0; i < file->name_len; i++)
			hdr->name.units[i] = file->name[i];
		return SIEFFS_OK;
	}
	r = obj_hdr_read(file->vol, file->id, hdr);
	if (r)
		return r;
	return is_dir(hdr) ? SIEFFS_ERR_ISDIR : SIEFFS_OK;
}

/* The part of a file's last piece of SIZE, P_(pieces-1), found from the header's next: none for a
 * file of a piece or none. */
static int last_part(sieffs_volume_t *vol, uint32_t next, uint32_t size, part_t *last) {
	uint32_t pieces = (size + vol->chunk_size - 1) >> vol->chunk_shift, part = next;
	last->id = last->prev = last->next = ID_NONE;
	if (pieces < 2)
		return SIEFFS_OK;
	for (uint32_t k = 1; k < pieces - 1 && part <= ID_MAX; k++) {
		if (part_read(vol, part, last))
			return SIEFFS_ERR_IO;
		part = last->next;
	}
	if (part > ID_MAX || part_read(vol, part, last))
		return SIEFFS_ERR_IO;
	return SIEFFS_OK;
}

/* Deletes the parts from DROP on and their data. What a failure leaves nothing leads to any more:
 * it is the next mount's to delete. */
static int drop_parts(sieffs_volume_t *vol, uint32_t drop) {
	part_t p;
	int r = SIEFFS_OK;
	for (uint32_t k = 0; k < 0x10000 && drop <= ID_MAX && !r; k++) {
		int pr = part_read(vol, drop, &p);
		/* A part that is not there ends the chain; one that does not read hides the rest. */
		if (pr)
			return pr == SIEFFS_ERR_IO ? pr : SIEFFS_OK;
		r = delete_if_present(vol, p.id + 1);
		if (!r)
			r = delete_if_present(vol, p.id);
		drop = p.next;
	}
	return r;
}

/*
 * Ends a file's chain at SIZE, its header written with that size and the chain as it will be: the
 * last kept part, LAST (last_part()), ends the chain; the parts after it and their data go, from
 * OLD_NEXT, the header's next before; the last piece's record is cut to where the file ends.
 */
static int chain_end(sieffs_volume_t *vol, uint32_t hdr_id, uint32_t old_next, uint32_t size, const part_t *last) {
	uint32_t pieces = (size + vol->chunk_size - 1) >> vol->chunk_shift, drop = old_next, last_data = hdr_id + 1;
	rec_loc_t loc;
	int r = SIEFFS_OK;
	if (pieces >= 2) {
		drop = last->next;
		last_data = last->id + 1;
		if (last->next != ID_NONE) {
			uint8_t *b = vol->scratch;
			put32(b, last->id);
			put32(b + 4, last->prev);
			put32(b + 8, ID_NONE);
			r = st_write_record(vol, last->id, b, PART_SIZE);
			if (r)
				return r;
		}
	}
	r = drop_parts(vol, drop);
	if (r)
		return r;
	r = st_locate(vol, last_data, &loc);
	if (r == SIEFFS_ERR_NOENT)
		return SIEFFS_OK;
	if (r)
		return r;
	if (!pieces)
		return st_delete_record(vol, &loc);
	/* The last piece kept ends where the file now does: its record is cut to that length, as the
	 * firmware's shrink cuts it. Left longer, the firmware's later growth of the file refuses it
	 * (the record must be shorter than the size it grows to). */
	{
		uint32_t keep = size - (pieces - 1) * vol->chunk_size;
		if (loc.size <= keep)
			return SIEFFS_OK;
		r = st_read_record(vol, &loc, 0, vol->scratch, keep);
		return r ? r : st_write_record(vol, last_data, vol->scratch, keep);
	}
}

/*
 * SGOLD has no size in the header: the pieces are the size, so no header can commit a shorter file
 * before its chain is cut. The chain is ended first, and the last piece kept is cut next. Until
 * then the parts after it are all there and the mount links them again (sg_recover()). A piece
 * cut short or gone, or with a whole piece the first part deleted, is the shorter file's. The
 * stock firmware reads the file at every step: with a truncated piece in the middle of a chain it
 * would not. Everything is placed before anything changes.
 */
static int sg_shrink(sieffs_file_t *file, sieffs_hdr_t *hdr, uint32_t size, const part_t *last) {
	sieffs_volume_t *vol = file->vol;
	uint32_t pieces = (size + vol->chunk_size - 1) >> vol->chunk_shift, n = 0;
	uint32_t holder = pieces < 2 ? hdr->id : last->id, tail = pieces < 2 ? hdr->next : last->next;
	uint32_t keep = pieces ? size - (pieces - 1) * vol->chunk_size : 0;
	rec_need_t need[3];
	rec_loc_t data, loc;
	int r = st_locate(vol, holder + 1, &data), cut = !r && data.size > keep;
	if (r && r != SIEFFS_ERR_NOENT)
		return r;
	hdr->time = vol->time;
	if (pieces < 2)
		hdr->next = ID_NONE;
	need[n++] = (rec_need_t){hdr->id, sg_hdr_size(vol, hdr)};
	if (pieces >= 2 && tail != ID_NONE) {
		if ((r = st_locate(vol, holder, &loc)))
			return r;
		need[n++] = (rec_need_t){holder, loc.size};
	}
	if (cut && keep)
		need[n++] = (rec_need_t){holder + 1, keep};
	if ((r = st_reserve(vol, need, n)) || (r = obj_hdr_write(vol, hdr)) ||
	    (pieces >= 2 && tail != ID_NONE && (r = sg_part_write(vol, holder, last->prev, 0, 0))))
		return r;
	if (cut) {
		/* A reclaim for the reservation can have moved the piece. */
		r = st_locate(vol, holder + 1, &data);
		if (!r && keep)
			r = st_read_record(vol, &data, 0, vol->scratch, keep);
		if (!r)
			r = keep ? st_write_record(vol, holder + 1, vol->scratch, keep) : st_delete_record(vol, &data);
		if (r) {
			/* The ended chain is the next mount's to link again. */
			if (tail != ID_NONE)
				vol->readonly = 1;
			return r;
		}
	}
	file->trunc = 0;
	file->next = hdr->next;
	file->size = size;
	file->dirty = 0;
	return tail == ID_NONE ? SIEFFS_OK : drop_parts(vol, tail);
}

/*
 * Cuts a file down on the flash, to a shorter size: the header first, with the chain as it will
 * be, then the end of that chain, then the records nothing leads to any more. A cut of power
 * leaves the short file, or a short file with records to reclaim, which the next mount ends as
 * this would (obj_check). The header on the flash is then the file's (HDR gives and takes the
 * chain); what the handle shows of the file, its size and position, is left to the caller: a
 * truncation sets them, a write that goes on keeps them.
 */
static int shrink(sieffs_file_t *file, sieffs_hdr_t *hdr, uint32_t size) {
	sieffs_volume_t *vol = file->vol;
	uint32_t old_next = hdr->next;
	part_t last;
	int r;
	file->walk_piece = 0;
	vol->cuts++;
	/* The chain is cut after the last kept part, found before anything is written. */
	r = last_part(vol, old_next, size, &last);
	if (r)
		return r;
	if (vol->layout == SIEFFS_LAYOUT_SGOLD)
		return sg_shrink(file, hdr, size, &last);
	hdr->size = size;
	hdr->time = vol->time;
	hdr->next = size > vol->chunk_size ? old_next : ID_NONE;
	r = obj_hdr_write(vol, hdr);
	if (r)
		return r;
	file->trunc = 0;   /* The header committed, even if disposing of the old chain fails. */
	file->next = hdr->next;
	file->size = size;
	file->dirty = 0;
	return chain_end(vol, hdr->id, old_next, size, &last);
}

/* Compare a full record, rejecting a different prefix before reading the
 * rest. The scratch is free until the next program or header read. */
static int record_equal(sieffs_volume_t *vol, const rec_loc_t *loc, const uint8_t *data, uint32_t n) {
	if (loc->size != n)
		return 0;
	uint32_t probe = n < 16 ? n : 16;
	uint8_t *b = vol->scratch;
	int r = st_read_record(vol, loc, 0, b, probe);
	if (r || memcmp(b, data, probe))
		return r;
	r = st_read_record(vol, loc, probe, b, n - probe);
	return r ? r : !memcmp(b, data + probe, n - probe);
}

/* Only a single call supplying the entire old file can prove that a
 * multi-piece truncating rewrite is redundant before committing anything. */
static int file_equal(sieffs_volume_t *vol, const sieffs_hdr_t *old, const uint8_t *data) {
	uint32_t id = old->id, next = old->next;
	for (uint32_t pos = 0; pos < old->size; pos += vol->chunk_size) {
		if (pos) {
			part_t part;
			if (next > ID_MAX)
				return 0;
			int r = part_read(vol, next, &part);
			if (r)
				return r == SIEFFS_ERR_IO ? r : 0;
			id = next;
			next = part.next;
		}
		rec_loc_t loc;
		int r = st_locate(vol, id + 1, &loc);
		if (r)
			return r == SIEFFS_ERR_NOENT ? 0 : r;
		uint32_t left = old->size - pos;
		r = record_equal(vol, &loc, data + pos, left < vol->chunk_size ? left : vol->chunk_size);
		if (r != 1)
			return r;
	}
	return next == ID_NONE;
}

/*
 * Finish a deferred SIEFFS_O_TRUNC. A single piece of unchanged length can
 * be replaced atomically by put_piece. For a larger file, return 1 if the
 * entire write already matches the chain. Otherwise truncate before writing
 * so a power cut cannot expose a mix of old and new pieces.
 */
static int truncate_first(sieffs_file_t *file, uint32_t target, const uint8_t *whole) {
	sieffs_hdr_t old;
	uint32_t size = file->size;
	int r;
	if (!file->trunc)
		return SIEFFS_OK;
	r = file_hdr(file, &old, 1);
	if (r)
		return r;
	if (target <= file->vol->chunk_size && old.size == target && old.next == ID_NONE)
		return SIEFFS_OK;   /* put_piece commits the replacement. */
	if (whole && target == old.size) {
		r = file_equal(file->vol, &old, whole);
		if (r == 1) {
			file->trunc = 0;
			file->dirty = 1;  /* flush still updates the timestamp */
			file->next = old.next;
			file->pos = file->size = target;
		}
		if (r)
			return r;
	}
	/* The old file is cut to nothing; the handle's size is what is being written. */
	r = shrink(file, &old, 0);
	file->size = size;
	return r;
}

/*
 * Writes n bytes at in_piece of a piece as the piece's new record (W1), with what it held and
 * what waits in the file (SRC NULL: zeros): what is composed is its whole new content, plen
 * bytes. A piece beyond the chain's end gets its data record, then its part, then the link from
 * the record before, and
 * NEW_PART is its part's id. LINK and PART are the record whose next points to the part and the part's
 * id when there is one, with its data record DATA_ID when it has one (HAVE). A truncation the
 * file was opened with has been ended before the chain was walked.
 */
static int put_piece(sieffs_file_t *file, uint32_t piece, uint32_t plen, uint32_t in_piece,
                     const uint8_t *src, uint32_t n, uint32_t link, uint32_t part,
                     uint32_t data_id, int have, uint32_t old_size, uint32_t *new_part) {
	sieffs_volume_t *vol = file->vol;
	uint8_t *b = vol->scratch;
	rec_loc_t loc;
	int r;
	*new_part = ID_NONE;
	/* A piece of a file that is one piece long ends the file's truncation here, at its final
	 * size; what the piece held is gone from the flash if it was cut away. */
	if (file->trunc) {
		r = truncate_first(file, plen, NULL);
		if (r)
			return r;
		if (!piece)
			have = st_index_get(vol, data_id, &loc);
	}
	/* A pending prefix and a completing write are contiguous. flush_piece passes
	 * the pending bytes themselves, so they must only be applied once. */
	uint8_t *dst = file->piece;
	uint32_t pending = file->pend_len && file->pend_piece == piece && in_piece != file->pend_off
	                     ? file->pend_len : 0;
	uint32_t begin = in_piece - pending, end = in_piece + n, base = piece * vol->chunk_size;
	if (pending)
		old_size = file->pend_old;
	uint32_t keep = old_size > base ? old_size - base : 0;
	if (keep > plen)
		keep = plen;
	if (have) {
		r = st_locate(vol, data_id, &loc);
		if (r)
			return r;
		if (keep > loc.size)
			keep = loc.size;
	} else {
		/* What the piece held is lost: only a write of all of it can stand for that. */
		if (keep && (begin || end < plen))
			return SIEFFS_ERR_IO;
		keep = 0;
	}
	/* A partial update needs the surrounding bytes. Never retain bytes past
	 * the old EOF, including data left by an interrupted grow. */
	int partial = begin || end < plen;
	if (partial) {
		/* Check just the patch first. Identical patches need no surrounding
		 * bytes. A changed patch only needs the prefix and suffix preserved. */
		if (have && keep == plen && loc.size == plen && src) {
			r = st_read_record(vol, &loc, begin, b, end - begin);
			if (r)
				return r;
			if (!memcmp(b + pending, src, n) &&
			    (!pending || !memcmp(b, dst + begin, pending))) {
				file->trunc = 0;
				return SIEFFS_OK;
			}
		}
		uint32_t prefix = keep < begin ? keep : begin;
		if (prefix && (r = st_read_record(vol, &loc, 0, dst, prefix)))
			return r;
		if (end < keep && (r = st_read_record(vol, &loc, end, dst + end, keep - end)))
			return r;
		/* Pending bytes are already at their final offsets. Zero only
		 * the gaps outside the patch, never the buffered range itself. */
		if (keep < begin)
			memset(dst + keep, 0, begin - keep);
		uint32_t tail = keep > end ? keep : end;
		if (tail < plen)
			memset(dst + tail, 0, plen - tail);
	}
	if (!src)
		memset(dst + in_piece, 0, n);
	else if (src != dst + in_piece)
		memmove(dst + in_piece, src, n);
	if (!partial && have) {
		r = record_equal(vol, &loc, dst, plen);
		if (r < 0)
			return r;
		if (r) {
			file->trunc = 0;
			return SIEFFS_OK;
		}
	}
	if (have) {
		r = st_write_record(vol, data_id, file->piece, plen);
	} else if (!piece || part != ID_NONE) {
		/* A part can be there without its data: SGOLD's empty last piece, or a lost record. */
		r = st_write_record(vol, piece ? part + 1 : file->id + 1, file->piece, plen);
	} else {
		/* A new piece: its data, then its part, then the link from the record before. */
		part = obj_new_id(vol);
		if (part == ID_NONE)
			return SIEFFS_ERR_NOSPC;
		*new_part = part;
		r = st_write_record(vol, part + 1, file->piece, plen);
		if (!r) {
			put32(b, part);
			put32(b + 4, link);
			put32(b + 8, ID_NONE);
			r = vol->layout == SIEFFS_LAYOUT_SGOLD ?
			    sg_part_write(vol, part, link, file->parent, file->attributes) :
			    st_write_record(vol, part, b, PART_SIZE);
		}
		/* A file's header not written yet is written with its chain. */
		if (!r && !(file->unlisted && link == file->id))
			r = st_locate(vol, link, &loc);
		if (!r && !(file->unlisted && link == file->id))
			r = patch_link(vol, &loc, part);
		/* Not linked, the piece goes again: nothing would lead to it. */
		if (r) {
			*new_part = ID_NONE;
			if (!st_locate(vol, part, &loc))
				(void)st_delete_record(vol, &loc);
			if (!st_locate(vol, part + 1, &loc))
				(void)st_delete_record(vol, &loc);
		}
	}
	if (!r)
		file->trunc = 0;
	return r;
}

/* A handle's walk, kept for the file's next handle while no id is freed and no chain cut: a
 * part's id stays the part's until then, and a chain only grows. */
static void hint_put(sieffs_file_t *file) {
	sieffs_volume_t *vol = file->vol;
	struct sieffs_walk_hint *h = NULL;
	if (!file->walk_piece || file->walk_cuts != vol->cuts)
		return;
	for (uint32_t i = 0; i < 4 && !h; i++)
		if (vol->hints[i].id == file->id)
			h = &vol->hints[i];
	if (!h)
		h = &vol->hints[vol->hint_next++ % 4];
	else if (h->cuts == vol->cuts && h->piece >= file->walk_piece)
		return;   /* the furthest walk is kept: a part before it is no help to an append */
	h->id = file->id;
	h->piece = file->walk_piece;
	h->part = file->walk_part;
	h->cuts = vol->cuts;
}

void obj_hint_get(sieffs_file_t *file) {
	const sieffs_volume_t *vol = file->vol;
	file->walk_piece = 0;
	for (uint32_t i = 0; i < 4; i++) {
		const struct sieffs_walk_hint *h = &vol->hints[i];
		if (h->id == file->id && h->cuts == vol->cuts && h->piece) {
			file->walk_piece = h->piece;
			file->walk_part = h->part;
			file->walk_cuts = h->cuts;
		}
	}
}

/*
 * The data record of a file's piece, as obj_piece_record() finds it, and where it is (LOC). The
 * walk goes on from the piece the file's last read or write found when that is not past this one,
 * and back along the parts' prev (F7) when this one is nearer to it than to the chain's start: a
 * file read or written from its start to its end walks its chain once. A walk found before an id
 * was freed or a chain cut (vol->cuts), or a part found there no more, sends the walk back to the
 * start. The piece found becomes the file's.
 */
static uint32_t file_piece_record(sieffs_file_t *file, uint32_t piece, rec_loc_t *loc) {
	sieffs_volume_t *vol = file->vol;
	uint32_t k = 0, part = ID_NONE, next = file->next;
	part_t p;
	if (!piece)
		return st_locate(vol, file->id + 1, loc) == SIEFFS_OK ? file->id + 1 : ID_NONE;
	/* Store one forward link per power-of-two stride. Small files
	 * keep every link. Larger files distribute the same space over
	 * the full chain. chain[0] is always the header link. */
	uint32_t shift = 0;
	if (!file->writing) {
		if (vol->chain_id != file->id || vol->chain_changes != vol->changes) {
			uint32_t last = (file->size - 1) >> vol->chunk_shift;
			while ((last >> shift) >= sizeof(vol->chain) / sizeof(vol->chain[0]))
				shift++;
			vol->chain_shift = shift;
			vol->chain_id = file->id;
			vol->chain_changes = vol->changes;
			vol->chain_count = 0;
			vol->chain[0] = next;
		}
		shift = vol->chain_shift;
		if (!shift && piece <= vol->chain_count) {
			/* The next read may continue from this piece, including
			 * when a reopened handle inherited the same walk_piece. */
			file->walk_piece = piece;
			file->walk_part = vol->chain[piece - 1];
			file->walk_cuts = vol->cuts;
			file->hint.next_part = vol->chain[piece];
			uint32_t data = file->walk_part + 1;
			return st_locate(vol, data, loc) == SIEFFS_OK ? data : ID_NONE;
		}
		uint32_t checkpoint = (piece - 1) >> shift;
		if (checkpoint > vol->chain_count)
			checkpoint = vol->chain_count;
		k = checkpoint << shift;
		next = vol->chain[checkpoint];
	}
	/* The previous read already decoded this link. A write invalidates
	 * seen_piece before we get here, even when it only grew the chain. */
	if (!file->writing && file->seen_piece == file->walk_piece && file->walk_piece > k && file->walk_piece < piece) {
		k = file->walk_piece;
		next = file->hint.next_part;
	} else if (file->walk_piece > k && file->walk_cuts == vol->cuts &&
	           file->walk_piece - k < 2 * (piece - k) && !part_read(vol, file->walk_part, &p)) {
		if (file->walk_piece <= piece) {
			k = file->walk_piece;
			part = file->walk_part;
			next = p.next;
		} else {
			/* Each part on the way back must lead to the one it was reached from. */
			uint32_t at = file->walk_piece, cur = file->walk_part;
			part_t back;
			while (at > piece && p.prev <= ID_MAX && !part_read(vol, p.prev, &back) && back.next == cur) {
				cur = p.prev;
				p = back;
				at--;
			}
			if (at == piece) {
				k = piece;
				part = cur;
				next = p.next;
			}
		}
	}
	while (k < piece) {
		if (next > ID_MAX || part_read(vol, next, &p))
			return ID_NONE;
		part = next;
		next = p.next;
		k++;
		if (!file->writing && k == ((vol->chain_count + 1) << shift))
			vol->chain[++vol->chain_count] = next;
	}
	if (!file->writing)
		file->hint.next_part = next;
	file->walk_piece = piece;
	file->walk_part = part;
	file->walk_cuts = vol->cuts;
	hint_put(file);
	return st_locate(vol, part + 1, loc) == SIEFFS_OK ? part + 1 : ID_NONE;
}

/*
 * A writer's chain is the handle's, which its header on the flash is behind while it is dirty.
 * A reader's is the header's: another handle may have cut the file, and the ids it freed may
 * be another file's by now. What a reader read stands while nothing on the volume changes.
 */
static int read_refresh(sieffs_file_t *file) {
	sieffs_hdr_t hdr;
	int r;
	if (!file->writing && file->seen_ok && file->seen == file->vol->changes)
		return SIEFFS_OK;
	r = file_hdr(file, &hdr, 0);
	if (r)
		return r;
	if (!file->writing) {
		file->size = hdr.size;
		file->next = hdr.next;
		file->seen_ok = 1;
		file->seen = file->vol->changes;
	}
	file->seen_piece = ID_NONE;
	return SIEFFS_OK;
}

/* The data record of a file's piece for a read, ID_NONE for none, and where it is. */
static int read_piece(sieffs_file_t *file, uint32_t piece, uint32_t *data_id, rec_loc_t *loc) {
	uint32_t errors = file->vol->read_errors;
	if (piece == file->seen_piece) {
		*data_id = file->seen_data;
		loc->block = file->seen_block;
		loc->fit = file->seen_fit;
		loc->size = file->seen_size;
		loc->data = file->seen_off;
		loc->id = *data_id;
		return SIEFFS_OK;
	}
	*data_id = file_piece_record(file, piece, loc);
	/* Not found because something could not be read is not a piece that is not there. */
	if (*data_id == ID_NONE && file->vol->read_errors != errors)
		return SIEFFS_ERR_IO;
	if (!file->writing) {
		file->seen_piece = *data_id == ID_NONE ? ID_NONE : piece;
		file->seen_data = *data_id;
		file->seen_block = loc->block;
		file->seen_fit = loc->fit;
		file->seen_size = loc->size;
		file->seen_off = loc->data;
	}
	return SIEFFS_OK;
}

int sieffs_extent(sieffs_file_t *file, uint32_t pos, uint32_t *off, uint32_t *len) {
	sieffs_volume_t *vol;
	rec_loc_t loc = {0};
	uint32_t data_id, in, n;
	int r = check_file(file, 0);
	*off = SIEFFS_SCATTERED;
	*len = 0;
	if (r)
		return r;
	vol = file->vol;
	if (file->writing)
		return SIEFFS_ERR_BUSY;
	/* sg_read() walks such a volume's chains by other rules. */
	if (vol->layout == SIEFFS_LAYOUT_SGOLD && vol->cfg.readonly)
		return SIEFFS_ERR_INVAL;
	r = read_refresh(file);
	if (r || pos >= file->size)
		return r;
	r = read_piece(file, pos >> vol->chunk_shift, &data_id, &loc);
	if (r)
		return r;
	in = pos & (vol->chunk_size - 1);
	n = vol->chunk_size - in;
	if (n > file->size - pos)
		n = file->size - pos;
	if (data_id == ID_NONE || loc.size < in + n)
		return SIEFFS_ERR_IO;
	st_extent(vol, &loc, in, off, len);
	if (*len > n)
		*len = n;
	return SIEFFS_OK;
}

int sieffs_read(sieffs_file_t *file, void *buf, uint32_t len) {
	sieffs_volume_t *vol;
	uint8_t *out = buf;
	uint32_t left;
	int r = check_file(file, 0);
	if (r)
		return r;
	vol = file->vol;
	if (vol->layout == SIEFFS_LAYOUT_SGOLD) {
		if (vol->cfg.readonly)
			return sg_read(file, out, len);
		if (!out && len)
			return SIEFFS_ERR_INVAL;
	}
	r = read_refresh(file);
	if (r)
		return r;
	if (!len || file->pos >= file->size)
		return 0;
	left = file->size - file->pos < len ? file->size - file->pos : len;
	/* Small sequential calls often stay inside a single contiguous
	 * run. The generation check above invalidated stale locations.
	 * On ELKA a whole number of regions has no inline tail. */
	if (!file->writing && file->seen_piece == (file->pos >> vol->chunk_shift) &&
	    (vol->layout == SIEFFS_LAYOUT_SGOLD2 || !(file->seen_size & (ELKA_REGION - 1)))) {
		uint32_t in = file->pos & (vol->chunk_size - 1);
		if (left <= vol->chunk_size - in && in + left <= file->seen_size) {
			uint32_t off = file->seen_block * vol->flash->block_size + file->seen_off + in;
			r = st_read(vol, off, out, left);
			if (r)
				return r;
			file->pos += left;
			return (int)left;
		}
	}
	while (left) {
		uint32_t piece = file->pos >> vol->chunk_shift, in = (file->pos & (vol->chunk_size - 1));
		uint32_t n = vol->chunk_size - in, data_id;  /* left already stops at EOF */
		rec_loc_t loc = {0};
		r = read_piece(file, piece, &data_id, &loc);
		if (r)
			return r;
		if (n > left)
			n = left;
		/* The size covers bytes no record holds: lost, and never to be taken for zeros. */
		if ((data_id == ID_NONE || loc.size < in + n) &&
		    !(file->writing && file->pend_len && piece == file->pend_piece))
			return SIEFFS_ERR_IO;
		if (data_id == ID_NONE) {
			for (uint32_t i = 0; i < n; i++)
				out[i] = 0;
		} else {
			uint32_t got = loc.size > in ? (loc.size - in < n ? loc.size - in : n) : 0;
			if (got) {
				r = st_read_record(vol, &loc, in, out, got);
				if (r)
					return r;
			}
			for (uint32_t i = got; i < n; i++)
				out[i] = 0;
		}
		/* The piece waiting in a writer's buffer is read from there: what it held past the
		 * file's size before is not the file's, and reads as zeros. */
		if (file->writing && file->pend_len && piece == file->pend_piece) {
			for (uint32_t i = 0; i < n; i++) {
				uint32_t at = in + i;
				if (at >= file->pend_off && at < file->pend_off + file->pend_len)
					out[i] = file->piece[at];
				else if (piece * vol->chunk_size + at >= file->pend_old)
					out[i] = 0;
			}
		}
		out += n;
		file->pos += n;
		left -= n;
	}
	return (int)(out - (uint8_t *)buf);
}

/*
 * Writes at the file's position. Every changed piece is written as a new record with
 * what it held, what is written to it and what waited in it, as the firmware writes a range of an
 * object (W1); a piece beyond the file's end is a new record, and its part is linked into the
 * chain. A piece the write leaves short of its end waits in the buffer instead, until a write
 * completes it (W3): a file written in small calls costs a record a piece, not a call. The
 * header is written by obj_flush().
 */
static int grow(sieffs_file_t *file, uint32_t size);
static int flush_piece(sieffs_file_t *file);

int sieffs_write(sieffs_file_t *file, const void *buf, uint32_t len) {
	sieffs_volume_t *vol;
	uint32_t first, last, newsize, written = 0, part_of_1, link, link_next, np, start, old_size;
	uint32_t walk_piece = 0, walk_part = ID_NONE, cuts;
	const uint8_t *in = buf;
	int r = check_file(file, 1);
	if (r)
		return r;
	vol = file->vol;
	if ((r = st_writable(vol)))
		return r;
	if (!len)
		return 0;
	if ((uint64_t)file->pos + len > 0x7FFFFFFFull)
		return SIEFFS_ERR_RANGE;
	/* Extending the same buffered range changes no links or on-flash state. */
	if (file->pend_len && file->pos == file->pend_piece * vol->chunk_size + file->pend_off + file->pend_len &&
	    len < vol->chunk_size - file->pend_off - file->pend_len) {
		uint8_t *at = file->piece + file->pend_off + file->pend_len;
		if (in)
			memmove(at, in, len);
		else
			memset(at, 0, len);
		file->pend_len += len;
		file->pos += len;
		if (file->pos > file->size)
			file->size = file->pos;
		file->pend_size = piece_len(vol, file->size, file->pend_piece);
		return (int)len;
	}
	/* The writer owns the chain. Only truncate_first and flush need the
	 * on-flash header, which can lag the handle by several pieces. */
	/* What waits goes to the flash first when the write does not go on where the waiting ended;
	 * the header waits for the flush. */
	if (file->pend_len && file->pos != file->pend_piece * vol->chunk_size + file->pend_off + file->pend_len) {
		r = flush_piece(file);
		if (r)
			return r;
	}
	/* The pieces between the file's end and a write past it are written as zeros first: a
	 * file's chain has a part for every piece. */
	if ((file->pos & ~(vol->chunk_size - 1)) > file->size) {
		uint32_t pos = file->pos;
		r = grow(file, (file->pos & ~(vol->chunk_size - 1)));
		file->pos = pos;
		if (r)
			return r;
	}
	old_size = file->size;
	newsize = file->pos + len > file->size ? file->pos + len : file->size;
	/* A truncation the file was opened with ends before the chain is walked for a file of more
	 * pieces than one; a file of one piece is cut, or kept, when its piece is written. */
	if (newsize > vol->chunk_size) {
		r = truncate_first(file, newsize, !file->pos && !file->pend_len && len == newsize ? in : NULL);
		if (r)
			return r == 1 ? (int)len : r;
	}
	first = file->pos >> vol->chunk_shift;
	last = (file->pos + len - 1) >> vol->chunk_shift;
	/* The chain as the file has it now: the header on the flash is older where it is dirty. */
	part_of_1 = file->next <= ID_MAX ? file->next : ID_NONE;
	/* The record whose next links to a piece's part: the header for the first, else the part
	 * of the piece before. */
	link = file->id;
	link_next = file->next;
	/* The walk goes on from the piece the last read or write found, when that is before the first
	 * piece written. Afterwards the file keeps the part of the piece before the last written,
	 * which is there whether the last is written or waits. */
	start = 0;
	cuts = vol->cuts;
	if (file->walk_piece && file->walk_cuts == cuts && file->walk_piece <= first) {
		part_t at;
		if (!part_read(vol, file->walk_part, &at)) {
			if (file->walk_piece < first) {
				start = file->walk_piece + 1;
				link = file->walk_part;
				link_next = at.next;
			} else if (first == 1 ? at.prev == file->id : at.prev >= FIRST_ID && at.prev <= ID_MAX && !(at.prev & 1)) {
				/* The walk found the first piece written: the record before is its part's prev. */
				start = first;
				link = at.prev;
				link_next = file->walk_part;
			}
		}
	}
	file->walk_piece = 0;

	for (uint32_t piece = start; piece <= last; piece++) {
		uint32_t part = ID_NONE, data_id = ID_NONE, have = 0, plen = piece_len(vol, newsize, piece);
		part_t p;
		rec_loc_t probe;
		int linked = 0;
		if (piece == last && piece >= 2) {
			walk_piece = piece - 1;
			walk_part = link;
		}
		if (!piece) {
			data_id = file->id + 1;
		} else if (link_next <= ID_MAX) {
			if (part_read(vol, link_next, &p))
				return SIEFFS_ERR_IO;
			part = link_next;
			data_id = part + 1;
			linked = 1;
		} else if (piece < first) {
			return SIEFFS_ERR_IO;
		}
		/* put_piece locates the data when it needs it. Until then only
		 * existence matters, and the in-memory index already knows that. */
		have = piece >= first && data_id != ID_NONE && st_index_get(vol, data_id, &probe);
		if (piece >= first) {
			uint32_t in_piece = piece == first ? (file->pos & (vol->chunk_size - 1)) : 0, n;
			n = plen - in_piece < len - written ? plen - in_piece : len - written;
			if (piece == last && in_piece + n < vol->chunk_size) {
				/* The piece is not complete: its new bytes wait for the rest of it, after those
				 * that wait already when the write goes on where they ended. */
				if (!file->pend_len)
					file->pend_old = old_size;
				uint8_t *at = file->piece + in_piece;
				if (in)
					memmove(at, in + written, n);
				else
					memset(at, 0, n);
				file->pend_off = in_piece - file->pend_len;
				file->pend_len += n;
				file->pend_piece = piece;
				file->pend_size = plen;
				file->pend_part = part;
				file->pend_data = data_id;
				file->pend_link = link;
				file->pend_have = (uint8_t)have;
				file->pos += len;
				file->size = newsize;
				file->next = part_of_1;
				file->dirty = 1;
				file->walk_piece = walk_piece;
				file->walk_part = walk_part;
				file->walk_cuts = cuts;
				hint_put(file);
				return (int)len;   /* written needs no counting: the last piece takes the rest */
			}
			r = put_piece(file, piece, plen, in_piece, in ? in + written : NULL, n, link, part, data_id, have,
			              old_size, &np);
			if (r) {
				/* The file is what was written of it: its pieces up to this one, linked. */
				uint32_t end = written ? file->pos + written : 0;
				file->size = old_size > end ? old_size : end;
				file->next = part_of_1;
				file->dirty = 1;
				return r;
			}
			written += n;
			file->pend_len = 0;
			if (np != ID_NONE)
				part = np;
			if (piece == 1)
				part_of_1 = part;
		}
		if (!piece) {
			link = file->id;
			link_next = file->next;
		} else {
			/* A part just created ends the chain; an old one leads on. */
			link = part;
			link_next = linked ? p.next : ID_NONE;
		}
	}
	file->size = newsize;
	file->next = part_of_1;
	file->dirty = 1;
	file->pos += len;
	file->walk_piece = walk_piece;
	file->walk_part = walk_part;
	file->walk_cuts = cuts;
	hint_put(file);
	return (int)len;
}

/*
 * Drops the piece waiting in the buffer: the file is what the flash holds, a new piece is not
 * there and one that was keeps its record, so that the header obj_flush() writes next agrees with
 * the chain.
 */
static void drop_piece(sieffs_file_t *file) {
	sieffs_volume_t *vol = file->vol;
	uint32_t base = file->pend_piece * vol->chunk_size;
	file->pend_len = 0;
	file->dirty = 1;
	if (file->size <= base + vol->chunk_size) {
		uint32_t keep = 0;
		rec_loc_t loc;
		if (file->pend_have && file->pend_old > base && !st_locate(vol, file->pend_data, &loc))
			keep = loc.size < file->pend_old - base ? loc.size : file->pend_old - base;
		file->size = base + keep;
	}
}

/* Writes the piece waiting in the buffer, not the header. Refused, the piece is dropped. */
static int flush_piece(sieffs_file_t *file) {
	uint32_t np;
	int r;
	if (!file->pend_len)
		return SIEFFS_OK;
	r = put_piece(file, file->pend_piece, file->pend_size, file->pend_off, file->piece + file->pend_off, file->pend_len,
	              file->pend_link, file->pend_part, file->pend_data, file->pend_have, file->pend_old, &np);
	if (r) {
		drop_piece(file);
		return r;
	}
	file->pend_len = 0;
	file->dirty = 1;
	/* A new part for piece 1 starts the chain; a piece that was there keeps it. */
	if (file->pend_piece == 1 && np != ID_NONE)
		file->next = np;
	return SIEFFS_OK;
}

/*
 * Writes what waits in a file open for writing to the flash (W3): the piece that is not
 * complete, a truncation nothing was written after, and the header.
 */
int obj_flush(sieffs_file_t *file) {
	sieffs_hdr_t hdr;
	int r = file_hdr(file, &hdr, 1), refused;
	if (r)
		return r;
	/* Between this check and inserting the entry only this file and GC
	 * can write. A reclaim moves the record but preserves its id and slots. */
	int use_slot = file->unlisted && file->seen == file->vol->changes && file->hint.free_entry.data != ID_NONE;
	refused = flush_piece(file);
	if (file->trunc) {
		if (refused)
			return refused;
		if (hdr.size)
			return shrink(file, &hdr, 0);
		file->trunc = 0;
	}
	if (file->unlisted) {
		/* A new file: its data is written, then its header, then its entry. */
		sieffs_hdr_t dir;
		hdr.size = file->size;
		hdr.next = file->next;
		r = obj_hdr_write(file->vol, &hdr);
		if (!r && use_slot)
			r = entry_write(file->vol, file->hint.free_entry.data, file->hint.free_entry.slot, file->id, &hdr.name);
		else if (!r) {
			r = obj_hdr_read(file->vol, file->parent, &dir);
			if (!r)
				r = dir_add(file->vol, &dir, file->id, &hdr.name);
		}
		if (!r) {
			file->unlisted = 0;
			file->dirty = 0;
		}
		return refused ? refused : r;
	}
	if (!file->dirty)
		return refused;
	if (hdr.size == file->size && hdr.next == file->next && hdr.time == file->vol->time) {
		file->dirty = 0;
		return refused;
	}
	hdr.size = file->size;
	hdr.next = file->next;
	hdr.time = file->vol->time;
	r = obj_hdr_write(file->vol, &hdr);
	if (!r)
		file->dirty = 0;
	return refused ? refused : r;
}

/* A writer's last flush. A new file it could not list goes: nothing would lead to what was
 * written of it, which the next mount would delete. */
int obj_close(sieffs_file_t *file) {
	int r = obj_flush(file);
	if (r && file->unlisted) {
		sieffs_hdr_t hdr = {.id = file->id, .next = file->next};
		(void)obj_records_delete(file->vol, &hdr);
	}
	return r;
}

int sieffs_seek(sieffs_file_t *file, int32_t off, int whence) {
	int64_t pos;
	int r = check_file(file, 0);
	if (r)
		return r;
	switch (whence) {
		case SIEFFS_SEEK_SET:
			pos = off;
			break;
		case SIEFFS_SEEK_CUR:
			pos = (int64_t)file->pos + off;
			break;
		case SIEFFS_SEEK_END:
			if (!file->writing && (!file->seen_ok || file->seen != file->vol->changes)) {
				/* A reader's size is its header's (sieffs_read()). */
				sieffs_hdr_t hdr;
				r = file_hdr(file, &hdr, 0);
				if (r)
					return r;
				file->size = hdr.size;
				file->next = hdr.next;
			}
			pos = (int64_t)file->size + off;
			break;
		default:
			return SIEFFS_ERR_INVAL;
	}
	if (pos < 0 || pos > 0x7FFFFFFF)
		return SIEFFS_ERR_RANGE;
	file->pos = (uint32_t)pos;
	return (int)pos;
}

/*
 * Sets a file's size. Growing it writes what the new pieces hold, zeros, through write().
 * Shrinking is shrink(). What waits in the file goes to the flash first.
 */
/* Grows a file to size with zeros, a piece at a time: write() takes a NULL buffer as zeros. The
 * position is the caller's to set again. */
static int grow(sieffs_file_t *file, uint32_t size) {
	sieffs_volume_t *vol = file->vol;
	file->pos = file->size;
	while (file->size < size) {
		uint32_t to_end = vol->chunk_size - (file->pos & (vol->chunk_size - 1)), n = size - file->pos;
		int r;
		if (n > to_end)
			n = to_end;
		r = sieffs_write(file, NULL, n);
		if (r <= 0)
			return r ? r : SIEFFS_ERR_IO;
	}
	return SIEFFS_OK;
}

int sieffs_truncate(sieffs_file_t *file, uint32_t size) {
	sieffs_hdr_t hdr;
	int r = file_hdr(file, &hdr, 1);
	if (r)
		return r;
	/* A waiting piece the truncation cuts away whole is not written. */
	if (file->pend_len && size <= file->pend_piece * file->vol->chunk_size)
		drop_piece(file);
	/* What the handle has and the flash not yet, so that the header read is the file's. */
	if (file->pend_len || file->trunc || file->dirty || file->unlisted) {
		r = obj_flush(file);
		if (!r)
			r = file_hdr(file, &hdr, 1);
		if (r)
			return r;
	}
	if (size == file->size)
		return SIEFFS_OK;
	/* The position stays where it is, past the end too, as ftruncate() leaves it. */
	if (size > file->size) {
		uint32_t saved = file->pos;
		r = grow(file, size);
		file->pos = saved;
		return r ? r : obj_flush(file);
	}
	return shrink(file, &hdr, size);
}

/* ---------------------------------------------------------------- the mount's check */

/* The files the firmware's record 4 lists as open for writing (J1): ids up to the first FFFFFFFF.
 * Returns how many are in list, none when the record is not there or does not read. */
static uint32_t open_files(const sieffs_volume_t *vol, uint32_t list[25]) {
	rec_loc_t loc;
	uint8_t b[100];
	uint32_t n = 0;
	if (st_locate(vol, 4, &loc) || loc.size != 100 || st_read_record(vol, &loc, 0, b, 100))
		return 0;
	for (uint32_t i = 0; i < 25 && get32(b + 4 * i) != ID_NONE; i++)
		list[n++] = get32(b + 4 * i);
	return n;
}

static int listed(const uint32_t *list, uint32_t n, uint32_t id) {
	for (uint32_t i = 0; i < n; i++)
		if (list[i] == id)
			return 1;
	return 0;
}

/*
 * The firmware's boot gives every file of record 4 the size its chain's data records add up to,
 * a missing one counting 0 (op 1): its header is written every few pieces only while it is
 * written. Done so here, with FIX; returns 1 for a file whose size is not that, or an error.
 */
static int sync_size(sieffs_volume_t *vol, uint32_t id, int fix) {
	sieffs_hdr_t hdr;
	rec_loc_t loc;
	part_t p;
	uint32_t sum = 0, next;
	int r = obj_hdr_read(vol, id, &hdr);
	if (r == SIEFFS_ERR_NOENT || r == SIEFFS_ERR_INVAL || (!r && is_dir(&hdr)))
		return 0;
	if (r)
		return r;
	next = hdr.next;
	r = st_locate(vol, id + 1, &loc);
	if (!r)
		sum = loc.size;
	for (uint32_t k = 0; !r || r == SIEFFS_ERR_NOENT; k++) {
		if (next == ID_NONE || k >= 0x10000)
			break;
		r = next < FIRST_ID || next > ID_MAX ? SIEFFS_ERR_NOENT : part_read(vol, next, &p);
		if (r)
			break;   /* a torn link: the chain ends there for the sum */
		r = st_locate(vol, p.id + 1, &loc);
		if (!r)
			sum += loc.size;
		next = p.next;
	}
	if (r && r != SIEFFS_ERR_NOENT && r != SIEFFS_ERR_INVAL)
		return r;
	if (sum == hdr.size)
		return 0;
	if (fix) {
		hdr.size = sum;
		r = obj_hdr_write(vol, &hdr);
		if (r)
			return r;
	}
	return 1;
}

/* A torn patch can be completed only when the programmed bits and the
 * successor's back-link identify one part. Never choose between two tails. */
static int link_target(const sieffs_volume_t *vol, uint32_t holder, uint32_t next, part_t *target) {
	int found = 0;
	for (uint32_t i = 0; i < vol->nslots; i++) {
		uint32_t id = index_id(vol->keys[i]);
		part_t p;
		if (id == ID_NONE || (id & 1) || id < FIRST_ID || (next & id) != id)
			continue;
		int r = part_read(vol, id, &p);
		if (r && r != SIEFFS_ERR_NOENT && r != SIEFFS_ERR_INVAL)
			return r;
		if (r || p.prev != holder)
			continue;
		if (found)
			return SIEFFS_ERR_INVAL;
		*target = p;
		found = 1;
	}
	return found ? SIEFFS_OK : SIEFFS_ERR_NOENT;
}

/* Marks a header's chain reached and looked at: its data or entries, its parts and theirs. A chain
 * that does not read to its end makes the check unsure. Returns 1 for a file whose chain goes past
 * its size, or whose last piece's record is longer than the size leaves it: a write or a truncation
 * that stopped, which end_chain() ends. */
static int mark_chain(sieffs_volume_t *vol, const sieffs_hdr_t *hdr, int *unsure) {
	uint32_t next = hdr->next, parts = 0, last_data = hdr->id + 1;
	uint32_t pieces = hdr->size ? 1 + ((hdr->size - 1) >> vol->chunk_shift) : 0;
	int patch = 0;
	rec_loc_t loc;
	part_t p;
	st_mark(vol, hdr->id + 1);
	for (; next != ID_NONE; parts++) {
		int r;
		if (parts >= 0x10000) {
			*unsure = 1;
			return 0;
		}
		/* A link no part answers to: a patch of it a cut of power tore (fix_link()). */
		r = next < FIRST_ID || next > ID_MAX ? SIEFFS_ERR_NOENT : part_read(vol, next, &p);
		if (r == SIEFFS_ERR_NOENT || r == SIEFFS_ERR_INVAL) {
			if (is_dir(hdr) || parts + 1 >= pieces)
				return 1;
			/* Ending here would strand data covered by the committed size.
			 * Follow a provable torn link without writing, or stop cleanup. */
			r = link_target(vol, last_data - 1, next, &p);
			if (r || patch)
				goto short_chain;
			patch = 1;
		}
		if (r) {
			*unsure = 1;
			return 0;
		}
		st_mark(vol, p.id);
		st_mark(vol, p.id + 1);
		last_data = p.id + 1;
		next = p.next;
	}
	if (is_dir(hdr))
		return 0;
	if (parts + 1 < pieces && hdr->id != vol->rewriting)
		goto short_chain;
	if (patch || parts + 1 > (pieces ? pieces : 1))
		return 1;
	if (st_locate(vol, last_data, &loc))
		return 0;
	return loc.size > hdr->size - (pieces ? pieces - 1 : 0) * vol->chunk_size;

short_chain:
	/* A stable missing part survives any number of re-reads. The detached
	 * records may be the file's only copy, not debris from a truncation. */
	*unsure = 1;
	vol->readonly = 1;
	return 0;
}

/*
 * Mends a link of a chain that leads to no part. A link is patched only from erased to a new part
 * whose prev is the record the link is in: the part the torn bits fit is that one, and the patch
 * is completed; with none, the record is written again ending the chain there.
 */
static int fix_link(sieffs_volume_t *vol, sieffs_hdr_t *hdr) {
	rec_loc_t loc;
	uint32_t holder = hdr->id, holder_prev = ID_NONE, next = hdr->next;
	part_t p;
	for (uint32_t k = 0; k < 0x10000 && next != ID_NONE; k++) {
		int r = next < FIRST_ID || next > ID_MAX ? SIEFFS_ERR_NOENT : part_read(vol, next, &p);
		if (!r) {
			holder_prev = holder;
			holder = next;
			next = p.next;
			continue;
		}
		if (r != SIEFFS_ERR_NOENT && r != SIEFFS_ERR_INVAL)
			return r;
		r = link_target(vol, holder, next, &p);
		if (!r) {
			r = st_locate(vol, holder, &loc);
			return r ? r : patch_link(vol, &loc, p.id);
		}
		if (r != SIEFFS_ERR_NOENT)
			return r;
		if (holder == hdr->id) {
			hdr->next = ID_NONE;
			return obj_hdr_write(vol, hdr);
		}
		{
			uint8_t *b = vol->scratch;
			put32(b, holder);
			put32(b + 4, holder_prev);
			put32(b + 8, ID_NONE);
			return st_write_record(vol, holder, b, PART_SIZE);
		}
	}
	return SIEFFS_OK;
}

/* Ends a file's chain at its size (mark_chain()): its header's next, then chain_end(). */
static int end_chain(sieffs_volume_t *vol, sieffs_hdr_t *hdr) {
	uint32_t old_next = hdr->next;
	part_t last;
	int r = last_part(vol, old_next, hdr->size, &last);
	if (r)
		return r;
	if (hdr->size <= vol->chunk_size && hdr->next != ID_NONE) {
		hdr->next = ID_NONE;
		r = obj_hdr_write(vol, hdr);
		if (r)
			return r;
	}
	return chain_end(vol, hdr->id, old_next, hdr->size, &last);
}

/* Whether a directory has an entry of the child under the hash its name has now: 1 or 0, or -1 when
 * it does not read. */
static int has_entry(const sieffs_volume_t *vol, const sieffs_hdr_t *dir, uint32_t child, uint32_t word) {
	dir_it_t it;
	uint32_t d, s;
	if (dir_start(vol, dir, &it))
		return -1;
	while (dir_next(&it, &d, &s))
		if (get32(it.rec + s * ENTRY_SIZE) == child && get32(it.rec + s * ENTRY_SIZE + 4) == word)
			return 1;
	return it.err ? -1 : 0;
}

/*
 * The entries of a directory a cut of power left in an operation (the driver's own; a firmware's
 * cut is its journal's, J1): an entry whose clear stopped half way (its hash cleared, D3) is
 * cleared; one whose file was renamed and whose new entry was not written (D1) gets that entry,
 * then is cleared; one of a header that is not there is cleared. The firmware lists the first two
 * and cannot open them.
 */
static int check_entries(sieffs_volume_t *vol, sieffs_hdr_t *dir, int fix) {
	/* The iterator owns the chain once started. Reuse the caller's
	 * header for the owner of a misplaced entry. */
	uint32_t parent = dir->id;
	dir_it_t it;
	uint32_t d, s;
	int n = 0, r;
	if (dir_start(vol, dir, &it))
		return 0;
	while (dir_next(&it, &d, &s)) {
		uint32_t id = get32(it.rec + s * ENTRY_SIZE), word = get32(it.rec + s * ENTRY_SIZE + 4);
		sieffs_hdr_t child;
		int clear = 0, lr, has;
		if (entry_torn(&it, s)) {
			n++;
			if (fix && (r = entry_write(vol, d, s, 0, NULL)))
				return r;
			continue;
		}
		if (!entry_taken(&it, s))
			continue;
		lr = obj_hdr_read(vol, id, &child);
		if (lr == SIEFFS_ERR_NOENT) {
			clear = 1;
		} else if (lr) {
			continue;
		} else if (word == 0xFFFF0000u) {
			clear = 1;
		} else if (child.parent == parent && word == (0xFFFF0000u | nm_hash(child.name.units, child.name.len))) {
			clear = !st_note_entry(vol, id);
		} else {
			uint32_t want = 0xFFFF0000u | nm_hash(child.name.units, child.name.len);
			/* Renamed: its entry goes where its header says, unless it is there already. */
			if (obj_hdr_read(vol, child.parent, dir) || !is_dir(dir))
				continue;
			has = has_entry(vol, dir, child.id, want);
			if (has < 0)
				continue;
			if (!has) {
				n++;
				if (fix && (r = dir_add(vol, dir, child.id, &child.name)))
					return r;
			}
			clear = 1;
		}
		if (clear) {
			n++;
			if (fix && (r = entry_write(vol, d, s, 0, NULL)))
				return r;
		}
	}
	return n;
}

/* During the read-only reachability walk, header reads use the second
 * scratch region. The first fits one pending bit per even 16-bit id.
 * Mark before scheduling so cycles and duplicate entries terminate. */
#define PENDING_BYTES (ID_MAX / 16 + 1)
_Static_assert(PENDING_BYTES <= SCRATCH_IMAGE, "mount worklist must fit in scratch");

static void schedule_header(sieffs_volume_t *vol, uint32_t id, uint32_t *first) {
	if (!st_mark(vol, id) || (id & 1))
		return;
	uint32_t byte = id / 16;
	vol->scratch[byte] |= 1u << ((id / 2) & 7);
	if (byte < *first)
		*first = byte;
}

/*
 * Marks what the root leads to, and counts the entries check_entries() mends in the directories
 * reached. A reached directory is read once, a file's header once: from its directory's entry.
 * Anything on the way that does not read makes the check unsure. Of the count, *chains is the
 * files whose write or truncation stopped (mark_chain()).
 */
static int mark_reached(sieffs_volume_t *vol, int *unsure, sieffs_hdr_t *hdr, int *chains) {
	sieffs_hdr_t child;
	int n = 0, c = 0;
	uint32_t first = PENDING_BYTES;
	memset(vol->scratch, 0, PENDING_BYTES);
	schedule_header(vol, ROOT_ID, &first);
	while (first < PENDING_BYTES) {
		if (!vol->scratch[first]) {
			first++;
			continue;
		}
		uint32_t bit = st_top_bit(vol->scratch[first]);
		vol->scratch[first] &= ~(1u << bit);
		uint32_t id = first * 16 + bit * 2, d, s;
		dir_it_t it;
		if (obj_hdr_read(vol, id, hdr)) {
			/* An entry leads to a record the driver does not read as a header: what it leads
			 * to cannot be told, and nothing is deleted. */
			if (part_read(vol, id, &(part_t){0}))
				*unsure = 1;
			continue;
		}
		c += mark_chain(vol, hdr, unsure);
		if (!is_dir(hdr))
			continue;
		if (dir_start(vol, hdr, &it)) {
			*unsure = 1;
			continue;
		}
		while (dir_next(&it, &d, &s)) {
			uint32_t cid = get32(it.rec + s * ENTRY_SIZE), word = get32(it.rec + s * ENTRY_SIZE + 4);
			if (entry_torn(&it, s))
				n++;
			if (!entry_taken(&it, s))
				continue;
			int lr = obj_hdr_read(vol, cid, &child);
			if (lr) {
				if (lr == SIEFFS_ERR_NOENT)
					n++;   /* an entry of a header that is not there */
				else if (lr == SIEFFS_ERR_IO)
					*unsure = 1;
				else
					schedule_header(vol, cid, &first);  /* may be a part */
				continue;
			}
			if (word == 0xFFFF0000u) {
				n++;   /* a clear that stopped half way */
			} else if (child.parent != id || word != (0xFFFF0000u | nm_hash(child.name.units, child.name.len))) {
				/* The iterator no longer needs hdr. Use it for the destination. */
				if (!obj_hdr_read(vol, child.parent, hdr) && is_dir(hdr)) {
					n++;
					if (has_entry(vol, hdr, child.id, 0xFFFF0000u | nm_hash(child.name.units, child.name.len)) == 0)
						n++;
				}
			} else if (!st_note_entry(vol, cid)) {
				n++;
			}
			if (is_dir(&child))
				schedule_header(vol, cid, &first);
			else if (st_mark(vol, cid))
				c += mark_chain(vol, &child, unsure);
		}
		if (it.err)
			*unsure = 1;
	}
	if (chains)
		*chains = c;
	return n + c;
}

/* J1 op 4. The header survives the gap between clearing the source and
 * installing the destination. Require every piece and back-link. */
static int rename_chain(sieffs_volume_t *vol, const sieffs_hdr_t *file) {
	uint32_t id = file->id, next = file->next, left = file->size;
	rec_loc_t loc;
	for (;;) {
		uint32_t size = left > vol->chunk_size ? vol->chunk_size : left;
		int r = st_locate(vol, id + 1, &loc);
		if (!size && r == SIEFFS_ERR_NOENT)
			return next == ID_NONE;
		if (r || loc.size != size)
			return 0;
		left -= size;
		if (!left)
			return next == ID_NONE;
		part_t p;
		if (next < FIRST_ID || next > ID_MAX || (next & 1) || part_read(vol, next, &p) || p.prev != id)
			return 0;
		id = next;
		next = p.next;
	}
}

int obj_writer_intact(sieffs_volume_t *vol, uint32_t id) {
	sieffs_hdr_t file;
	return id >= FIRST_ID && id <= ID_MAX && !(id & 1) && !obj_hdr_read(vol, id, &file) &&
	       !is_dir(&file) && rename_chain(vol, &file);
}

/* No unrelated tree repairs while the stock journal owns the rename. What another writer's cut
 * left takes no part in the link: objects nothing reaches, such as a create a cut stopped or the
 * pieces of a new file not linked yet, and chains past their file's size, an append that stopped.
 * obj_check mends them once the journal ends. The renamed file's own chain must be whole. */
static int rename_tree(sieffs_volume_t *vol, const sieffs_hdr_t *file) {
	sieffs_hdr_t hdr;
	int unsure = 0, chains = 0;
	int ok = mark_reached(vol, &unsure, &hdr, &chains) == chains && !unsure && st_marked(vol, file->parent);
	ok = ok && st_marked(vol, file->id);
	if (ok && !is_dir(file))
		ok = rename_chain(vol, file);
	st_unmark_all(vol);
	return ok && !vol->read_errors && !vol->readonly;
}

/* Do not resurrect a path component the UTF-8 API cannot name uniquely. */
int obj_replay_name(const sieffs_name_t *name) {
	if (!obj_valid_name(name) || (name->units[0] == '.' &&
	    (name->len <= 2 && name->units[name->len - 1] == '.')))
		return 0;
	for (unsigned i = 0; i < name->len; i++) {
		uint16_t c = name->units[i];
		if (c < 0xD800 || c >= 0xE000)
			continue;
		if (c >= 0xDC00 || ++i == name->len || (name->units[i] & 0xFC00) != 0xDC00)
			return 0;
	}
	return 1;
}

/* A file's pieces are whole but for the last, whatever its size says. */
static int whole_pieces(const sieffs_volume_t *vol, const sieffs_hdr_t *file) {
	uint32_t id = file->id, next = file->next;
	for (uint32_t k = 0; k < 0x10000; k++) {
		rec_loc_t loc;
		part_t p;
		int r = st_locate(vol, id + 1, &loc);
		if (next == ID_NONE)
			return !r || (r == SIEFFS_ERR_NOENT && !k);
		if (r || loc.size != vol->chunk_size || next > ID_MAX || part_read(vol, next, &p) || p.prev != id)
			return 0;
		id = next;
		next = p.next;
	}
	return 0;
}

/*
 * J1 op 11: the firmware writes a file's new pieces next to the old ones, under a new part or a
 * copy of the header, and links them in when record 2 says 33CC. Before that the old file is
 * whole, and the new pieces are deleted, as the firmware's boot does. The file's size may be the
 * new one already, and takes that of its pieces. Every step can be made again after a cut.
 */
int obj_undo_write(sieffs_volume_t *vol, uint32_t id, int write) {
	sieffs_hdr_t file, copy;
	rec_loc_t loc;
	part_t p;
	uint8_t b[100];
	uint32_t node = ID_NONE, next = ID_NONE;
	int unsure = 0, header = 0, there, ok;
	int context = st_index_get(vol, 2, &loc);
	if (id < FIRST_ID || id > ID_MAX || (id & 1) || obj_hdr_read(vol, id, &file) || is_dir(&file))
		return 0;
	if (context) {
		if (st_locate(vol, 2, &loc) || loc.size != 24 || st_read_record(vol, &loc, 0, b, 24) ||
		    get16(b + 22) == 0x33CC)
			return 0;
		node = get32(b + 12);
		if (node < FIRST_ID || node > ID_MAX || (node & 1) || node == id)
			return 0;
	}
	vol->rewriting = (uint16_t)id;
	/* Entries to mend elsewhere in the tree wait for obj_check(). */
	(void)mark_reached(vol, &unsure, &copy, NULL);
	ok = !unsure && st_marked(vol, id) && whole_pieces(vol, &file);
	vol->rewriting = 0;
	there = context && st_index_get(vol, node, &loc);
	if (there) {
		header = !obj_hdr_read(vol, node, &copy);
		if (header)
			ok = ok && !is_dir(&copy) && copy.parent == file.parent && nm_identical(&copy.name, &file.name);
		else
			ok = ok && !part_read(vol, node, &p);
		ok = ok && !st_marked(vol, node);
		if (ok)
			next = header ? copy.next : p.next;
	}
	for (uint32_t k = 0; ok && next <= ID_MAX && !part_read(vol, next, &p); k++) {
		ok = k < 0x10000 && !st_marked(vol, next);
		next = p.next;
	}
	st_unmark_all(vol);
	if (!ok || vol->read_errors || vol->readonly)
		return 0;
	if (!write)
		return 1;
	vol->deleting = 1;
	int r = !there ? SIEFFS_OK : header ? obj_records_delete(vol, &copy) : drop_parts(vol, node);
	/* The list of open files names the copy: gone, it would keep a rename from being journaled. */
	if (!r && context && !st_locate(vol, 4, &loc) && loc.size == sizeof(b) &&
	    !(r = st_read_record(vol, &loc, 0, b, sizeof(b))))
		for (uint32_t i = 0; !r && i < sizeof(b); i += 4)
			if (get32(b + i) == node)
				r = st_patch_record(vol, &loc, i, (const uint8_t[4]){0}, 4);
	if (!r && (r = sync_size(vol, id, 1)) > 0)
		r = SIEFFS_OK;
	if (!r && context && !(r = st_locate(vol, 2, &loc)))
		r = st_delete_record(vol, &loc);
	vol->deleting = 0;
	return !r && !vol->read_errors;
}

/* Restore at most one entry in an existing directory record. A cut after
 * publishing its replacement can leave the entry already linked. */
int obj_replay_rename(sieffs_volume_t *vol, uint32_t id, int write) {
	sieffs_hdr_t file, hdr;
	dir_it_t it;
	uint32_t d, s, dest = ID_NONE, slot = 0;
	int found = 0;
	if (id < FIRST_ID || id > ID_MAX || (id & 1) || obj_hdr_read(vol, id, &file) ||
	    !obj_replay_name(&file.name) || file.parent < ROOT_ID || (file.parent & 1))
		return 0;
	if (file.parent == id || obj_hdr_read(vol, file.parent, &hdr) ||
	    !is_dir(&hdr) || dir_start(vol, &hdr, &it))
		return 0;
	uint32_t hash = 0xFFFF0000u | nm_hash(file.name.units, file.name.len);
	while (dir_next(&it, &d, &s)) {
		uint8_t *e = it.rec + s * ENTRY_SIZE;
		uint32_t child = get32(e), word = get32(e + 4);
		if ((child == ID_NONE && word == ID_NONE) || (!child && word == 0xFFFF0000u)) {
			if (dest == ID_NONE) {
				dest = d;
				slot = s;
			}
		} else if (child == id) {
			if (found || word != hash)
				return 0;
			found = 1;
		} else if (obj_hdr_read(vol, child, &hdr) ||
		           nm_equal(hdr.name.units, hdr.name.len, file.name.units, file.name.len)) {
			return 0;
		}
	}
	if (it.err || vol->read_errors || (!found && dest == ID_NONE))
		return 0;
	/* Verify the complete tree as it would look after publishing this
	 * entry. This also checks a moved directory's entire subtree. */
	if (!found)
		vol->replay = (struct sieffs_name_hint){file.parent, hash, id, dest, slot};
	if (!rename_tree(vol, &file)) {
		vol->replay.child = 0;
		return 0;
	}
	if (found || !write)
		return 1;
	int r = dir_load(&it, dest);
	vol->replay.child = 0;
	if (r)
		return 0;
	/* On a full volume the entry takes the room every write leaves for a deletion. */
	vol->deleting = 1;
	r = st_write_record(vol, dest, it.rec, DIR_RECORD);
	vol->deleting = 0;
	if (r)
		return 0;
	rec_loc_t loc;
	return !st_locate(vol, dest, &loc) && loc.size == DIR_RECORD &&
	       !st_read_record(vol, &loc, 0, vol->scratch, DIR_RECORD) &&
	       !memcmp(it.rec, vol->scratch, DIR_RECORD);
}

/*
 * What a cut of power left of an operation of more records than one: entries (check_entries),
 * then records nothing leads to from the root, which no one could reach again or reclaim: a file
 * whose create, delete or truncation stopped. Counts them, and mends them with FIX. The firmware
 * finds these from its journal (J1). Mount resolves a supported stock rename first and
 * skips this check for unresolved journal operations. Marks live in the index,
 * which nothing moves until they are cleared.
 */
int obj_check(sieffs_volume_t *vol, int fix) {
	sieffs_hdr_t hdr;
	rec_loc_t loc;
	int n = 0, r, more, unsure = 0;
	uint32_t errors = vol->read_errors, list[25], nlist;
	vol->by_name = 1;
	if (obj_hdr_read(vol, ROOT_ID, &hdr))
		return 0;
	/* The files the firmware was writing take the size the firmware's next boot gives them, and
	 * keep the chain they have. */
	nlist = open_files(vol, list);
	for (uint32_t i = 0; i < nlist; i++) {
		if (list[i] < FIRST_ID || list[i] > ID_MAX || (list[i] & 1))
			continue;
		r = sync_size(vol, list[i], fix);
		if (r < 0)
			return r;
		n += r;
	}
	n += mark_reached(vol, &unsure, &hdr, NULL);
	/* What did not read cannot be told dead: nothing is mended or deleted. */
	if (vol->read_errors != errors) {
		st_unmark_all(vol);
		return 0;
	}
	if (n && fix) {
		/* Mended id by id, as writes move the index's slots; then marked again. */
		st_unmark_all(vol);
		for (uint32_t id = ROOT_ID; id <= ID_MAX; id += 2) {
			int ignored = 0;
			r = SIEFFS_OK;
			if (vol->read_errors != errors)
				break;
			if (obj_hdr_read(vol, id, &hdr))
				continue;
			if (mark_chain(vol, &hdr, &ignored)) {
				r = fix_link(vol, &hdr);
				if (!r)
					r = obj_hdr_read(vol, id, &hdr);
				if (!r && !is_dir(&hdr) && !listed(list, nlist, id) && mark_chain(vol, &hdr, &ignored))
					r = end_chain(vol, &hdr);
			}
			if (r >= 0 && is_dir(&hdr))
				r = check_entries(vol, &hdr, 1);
			if (r < 0) {
				st_unmark_all(vol);
				return r;
			}
		}
		st_unmark_all(vol);
		unsure = 0;
		(void)mark_reached(vol, &unsure, &hdr, NULL);
		if (vol->read_errors != errors)
			unsure = 1;
	}
	r = SIEFFS_OK;
	more = 0;
	unsigned detached = 0;
	const uint32_t *slots = mount_slots(vol);
	uint32_t count = slots ? vol->nrecords : vol->nslots;
	/* Even an incomplete directory walk must check for detached objects
	 * before fix_link() can make the early end permanent. */
	for (uint32_t i = 0; (!fix || !unsure) && i < count; i++) {
		uint32_t k = slots ? slots[i] : i;
		uint32_t id = index_id(vol->keys[k]);
		if (id == ID_NONE || id < FIRST_ID || (vol->vals[k] & REACHED))
			continue;
		/* An interrupted unlink can strand one object. Multiple independent
		 * headers suggest an incomplete directory or index. Preserve them. */
		if (!fix && !(id & 1) && !obj_hdr_read(vol, id, &hdr) && ++detached > 1)
			vol->readonly = 1;
		if (!unsure)
			more++;
	}
	n += more;
	/* Deleting moves no mark: the index shifts its values with their keys. */
	for (uint32_t id = FIRST_ID; more && fix && id <= ID_MAX && !r; id++)
		if (!st_marked(vol, id) && st_locate(vol, id, &loc) == SIEFFS_OK) {
			r = st_delete_record(vol, &loc);
			if (!r)
				more--;
		}
	st_unmark_all(vol);
	/* Mended, or nothing to mend: names are found by their entries alone. */
	if (!r && (fix || (!n && !unsure)))
		vol->by_name = 0;
	return r ? r : n;
}
