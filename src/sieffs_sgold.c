/* SPDX-License-Identifier: MIT */
/* SGOLD has the SGOLD2 block packing but a separate 16-bit object format.
 * See doc/sgold.md. Edits require an explicitly opted-in, clean volume. */
#include <string.h>
#include "sieffs_internal.h"

#define SG_ROOT 6u
#define SG_END 0xffffu
#define SG_DIRECTORY 128u

static uint16_t word(const uint8_t *p) {
	return (uint16_t)(p[0] | (uint32_t)p[1] << 8);
}

/* The final halfword covers the complete configuration, including the piece size. */
int sg_config(const sieffs_volume_t *v, uint32_t *chunk) {
	uint8_t b[16];
	rec_loc_t loc;
	int r = st_locate(v, 0, &loc);
	if (r)
		return r;
	if (loc.size != sizeof(b))
		return SIEFFS_ERR_INVAL;
	if ((r = st_read_record(v, &loc, 0, b, sizeof(b))))
		return r;
	uint16_t checksum = 0;
	for (unsigned i = 0; i < sizeof(b); i += 2)
		checksum ^= word(b + i);
	*chunk = word(b + 2);
	if (checksum || word(b) != 0x300 || (*chunk != 1024 && *chunk != 2048) ||
	    word(b + 4) != 32 || word(b + 6) != SG_DIRECTORY || word(b + 8) != 16 ||
	    word(b + 10) != 80 || word(b + 12) != 128)
		return SIEFFS_ERR_INVAL;
	return SIEFFS_OK;
}

static const uint16_t cp1252[] = {
	0x20ac, 0x81, 0x201a, 0x192, 0x201e, 0x2026, 0x2020, 0x2021,
	0x2c6, 0x2030, 0x160, 0x2039, 0x152, 0x8d, 0x17d, 0x8f,
	0x90, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014,
	0x2dc, 0x2122, 0x161, 0x203a, 0x153, 0x9d, 0x17e, 0x178
};

static int decode_name(sieffs_name_t *name, const uint8_t *bytes, uint32_t len) {
	const uint8_t *end = memchr(bytes, 0, len);
	if (!end)
		return SIEFFS_ERR_INVAL;
	len = (uint32_t)(end - bytes);
	if (len && bytes[0] == 0x1f) {
		int r = nm_from_utf8_n((const char *)bytes + 1, len - 1, name);
		if (r)
			return r;
	} else {
		if (len > SIEFFS_NAME_MAX)
			return SIEFFS_ERR_NAMETOOLONG;
		for (uint32_t i = 0; i < len; i++) {
			uint8_t c = bytes[i];
			name->units[i] = c >= 0x80 && c < 0xa0 ? cp1252[c - 0x80] : c;
		}
		name->len = (uint16_t)len;
	}
	return obj_valid_name(name) ? SIEFFS_OK : SIEFFS_ERR_INVAL;
}

static int header(const sieffs_volume_t *v, uint32_t id, sieffs_hdr_t *h, uint32_t *data) {
	uint8_t b[16 + 129];
	rec_loc_t loc;
	if (id < SG_ROOT || id > 0xfffc || (id & 1u))
		return SIEFFS_ERR_INVAL;
	int r = st_locate(v, id, &loc);
	if (r)
		return r;
	if (loc.size < 17 || loc.size > sizeof(b))
		return SIEFFS_ERR_INVAL;
	if ((r = st_read_record(v, &loc, 0, b, loc.size)))
		return r;
	if (word(b) != id || word(b + 12) != SG_END)
		return SIEFFS_ERR_INVAL;
	h->id = id;
	h->parent = word(b + 2);
	h->time = word(b + 4) | (uint32_t)word(b + 6) << 16;
	*data = word(b + 8);
	h->attr = word(b + 10);
	h->next = word(b + 14);
	h->size = 0;
	if (id != SG_ROOT)
		return decode_name(&h->name, b + 16, loc.size - 16);
	h->name.len = 0;
	return is_dir(h) && h->parent == SG_ROOT ? SIEFFS_OK : SIEFFS_ERR_INVAL;
}

static int part(const sieffs_volume_t *v, uint32_t prev, uint32_t id, uint32_t *data, uint32_t *next) {
	uint8_t b[16];
	rec_loc_t loc;
	if (id < SG_ROOT || id > 0xfffc || (id & 1u))
		return SIEFFS_ERR_INVAL;
	int r = st_locate(v, id, &loc);
	if (r)
		return r;
	if (loc.size < sizeof(b) || loc.size > 0x91)
		return SIEFFS_ERR_INVAL;
	if ((r = st_read_record(v, &loc, 0, b, sizeof(b))))
		return r;
	if (word(b) != id || word(b + 12) != prev)
		return SIEFFS_ERR_INVAL;
	*data = word(b + 8);
	*next = word(b + 14);
	return SIEFFS_OK;
}

static int measure(const sieffs_volume_t *v, sieffs_hdr_t *h, uint32_t data) {
	uint32_t prev = h->id, next = h->next;
	if (is_dir(h) || (data == SG_END && next == SG_END))
		return SIEFFS_OK;
	for (uint32_t n = 0; n < v->nrecords; n++) {
		rec_loc_t loc;
		if (data != prev + 1)
			return SIEFFS_ERR_INVAL;
		int r = st_locate(v, data, &loc);
		/* Empty files can have just their header and no live data record. */
		if (r == SIEFFS_ERR_NOENT && n == 0 && next == SG_END)
			return SIEFFS_OK;
		if (r)
			return r;
		if (loc.size > v->chunk_size || (next != SG_END && loc.size != v->chunk_size))
			return SIEFFS_ERR_INVAL;
		h->size += loc.size;
		if (next == SG_END)
			return SIEFFS_OK;
		uint32_t id = next;
		if ((r = part(v, prev, id, &data, &next)))
			return r;
		prev = id;
	}
	return SIEFFS_ERR_INVAL;
}

static void half(uint8_t *p, uint32_t n) {
	p[0] = (uint8_t)n;
	p[1] = (uint8_t)(n >> 8);
}

static void project(const sieffs_volume_t *v, uint32_t data, uint8_t *b) {
	if (v->replay.child && v->replay.data == data) {
		uint8_t *entry = b + 4 * v->replay.slot;
		half(entry, v->replay.child);
		half(entry + 2, v->replay.hash);
	}
}

static int dir_piece(sieffs_dir_t *dir, uint32_t prev, uint32_t data, uint32_t next) {
	rec_loc_t loc;
	int r = st_locate(dir->vol, data, &loc);
	if (r)
		return r;
	if (data != prev + 1 || loc.size != SG_DIRECTORY)
		return SIEFFS_ERR_INVAL;
	if ((r = st_read_record(dir->vol, &loc, 0, dir->entries, loc.size)))
		return r;
	project(dir->vol, data, dir->entries);
	dir->checkpoint = prev;
	dir->data_id = data;
	dir->next_part = next;
	dir->entry = 0;
	dir->records++;
	return SIEFFS_OK;
}

int sg_dir(sieffs_volume_t *v, const sieffs_hdr_t *h, uint32_t data, sieffs_dir_t *dir) {
	if (!is_dir(h))
		return SIEFFS_ERR_NOTDIR;
	dir->vol = v;
	dir->gen = v->gen;
	dir->id = h->id;
	dir->seen = v->changes;
	dir->incarnation = st_reader_tag(v, h->id, 1);
	dir->records = 0;
	int r = dir_piece(dir, h->id, data, h->next);
	dir->open = !r;
	return r;
}

static int child(sieffs_dir_t *dir, sieffs_hdr_t *h, uint32_t *data) {
	for (;;) {
		if (dir->entry == SG_DIRECTORY) {
			uint32_t id = dir->next_part, d, next;
			if (id == SG_END)
				return 0;
			if (dir->records >= dir->vol->nrecords)
				return SIEFFS_ERR_INVAL;
			int r = part(dir->vol, dir->checkpoint, id, &d, &next);
			if (r || (r = dir_piece(dir, id, d, next)))
				return r;
		}
		uint32_t id = word(dir->entries + dir->entry);
		dir->entry += 4;
		if (id == 0 || id == SG_END)
			continue;
		int r = header(dir->vol, id, h, data);
		if (r)
			return r;
		return h->parent == dir->id && id != dir->id ? 1 : SIEFFS_ERR_INVAL;
	}
}

int sg_readdir(sieffs_dir_t *dir, sieffs_dirent_t *entry) {
	sieffs_hdr_t h;
	uint32_t data;
	if (dir->incarnation != st_reader_tag(dir->vol, dir->id, 0))
		return SIEFFS_ERR_NOENT;
	if (dir->seen != dir->vol->changes) {
		/* A directory rewrite can move the record or append another
		 * piece. Keep the cursor but reload both links and entries. */
		uint32_t next, cursor = dir->entry;
		int r;
		if (dir->checkpoint == dir->id) {
			r = header(dir->vol, dir->id, &h, &data);
			if (r)
				return r;
			next = h.next;
		} else {
			uint32_t prev;
			r = sg_part_read(dir->vol, dir->checkpoint, &prev, &next);
			if (r)
				return r;
			data = dir->checkpoint + 1;
			if (next == ID_NONE)
				next = SG_END;
		}
		if ((r = dir_piece(dir, dir->checkpoint, data, next)))
			return r;
		dir->records--;
		dir->entry = cursor;
		dir->seen = dir->vol->changes;
	}
	int r = child(dir, &h, &data);
	if (r <= 0)
		return r;
	if ((r = measure(dir->vol, &h, data)))
		return r;
	nm_to_utf8(h.name.units, h.name.len, entry->name, sizeof(entry->name));
	entry->size = h.size;
	entry->attributes = h.attr;
	entry->is_dir = is_dir(&h);
	return 1;
}

static uint16_t fold(uint16_t c) {
	return c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c;
}

int sg_lookup(sieffs_volume_t *v, const char *path, sieffs_hdr_t *h, uint32_t *data) {
	if (!path)
		return SIEFFS_ERR_INVAL;
	for (uint32_t n = 0; path[n]; n++)
		if (n + 1 >= SIEFFS_PATH_MAX)
			return SIEFFS_ERR_NAMETOOLONG;
	int r = header(v, SG_ROOT, h, data);
	if (r)
		return r;
	for (unsigned depth = 0; ; depth++) {
		sieffs_name_t name;
		sieffs_dir_t dir;
		while (*path == '/')
			path++;
		if (!*path)
			return measure(v, h, *data);
		if (depth >= PATH_DEPTH)
			return SIEFFS_ERR_INVAL;
		const char *start = path;
		while (*path && *path != '/')
			path++;
		if ((r = nm_from_utf8_n(start, (uint32_t)(path - start), &name)))
			return r;
		if (!obj_valid_name(&name))
			return SIEFFS_ERR_INVAL;
		if ((r = sg_dir(v, h, *data, &dir)))
			return r;
		for (;;) {
			r = child(&dir, h, data);
			if (r <= 0)
				return r ? r : SIEFFS_ERR_NOENT;
			if (h->name.len != name.len)
				continue;
			uint32_t i = 0;
			while (i < name.len && fold(name.units[i]) == fold(h->name.units[i]))
				i++;
			if (i == name.len)
				break;
		}
	}
}

/* Read-only mounts retain the permissive reader for legacy padded parts
 * and CP1252 names whose UTF-8 encoding would not fit a new header. */
int sg_open(sieffs_volume_t *v, const char *path, int flags, sieffs_file_t *f) {
	sieffs_hdr_t h;
	uint32_t data;
	if (flags)
		return SIEFFS_ERR_ROFS;
	int r = sg_lookup(v, path, &h, &data);
	if (r)
		return r;
	if (is_dir(&h))
		return SIEFFS_ERR_ISDIR;
	*f = (sieffs_file_t){.vol = v, .id = h.id, .size = h.size, .attributes = h.attr,
		.gen = v->gen, .open = 1, .seen_ok = 1, .seen = v->changes,
		.incarnation = st_reader_tag(v, h.id, 1), .seen_data = data,
		.next = h.next, .walk_part = h.id, .pend_data = data, .hint.next_part = h.next};
	return SIEFFS_OK;
}

int sg_read(sieffs_file_t *f, uint8_t *out, uint32_t len) {
	if (f->pos >= f->size || !len)
		return 0;
	if (!out)
		return SIEFFS_ERR_INVAL;
	if (len > f->size - f->pos)
		len = f->size - f->pos;
	uint32_t chunk = f->vol->chunk_size;
	if ((f->pos >> f->vol->chunk_shift) < f->walk_piece) {
		f->walk_piece = 0;
		f->walk_part = f->id;
		f->pend_data = f->seen_data;
		f->hint.next_part = f->next;
	}
	for (uint32_t copied = 0; copied < len; ) {
		uint32_t n = (f->pos + copied) >> f->vol->chunk_shift;
		uint32_t off = (f->pos + copied) & (chunk - 1);
		int r;
		while (f->walk_piece < n) {
			uint32_t id = f->hint.next_part;
			r = part(f->vol, f->walk_part, id, &f->pend_data, &f->hint.next_part);
			if (r)
				return r;
			f->walk_part = id;
			f->walk_piece++;
		}
		rec_loc_t loc;
		if ((r = st_locate(f->vol, f->pend_data, &loc)))
			return r;
		uint32_t take = len - copied < chunk - off ? len - copied : chunk - off;
		if (off > loc.size || take > loc.size - off)
			return SIEFFS_ERR_INVAL;
		if ((r = st_read_record(f->vol, &loc, off, out + copied, take)))
			return r;
		copied += take;
	}
	f->pos += len;
	return (int)len;
}

/* Convert the compact links for the shared object writer. SGOLD stores no
 * length field, so an open must measure the entire file chain. */
int sg_hdr_read(const sieffs_volume_t *v, uint32_t id, sieffs_hdr_t *h) {
	uint32_t data;
	int r = header(v, id, h, &data);
	if (!r)
		r = measure(v, h, data);
	if (!r && h->next == SG_END)
		h->next = ID_NONE;
	return r;
}

int sg_part_read(const sieffs_volume_t *v, uint32_t id, uint32_t *prev, uint32_t *next) {
	/* Two final parts on the S66 have an extra NUL after their links.
	 * It belongs to the part, never to the file's data. */
	uint8_t b[17];
	rec_loc_t loc;
	int r = st_locate(v, id, &loc);
	if (r)
		return r;
	if (loc.size != 16 && loc.size != 17)
		return SIEFFS_ERR_INVAL;
	if ((r = st_read_record(v, &loc, 0, b, loc.size)))
		return r;
	if (loc.size == 17 && b[16] != 0)
		return SIEFFS_ERR_INVAL;
	*prev = word(b + 12);
	*next = word(b + 14) == SG_END ? ID_NONE : word(b + 14);
	return word(b) == id && word(b + 8) == id + 1 && *prev != SG_END ? SIEFFS_OK : SIEFFS_ERR_INVAL;
}

static void fields(uint8_t *b, uint32_t id, uint32_t parent, uint32_t time, uint16_t attr,
                   uint32_t prev, uint32_t next) {
	half(b, id);
	half(b + 2, parent);
	half(b + 4, time);
	half(b + 6, time >> 16);
	half(b + 8, id + 1);
	half(b + 10, attr);
	half(b + 12, prev);
	half(b + 14, next);
}

int sg_part_write(sieffs_volume_t *v, uint32_t id, uint32_t prev, uint32_t parent, uint16_t attr) {
	uint8_t b[17];
	uint32_t len = 16;
	if (parent) {
		fields(b, id, parent, v->time, attr, prev, SG_END);
	} else {
		/* Truncation only changes the final link. */
		rec_loc_t loc;
		int r = st_locate(v, id, &loc);
		if (r || (loc.size != 16 && loc.size != 17))
			return r ? r : SIEFFS_ERR_INVAL;
		len = loc.size;
		if ((r = st_read_record(v, &loc, 0, b, len)))
			return r;
		half(b + 14, SG_END);
	}
	return st_write_record(v, id, b, len);
}

int sg_equal(const uint16_t *units, uint32_t len, const sieffs_name_t *name) {
	if (len != name->len)
		return 0;
	for (uint32_t i = 0; i < len; i++)
		if (fold(units[i]) != fold(name->units[i]))
			return 0;
	return 1;
}

uint16_t sg_stored_hash(const uint8_t *name) {
	uint32_t sum = 0, prev = 0;
	while (*name) {
		uint32_t c = fold(*name++);
		sum += sieffs_hash_table[c & 63] ^ (c << (prev & 7));
		prev = c;
	}
	sum %= 64567;
	return sum ? (uint16_t)sum : 1;
}

/* Stock looks up the hash of the encoded bytes. Prefer CP1252 whenever
 * the complete name fits it, otherwise use a single UTF-8 prefix. */
static int cp_byte(uint16_t c) {
	if (c < 128 || (c >= 0xa0 && c <= 0xff))
		return c;
	for (unsigned i = 0; i < 32; i++)
		if (cp1252[i] == c && c >= 0xa0)
			return (int)i + 0x80;
	return -1;
}

/* Count the NUL in the result. Call with NULL to validate before create. */
int sg_encode(const sieffs_name_t *name, uint8_t *bytes) {
	if (name->len > 128)
		return SIEFFS_ERR_NAMETOOLONG;
	for (uint32_t i = 0; i < name->len; i++) {
		int b = cp_byte(name->units[i]);
		if (b < 0) {
			uint32_t n = 1;
			for (uint32_t k = 0; k < name->len; k++) {
				uint16_t c = name->units[k];
				if (c < 128)
					n++;
				else if (c < 2048 || (c >= 0xd800 && c < 0xe000))
					n += 2; /* each half of a valid pair contributes two bytes */
				else
					n += 3;
			}
			if (n > 128)
				return SIEFFS_ERR_NAMETOOLONG;
			if (bytes) {
				bytes[0] = 0x1f;
				nm_to_utf8(name->units, name->len, (char *)bytes + 1, 128);
			}
			return (int)n + 1;
		}
		if (bytes)
			bytes[i] = (uint8_t)b;
	}
	if (bytes)
		bytes[name->len] = 0;
	return name->len + 1;
}

int sg_hdr_write(sieffs_volume_t *v, const sieffs_hdr_t *h) {
	uint8_t b[145];
	uint32_t len = 0;
	rec_loc_t loc;
	int r = st_locate(v, h->id, &loc);
	if (!r) {
		/* Preserve the exact encoding of existing names on metadata and
		 * content changes, otherwise the directory hash would be wrong. */
		if (loc.size < 17 || loc.size > sizeof(b))
			return SIEFFS_ERR_INVAL;
		if ((r = st_read_record(v, &loc, 0, b, loc.size)))
			return r;
		sieffs_name_t old;
		if (h->id == SG_ROOT || (!decode_name(&old, b + 16, loc.size - 16) &&
		    nm_identical(&old, &h->name)))
			len = loc.size;
	} else if (r != SIEFFS_ERR_NOENT) {
		return r;
	}
	if (!len) {
		int n = sg_encode(&h->name, b + 16);
		if (n < 0)
			return n;
		len = 16 + (uint32_t)n;
	}
	fields(b, h->id, h->parent, h->time, h->attr, SG_END, h->next);
	return st_write_record(v, h->id, b, len);
}

/* Obtain the hash from the actual name in the record. This also handles
 * an existing CP1252 name being moved into another directory. */
static int hash_of(const sieffs_volume_t *v, uint32_t id, uint16_t *hash) {
	rec_loc_t loc;
	uint8_t b[129];
	int r = st_locate(v, id, &loc);
	if (r)
		return r;
	if (loc.size < 17 || loc.size > sizeof(b) + 16)
		return SIEFFS_ERR_INVAL;
	if ((r = st_read_record(v, &loc, 16, b, loc.size - 16)))
		return r;
	if (!memchr(b, 0, loc.size - 16))
		return SIEFFS_ERR_INVAL;
	*hash = sg_stored_hash(b);
	return SIEFFS_OK;
}

/* Return a matching child, or find room for a new entry. Without NAME
 * and SPOT this is a directory emptiness check. Always verify the parent. */
int sg_find(const sieffs_volume_t *v, uint32_t parent, uint32_t next, const sieffs_name_t *name,
            uint32_t *data_id, uint32_t *slot, sieffs_hdr_t *h, dir_spot_t *spot) {
	uint32_t id = parent;
	if (spot)
		*spot = (dir_spot_t){.free_data = ID_NONE, .reuse_data = ID_NONE};
	for (uint32_t n = 0; n < v->nrecords; n++) {
		rec_loc_t loc;
		uint8_t b[SG_DIRECTORY];
		int r = st_locate(v, id + 1, &loc);
		if (r || loc.size != sizeof(b))
			return SIEFFS_ERR_IO;
		if ((r = st_read_record(v, &loc, 0, b, sizeof(b))))
			return r;
		project(v, id + 1, b);
		for (uint32_t k = 0; k < DIR_ENTRIES; k++) {
			uint32_t cid = word(b + 4 * k);
			if (!cid || cid == SG_END) {
				/* A projection must not cover up a partially cleared slot
				 * before tree() has a chance to validate it. */
				if (spot && spot->free_data == ID_NONE && word(b + 4 * k + 2) == cid) {
					spot->free_data = id + 1;
					spot->free_slot = k;
				}
				continue;
			}
			if (!name) {
				if (!spot)
					return 0;
				continue;
			}
			uint32_t data;
			if ((r = header(v, cid, h, &data)))
				return r == SIEFFS_ERR_NOENT ? SIEFFS_ERR_IO : r;
			if (h->parent != parent || cid == parent)
				return SIEFFS_ERR_INVAL;
			if (!sg_equal(h->name.units, h->name.len, name))
				continue;
			if ((r = measure(v, h, data)))
				return r;
			if (h->next == SG_END)
				h->next = ID_NONE;
			*data_id = id + 1;
			*slot = k;
			return 1;
		}
		if (next == ID_NONE) {
			if (spot) {
				spot->whole = 1;
				spot->last = id;
			}
			return !name && !spot;
		}
		uint32_t prev = id;
		id = next;
		uint32_t actual;
		if ((r = sg_part_read(v, id, &actual, &next)) || actual != prev)
			return r ? r : SIEFFS_ERR_INVAL;
	}
	return SIEFFS_ERR_INVAL;
}

int sg_entry(sieffs_volume_t *v, uint32_t data, uint32_t slot, uint32_t id, const sieffs_name_t *name) {
	rec_loc_t loc;
	uint8_t b[SG_DIRECTORY];
	uint16_t hash = 0;
	int r = st_locate(v, data, &loc);
	if (r || loc.size != sizeof(b) || slot >= DIR_ENTRIES)
		return r ? r : SIEFFS_ERR_INVAL;
	if ((r = st_read_record(v, &loc, 0, b, sizeof(b))))
		return r;
	uint8_t *e = b + slot * 4;
	if (name) {
		if (word(e) && word(e) != SG_END && word(e) != id)
			return SIEFFS_ERR_EXIST;
		if ((r = hash_of(v, id, &hash)))
			return r;
	}
	half(e, id);
	half(e + 2, hash);
	/* Replace the entire record, including when reusing a cleared slot.
	 * No partially programmed id/hash pair can become visible. */
	return st_write_record(v, data, b, sizeof(b));
}

static int extend(sieffs_volume_t *v, uint32_t parent, uint32_t last, uint32_t child_id, uint32_t *data) {
	uint8_t b[SG_DIRECTORY];
	uint16_t hash;
	sieffs_hdr_t dir;
	int r = sg_hdr_read(v, parent, &dir);
	if (r || (child_id && (r = hash_of(v, child_id, &hash))))
		return r;
	uint32_t id = obj_new_id(v);
	if (id == ID_NONE)
		return SIEFFS_ERR_NOSPC;
	memset(b, 0xff, sizeof(b));
	if (child_id) {
		half(b, child_id);
		half(b + 2, hash);
	} else if (data) {
		*data = id + 1;
	} else {
		return SIEFFS_ERR_INVAL;
	}
	if ((r = st_write_record(v, id + 1, b, sizeof(b))) ||
	    (r = sg_part_write(v, id, last, dir.parent, dir.attr)))
		return r;
	rec_loc_t loc;
	if ((r = st_locate(v, last, &loc)))
		return r;
	half(b, id);
	return st_patch_record(v, &loc, 14, b, 2);
}

int sg_extend(sieffs_volume_t *v, uint32_t parent, uint32_t last, uint32_t child_id) {
	return extend(v, parent, last, child_id, NULL);
}

int sg_format(sieffs_volume_t *v) {
	uint8_t b[SG_DIRECTORY];
	uint16_t config[] = {0x300, (uint16_t)v->chunk_size, 32, SG_DIRECTORY, 16, 80, 128};
	uint16_t check = 0;
	for (uint32_t i = 0; i < 7; ++i) {
		half(b + 2 * i, config[i]);
		check ^= config[i];
	}
	half(b + 14, check);
	int r = st_write_record(v, 0, b, 16);
	memset(b, 0xff, sizeof(b));
	if (r || (r = st_write_record(v, 1, b, 80)) || (r = st_write_record(v, SG_ROOT + 1, b, sizeof(b))))
		return r;
	sieffs_hdr_t root = {.id = SG_ROOT, .parent = SG_ROOT, .attr = 0x8010, .time = v->time,
	                     .next = ID_NONE, .name = {.len = 1, .units = {'\\'}}};
	return sg_hdr_write(v, &root);
}

/* Zero for idle, a header ID for an active rename, ID_NONE for an
 * unknown or torn operation. The suffix must be entirely erased. */
static uint32_t journal(const sieffs_volume_t *v, uint32_t *offset) {
	uint8_t b[80];
	rec_loc_t loc;
	if (st_locate(v, 1, &loc) || loc.size != sizeof(b) ||
	    st_read_record(v, &loc, 0, b, sizeof(b)))
		return ID_NONE;
	uint32_t i = 0, id = 0;
	while (i < sizeof(b) && !b[i])
		i += 4;
	if (i == sizeof(b))
		return ID_NONE;
	if (offset)
		*offset = i;
	if (b[i] == 0x55 && b[i + 1] == 0x0b) {
		id = word(b + i + 2);
		if (id < 8 || id > 0xfffc || (id & 1))
			return ID_NONE;
		i += 4;
	}
	for (; i < sizeof(b); i++)
		if (b[i] != 0xff)
			return ID_NONE;
	return id;
}

/* Stock SGOLD operation 0x0b restores a missing link using the current
 * header. Unlink before changing it: stock will not remove a stale link
 * in another parent or refresh the old hash in the same directory. */
int sg_rename(sieffs_volume_t *v, const sieffs_hdr_t *target, uint32_t source, uint32_t index,
              const dir_spot_t *spot) {
	uint32_t off, data = source, slot = index;
	rec_loc_t loc;
	uint8_t op[] = {0xff, 0x0b, 0, 0};
	uint8_t state = 0x55;
	int r = sg_encode(&target->name, NULL);
	if (r < 0)
		return r;
	if (journal(v, &off)) {
		v->readonly = 1;
		return SIEFFS_ERR_IO;
	}
	/* Reserve space while the source still has a valid entry. */
	if (spot) {
		data = spot->free_data;
		slot = spot->free_slot;
		if (data == ID_NONE) {
			if (!spot->whole)
				return SIEFFS_ERR_IO;
			if ((r = extend(v, target->parent, spot->last, 0, &data)))
				goto failed;
			slot = 0;
		}
	}
	if ((r = st_locate(v, 1, &loc)))
		goto failed;
	half(op + 2, target->id);
	if ((r = st_patch_record(v, &loc, off, op, sizeof(op))) ||
	    (r = st_patch_record(v, &loc, off, &state, 1)) ||
	    (r = sg_entry(v, source, index, 0, NULL)) ||
	    (r = sg_hdr_write(v, target)))
		goto failed;
	r = sg_entry(v, data, slot, target->id, &target->name);
	if (r)
		goto failed;
	if (off == 76) {
		uint8_t erased[80];
		memset(erased, 0xff, sizeof(erased));
		r = st_write_record(v, 1, erased, sizeof(erased));
	} else if (!(r = st_locate(v, 1, &loc))) {
		/* GC may have moved the journal since preparation. */
		state = 0;
		r = st_patch_record(v, &loc, off, &state, 1);
	}
	if (!r)
		return 0;
failed:
	v->readonly = 1;
	return r;
}

/* Schedule headers in a bitset, without recursion or allocating a second
 * record index. Every header and piece must have exactly one owner. */
static int tree(sieffs_volume_t *v) {
	uint8_t *pending = v->scratch;
	uint32_t first = 0;
	memset(pending, 0, 4096);
	pending[0] = 1u << (SG_ROOT / 2);
	if (!st_mark(v, 0) || !st_mark(v, 1) || !st_mark(v, SG_ROOT))
		return 0;
	while (first < 4096) {
		if (!pending[first]) {
			first++;
			continue;
		}
		uint32_t bit = st_top_bit(pending[first]);
		pending[first] &= ~(1u << bit);
		uint32_t id = first * 16 + 2 * bit, data;
		sieffs_hdr_t h;
		if (header(v, id, &h, &data) || data != id + 1)
			return 0;
		uint32_t next = h.next == SG_END ? ID_NONE : h.next;
		uint32_t initial = next;
		for (;;) {
			rec_loc_t loc;
			int r = st_locate(v, id + 1, &loc);
			if (r == SIEFFS_ERR_NOENT && !is_dir(&h) && id == h.id && next == ID_NONE)
				break;
			if (r || !st_mark(v, id + 1))
				return 0;
			if (is_dir(&h)) {
				uint8_t b[SG_DIRECTORY];
				if (loc.size != sizeof(b) || st_read_record(v, &loc, 0, b, sizeof(b)))
					return 0;
				project(v, id + 1, b);
				for (uint32_t k = 0; k < DIR_ENTRIES; k++) {
					uint32_t cid = word(b + k * 4), hash = word(b + k * 4 + 2);
					if ((!cid || cid == SG_END) && cid == hash)
						continue;
					uint16_t actual;
					sieffs_hdr_t child;
					uint32_t d, slot;
					if (cid < 8 || cid > 0xfffc || (cid & 1) || !st_mark(v, cid) ||
					    hash_of(v, cid, &actual) || actual != hash ||
					    header(v, cid, &child, &d) || child.parent != h.id)
						return 0;
					/* The first occurrence of the name must be this slot. */
					sieffs_hdr_t found;
					if (sg_find(v, h.id, initial, &child.name, &d, &slot, &found, NULL) != 1 ||
					    d != id + 1 || slot != k)
						return 0;
					pending[cid / 16] |= 1u << ((cid / 2) & 7);
					if (cid / 16 < first)
						first = cid / 16;
				}
			} else if (loc.size > v->chunk_size || (next != ID_NONE && loc.size != v->chunk_size)) {
				return 0;
			}
			if (next == ID_NONE)
				break;
			uint32_t prev = id, actual;
			id = next;
			if (id < 8 || id > 0xfffc || (id & 1) || !st_mark(v, id) ||
			    sg_part_read(v, id, &actual, &next) || prev != actual)
				return 0;
		}
	}
	for (uint32_t k = 0; k < v->nslots; k++)
		if (v->keys[k] != ID_NONE && !(v->vals[k] & REACHED))
			return 0;
	return 1;
}

int sg_check(sieffs_volume_t *v) {
	int ok = !journal(v, NULL) && tree(v);
	st_unmark_all(v);
	return ok;
}

/* Mirror stock's active rename in RAM only. Keep the view only if it
 * accounts for every live record exactly once, including descendants. */
void sg_project(sieffs_volume_t *v) {
	uint32_t id = journal(v, NULL);
	if (!id || id == ID_NONE)
		return;
	sieffs_hdr_t file, parent, found;
	uint32_t data, slot;
	uint16_t hash;
	dir_spot_t spot;
	if (sg_hdr_read(v, id, &file) || sg_hdr_read(v, file.parent, &parent) ||
	    !is_dir(&parent) || hash_of(v, id, &hash) ||
	    sg_find(v, parent.id, parent.next, &file.name, &data, &slot, &found, &spot) ||
	    spot.free_data == ID_NONE)
		return;
	v->replay = (struct sieffs_name_hint){parent.id, hash, id, spot.free_data, spot.free_slot};
	if (!tree(v) || v->read_errors)
		v->replay.child = 0;
	st_unmark_all(v);
}
