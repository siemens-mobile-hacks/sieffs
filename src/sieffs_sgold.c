/* SPDX-License-Identifier: MIT */
/* SGOLD has the SGOLD2 block packing but a separate 16-bit object format.
 * See doc/sgold.md. Edits require an explicitly opted-in volume that is clean, or that the mount
 * could mend (sg_recover()). */
#include <string.h>
#include "sieffs_internal.h"

#define SG_ROOT 6u
#define SG_END 0xffffu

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
	return obj_readable_name(name) ? SIEFFS_OK : SIEFFS_ERR_INVAL;
}

/* The next of a header or a part, with the link a cut of power tore as it was to be. */
static uint32_t link_of(const sieffs_volume_t *v, uint32_t id, uint32_t next) {
	return v->torn_holder && v->torn_holder == id ? v->torn_part : next;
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
	h->next = link_of(v, id, word(b + 14));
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
	*next = link_of(v, id, word(b + 14));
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
		/* The last piece can be empty, without a record: an empty file's, or after whole ones. */
		if (r == SIEFFS_ERR_NOENT && next == SG_END)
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

/* No name has the hash 0. Clearing an entry in place clears its hash first, so a cut leaves this. */
static int half_cleared(uint32_t id, uint32_t hash) {
	return id && id != SG_END && !hash;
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
		uint32_t id = word(dir->entries + dir->entry), hash = word(dir->entries + dir->entry + 2);
		dir->entry += 4;
		if (id == 0 || id == SG_END || half_cleared(id, hash))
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
	/* A file that is not whole is listed with what there is before the damage: the ones after it
	 * would be hidden. */
	r = measure(dir->vol, &h, data);
	if (r && r != SIEFFS_ERR_NOENT && r != SIEFFS_ERR_INVAL)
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
		if (!obj_readable_name(&name))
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
	uint32_t link = link_of(v, id, word(b + 14));
	*next = link == SG_END ? ID_NONE : link;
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

/* The header's record in B, and its length or an error. */
static int header_image(const sieffs_volume_t *v, const sieffs_hdr_t *h, uint8_t b[145]) {
	uint32_t len = 0;
	rec_loc_t loc;
	int r = st_locate(v, h->id, &loc);
	if (!r) {
		/* Preserve the exact encoding of existing names on metadata and
		 * content changes, otherwise the directory hash would be wrong. */
		if (loc.size < 17 || loc.size > 145)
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
	return (int)len;
}

int sg_hdr_write(sieffs_volume_t *v, const sieffs_hdr_t *h) {
	uint8_t b[145];
	int len = header_image(v, h, b);
	return len < 0 ? len : st_write_record(v, h->id, b, (uint32_t)len);
}

/* What sg_hdr_write() writes, for st_reserve(). A header that does not read is taken for the
 * largest: its write fails with the error. */
uint32_t sg_hdr_size(const sieffs_volume_t *v, const sieffs_hdr_t *h) {
	uint8_t b[145];
	int len = header_image(v, h, b);
	return len < 0 ? sizeof(b) : (uint32_t)len;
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
			if (half_cleared(cid, word(b + 4 * k + 2)))
				continue;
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

/* Clears an entry where it is, for a deletion with no room for a new record. A cut that leaves the
 * hash cleared and the id not is mended by the mount (tree()). */
int sg_clear_entry(sieffs_volume_t *v, uint32_t data, uint32_t slot) {
	static const uint8_t zero[2] = {0};
	rec_loc_t loc;
	int r = st_locate(v, data, &loc);
	if (r || loc.size != SG_DIRECTORY || slot >= DIR_ENTRIES)
		return r ? r : SIEFFS_ERR_INVAL;
	r = st_patch_record(v, &loc, 4 * slot + 2, zero, 2);
	return r ? r : st_patch_record(v, &loc, 4 * slot, zero, 2);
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

/* The first entry of the journal not completed. A move is prepared as FF 0B idLo idHi and then
 * published by its state 55: until then nothing has changed, however much of the entry is there.
 * A cut can stop the programs of the state half way, to 55 and from there to 0. What follows the
 * entry must be erased. Of stock's operations a write (05) is known (write_undone()). */
typedef enum { JOURNAL_BAD, JOURNAL_IDLE, JOURNAL_PREPARED, JOURNAL_ACTIVE, JOURNAL_WRITE } journal_t;

static journal_t journal(const sieffs_volume_t *v, uint32_t *offset, uint32_t *id) {
	uint8_t b[80];
	rec_loc_t loc;
	if (st_locate(v, 1, &loc) || loc.size != sizeof(b) ||
	    st_read_record(v, &loc, 0, b, sizeof(b)))
		return JOURNAL_BAD;
	uint32_t i = 0;
	while (i < sizeof(b) && !b[i])
		i += 4;
	if (i == sizeof(b))
		return JOURNAL_BAD;
	*offset = i;
	for (uint32_t k = i + 4; k < sizeof(b); k++)
		if (b[k] != 0xff)
			return JOURNAL_BAD;
	*id = word(b + i + 2);
	if (b[i] == 0xff) {
		if (b[i + 1] == 0xff && *id == 0xffff)
			return JOURNAL_IDLE;
		return (b[i + 1] & 0x0b) == 0x0b ? JOURNAL_PREPARED : JOURNAL_BAD;
	}
	if (b[i + 1] == 0x0b && !*id)
		return JOURNAL_PREPARED;   /* journal_drop() stopped half way */
	if (b[i] == 0x55 && b[i + 1] == 0x05 && *id >= 8 && *id <= 0xfffc && !(*id & 1))
		return JOURNAL_WRITE;
	if (((b[i] & 0x55) != 0x55 && (b[i] & ~0x55u)) || b[i + 1] != 0x0b ||
	    *id < 8 || *id > 0xfffc || (*id & 1))
		return JOURNAL_BAD;
	return JOURNAL_ACTIVE;
}

/* Marks the entry completed. The last one is not: stock writes the record anew. */
static int journal_end(sieffs_volume_t *v, uint32_t offset) {
	static const uint8_t done = 0;
	uint8_t erased[80];
	rec_loc_t loc;
	int r;
	if (offset != 76) {
		/* GC may have moved the journal since the entry was read. */
		r = st_locate(v, 1, &loc);
		return r ? r : st_patch_record(v, &loc, offset, &done, 1);
	}
	memset(erased, 0xff, sizeof(erased));
	return st_write_record(v, 1, erased, sizeof(erased));
}

/* Closes an entry that was never published. The bits of its id may be programmed in part, and with
 * a state stopped on the way to 0 it could read as another move: the id becomes 0 first, which no
 * move has. */
static int journal_drop(sieffs_volume_t *v, uint32_t offset) {
	static const uint8_t none[] = {0xff, 0x0b, 0, 0};
	uint8_t state;
	rec_loc_t loc;
	int r = st_locate(v, 1, &loc);
	if (!r)
		r = st_read_record(v, &loc, offset, &state, 1);
	if (!r && state == 0xff)
		r = st_patch_record(v, &loc, offset, none, sizeof(none));
	return r ? r : journal_end(v, offset);
}

/* Stock SGOLD operation 0x0b restores a missing link using the current
 * header. Unlink before changing it: stock will not remove a stale link
 * in another parent or refresh the old hash in the same directory. */
int sg_rename(sieffs_volume_t *v, const sieffs_hdr_t *target, uint32_t source, uint32_t index,
              const dir_spot_t *spot) {
	uint32_t off, id, data = source, slot = index, n = 0;
	rec_need_t need[ST_RESERVE_MAX];
	rec_loc_t loc;
	uint8_t op[] = {0xff, 0x0b, 0, 0};
	uint8_t state = 0x55;
	int r = sg_encode(&target->name, NULL);
	if (r < 0)
		return r;
	if (journal(v, &off, &id) != JOURNAL_IDLE) {
		v->readonly = 1;
		return SIEFFS_ERR_IO;
	}
	/* Place every record while nothing has changed: a write refused for want of room after the
	 * journal began would leave the volume read only. */
	if (spot) {
		data = spot->free_data;
		slot = spot->free_slot;
		if (data == ID_NONE) {
			if (!spot->whole)
				return SIEFFS_ERR_IO;
			data = NEED_NEW_DATA;
			need[n++] = (rec_need_t){NEED_NEW_DATA, SG_DIRECTORY};
			need[n++] = (rec_need_t){NEED_NEW_PART, 16};
		}
	}
	need[n++] = (rec_need_t){source, SG_DIRECTORY};
	need[n++] = (rec_need_t){target->id, sg_hdr_size(v, target)};
	need[n++] = (rec_need_t){data, SG_DIRECTORY};
	if (off == 76)
		need[n++] = (rec_need_t){1, 80};
	if ((r = st_reserve(v, need, n)))
		return r;
	if (data == NEED_NEW_DATA) {
		r = extend(v, target->parent, spot->last, 0, &data);
		if (r == SIEFFS_ERR_NOSPC)
			return r;   /* no id left: nothing is written */
		if (r)
			goto failed;
		slot = 0;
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
	if (!r)
		r = journal_end(v, off);
	if (!r)
		return 0;
failed:
	v->readonly = 1;
	return r;
}

/* What a mount found to mend. */
typedef struct plan {
	journal_t journal;
	uint32_t offset;   /* of the journal's entry */
	int unreached;     /* records nothing leads to */
} plan_t;

/* Marks what the root leads to. Schedule headers in a bitset, without recursion or allocating a
 * second record index. Every header and piece must have exactly one owner. */
static int tree(sieffs_volume_t *v) {
	uint8_t *pending = v->scratch;
	uint32_t first = 0;
	v->torn_data = 0;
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
			if (r == SIEFFS_ERR_NOENT && !is_dir(&h) && next == ID_NONE)
				loc.size = 0;
			else if (r || !st_mark(v, id + 1))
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
					if (half_cleared(cid, hash)) {
						if (v->torn_data)
							return 0;
						v->torn_data = (uint16_t)(id + 1);
						v->torn_slot = (uint8_t)k;
						continue;
					}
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
	return 1;
}

/* The object a part belongs to is a directory, or can't be told. */
static int of_directory(const sieffs_volume_t *v, uint32_t id) {
	for (uint32_t n = 0; n < v->nrecords; n++) {
		sieffs_hdr_t h;
		uint32_t data, next;
		if (!header(v, id, &h, &data))
			return is_dir(&h);
		if (sg_part_read(v, id, &id, &next))
			break;
	}
	return 1;
}

static int lost_header(const sieffs_volume_t *v, uint32_t k, sieffs_hdr_t *h, uint32_t *data) {
	uint32_t id = index_id(v->keys[k]);
	return id != ID_NONE && id >= 8 && !(id & 1) && !(v->vals[k] & REACHED) && !header(v, id, h, data);
}

/*
 * The stock leaves what a cut of power stopped for ever, so a volume it used can hold several
 * files no directory lists. One operation leaves one at most: more are marked as reached, which
 * keeps them. Returns 0 when one is not whole, or when a directory lost its tail, whose files
 * they then are.
 */
static int keep_lost(sieffs_volume_t *v) {
	sieffs_hdr_t h;
	uint32_t data, prev, next;
	int headers = 0;
	for (uint32_t k = 0; k < v->nslots; k++)
		headers += lost_header(v, k, &h, &data);
	if (headers < 2)
		return 1;
	for (uint32_t k = 0; k < v->nslots; k++) {
		if (!lost_header(v, k, &h, &data))
			continue;
		next = h.next == SG_END ? ID_NONE : h.next;
		if (data != h.id + 1 ||
		    (is_dir(&h) ? sg_find(v, h.id, next, NULL, NULL, NULL, NULL, NULL) != 1 : measure(v, &h, data)))
			return 0;
		(void)st_mark(v, h.id);
		if (!st_mark(v, data) && (is_dir(&h) || h.size))
			return 0;
		while (next != ID_NONE) {
			uint32_t id = next;
			if (sg_part_read(v, id, &prev, &next) || !st_mark(v, id) ||
			    (!st_mark(v, id + 1) && next != ID_NONE))
				return 0;
		}
	}
	for (uint32_t k = 0; k < v->nslots; k++) {
		uint32_t id = index_id(v->keys[k]);
		if (id == ID_NONE || id < 8 || (id & 1) || (v->vals[k] & REACHED))
			continue;
		if (sg_part_read(v, id, &prev, &next) || (st_marked(v, prev) && of_directory(v, prev)))
			return 0;
	}
	return 1;
}

static int walk(sieffs_volume_t *v) {
	return tree(v) && keep_lost(v);
}

/*
 * A link is patched from erased to a new part that is there already, and a cut can leave it with
 * more bits than the part's id. When a single link of the volume leads nowhere, and a single part
 * both fits its bits and names its holder, the link is taken for that one.
 */
static int torn_link(sieffs_volume_t *v) {
	uint32_t holder = 0, link = 0, found = 0;
	for (uint32_t k = 0; k < v->nslots; k++) {
		uint32_t id = index_id(v->keys[k]), data, next, prev;
		sieffs_hdr_t h;
		if (id == ID_NONE || id < SG_ROOT || (id & 1))
			continue;
		if (!header(v, id, &h, &data))
			next = h.next == SG_END ? ID_NONE : h.next;
		else if (sg_part_read(v, id, &prev, &next))
			return 0;
		if (next == ID_NONE || (!part(v, id, next, &data, &prev)))
			continue;
		if (holder)
			return 0;
		holder = id;
		link = next;
	}
	for (uint32_t k = 0; holder && k < v->nslots; k++) {
		uint32_t id = index_id(v->keys[k]), prev, next;
		if (id == ID_NONE || id < 8 || (id & 1) || (link & id) != id ||
		    sg_part_read(v, id, &prev, &next) || prev != holder)
			continue;
		if (found)
			return 0;
		found = id;
	}
	if (!found || v->read_errors)
		return 0;
	v->torn_holder = (uint16_t)holder;
	v->torn_part = (uint16_t)found;
	return 1;
}

/*
 * A truncation ends the chain first (sg_shrink()) and an append links its part last: a cut in
 * between leaves whole parts whose first names a file's last whole piece as the one before it.
 * With that link back, the file is as it was before the truncation or is after the append.
 */
static int detached_tail(sieffs_volume_t *v) {
	uint32_t holder = 0, found = 0;
	for (uint32_t k = 0; k < v->nslots; k++) {
		uint32_t id = index_id(v->keys[k]), data, prev, next;
		sieffs_hdr_t h;
		rec_loc_t loc;
		if (id == ID_NONE || id < 8 || (id & 1) || (v->vals[k] & REACHED))
			continue;
		if (!header(v, id, &h, &data) || sg_part_read(v, id, &prev, &next))
			return 0;
		if (!st_index_get(v, prev, &loc) || !st_marked(v, prev))
			continue;
		if (found)
			return 0;
		found = id;
		holder = prev;
		if (!header(v, holder, &h, &data))
			next = is_dir(&h) ? 0 : h.next == SG_END ? ID_NONE : h.next;
		else if (sg_part_read(v, holder, &prev, &next))
			return 0;
		if (next != ID_NONE || st_locate(v, holder + 1, &loc) || loc.size != v->chunk_size)
			return 0;
	}
	if (!found || v->read_errors)
		return 0;
	v->torn_holder = (uint16_t)holder;
	v->torn_part = (uint16_t)found;
	return 1;
}

/* Counts the records nothing leads to, or -1 when no interrupted operation leaves them. A create,
 * a delete, an append and a truncation leave data and parts, and of all headers one at most: a
 * file's with its whole chain, or an empty directory's. */
static int unreached(sieffs_volume_t *v) {
	int n = 0, headers = 0;
	for (uint32_t k = 0; k < v->nslots; k++) {
		uint32_t id = index_id(v->keys[k]), data, prev, next;
		sieffs_hdr_t h;
		if (id == ID_NONE || (v->vals[k] & REACHED))
			continue;
		if (id < 8)
			return -1;
		n++;
		if (id & 1) {
			rec_loc_t loc;
			if (st_locate(v, id, &loc) || loc.size > v->chunk_size)
				return -1;
		} else if (!header(v, id, &h, &data)) {
			if (headers++ || data != id + 1)
				return -1;
			next = h.next == SG_END ? ID_NONE : h.next;
			if (is_dir(&h) ? sg_find(v, id, next, NULL, NULL, NULL, NULL, NULL) != 1 : measure(v, &h, data))
				return -1;
		} else if (sg_part_read(v, id, &prev, &next)) {
			return -1;
		}
	}
	return n;
}

/* An active move is completed from the header as it is, as stock does: its entry goes to a free
 * slot of the parent the header names, unless it is there already. The entry is only shown until
 * it is written (project()). */
static int find_moved(sieffs_volume_t *v, uint32_t id) {
	sieffs_hdr_t file, parent, found;
	uint32_t data, slot;
	uint16_t hash;
	dir_spot_t spot;
	if (sg_hdr_read(v, id, &file) || sg_hdr_read(v, file.parent, &parent) ||
	    !is_dir(&parent) || hash_of(v, id, &hash))
		return 0;
	int r = sg_find(v, parent.id, parent.next, &file.name, &data, &slot, &found, &spot);
	if (r)
		return r == 1 && found.id == id;
	if (spot.free_data == ID_NONE)
		return 0;
	v->replay = (struct sieffs_name_hint){parent.id, hash, id, spot.free_data, spot.free_slot};
	return 1;
}

/* Stock's write of a file, SGOLD2's op 11 in 16 bits (obj_undo_write()): record 2 names the first
 * new part or the header's copy at +6, and its last byte is FF until all is written. Before that
 * nothing leads to the new pieces, and the file is whole without them. */
static int write_undone(sieffs_volume_t *v, uint32_t id) {
	uint8_t b[12];
	rec_loc_t loc;
	if (!st_marked(v, id))
		return 0;
	if (!st_index_get(v, 2, &loc))
		return 1;   /* the operation had begun to end */
	if (st_locate(v, 2, &loc) || loc.size != sizeof(b) || st_read_record(v, &loc, 0, b, sizeof(b)))
		return 0;
	uint32_t node = word(b + 6);
	if (b[11] != 0xff || node < 8 || node > 0xfffc || (node & 1) || st_marked(v, node))
		return 0;
	return st_mark(v, 2);
}

/* What there is to mend, 0 for a clean volume, or -1 when it is not what one interrupted operation
 * leaves. Writes nothing. Leaves what is reached marked, and in v->replay and v->torn_holder what
 * the volume is read with until it is mended. */
static int survey(sieffs_volume_t *v, plan_t *p) {
	uint32_t id;
	*p = (plan_t){0};
	v->replay.child = 0;
	v->torn_holder = 0;
	st_unmark_all(v);
	p->journal = journal(v, &p->offset, &id);
	if (p->journal == JOURNAL_BAD || (p->journal == JOURNAL_ACTIVE && !find_moved(v, id)))
		return -1;
	if (!walk(v)) {
		st_unmark_all(v);
		if (p->journal != JOURNAL_IDLE || v->read_errors || !torn_link(v) || !walk(v))
			return -1;
	}
	if (p->journal == JOURNAL_WRITE && !write_undone(v, id))
		return -1;
	p->unreached = unreached(v);
	if (p->unreached > 0 && p->journal == JOURNAL_IDLE && !v->torn_holder && detached_tail(v)) {
		st_unmark_all(v);
		if (walk(v) && !unreached(v)) {
			p->unreached = 0;
		} else {
			/* Part of the tail is gone already: so is the rest. */
			v->torn_holder = 0;
			st_unmark_all(v);
			if (!walk(v))
				return -1;
		}
	}
	if (p->unreached < 0 || v->read_errors)
		return -1;
	return p->unreached + (p->journal != JOURNAL_IDLE) + (v->torn_holder != 0) + (v->torn_data != 0);
}

/* Deletes the records a survey left unmarked. */
static int drop_unreached(sieffs_volume_t *v) {
	int r = 0;
	for (uint32_t id = 8; !r && id <= ID_MAX; id++) {
		rec_loc_t loc;
		if (st_index_get(v, id, &loc) && !st_marked(v, id) && !(r = st_locate(v, id, &loc)))
			r = st_delete_record(v, &loc);
	}
	return r;
}

/* Every step is a record written whole, a deletion or a patch, and leaves a volume this mends as
 * well: a cut in it costs nothing. What needs room can take the room every write leaves for a
 * deletion. */
static int mend(sieffs_volume_t *v) {
	plan_t p;
	rec_loc_t loc;
	int r;
	if (v->repairs) {
		st_finish_move(v);
		if ((r = st_scan(v, 1)))
			return r;
	}
	/* Format the block first, and finish the reclaim when nothing unreached is left to move. */
	uint16_t resume = v->resume;
	v->resume = 0xffff;
	for (uint32_t i = 0; i < v->flash->nblocks; i++)
		if (!(v->blocks[i].flags & SIEFFS_BF_FORMATTED))
			v->blocks[i].flags = SIEFFS_BF_FORMAT;
	r = st_repair_blocks(v);
	v->resume = resume;
	if (r || v->nformatted != v->flash->nblocks)
		return r ? r : SIEFFS_ERR_IO;
	if (survey(v, &p) < 0)
		return SIEFFS_ERR_IO;
	if (v->torn_data && (r = sg_clear_entry(v, v->torn_data, v->torn_slot)))
		return r;
	if ((r = drop_unreached(v)) || (r = st_repair_blocks(v)))
		return r;
	if (v->torn_holder) {
		uint8_t link[2];
		half(link, v->torn_part);
		if ((r = st_locate(v, v->torn_holder, &loc)) || (r = st_patch_record(v, &loc, 14, link, 2)))
			return r;
		v->torn_holder = 0;
	}
	if (v->replay.child) {
		struct sieffs_name_hint entry = v->replay;
		sieffs_hdr_t file;
		v->replay.child = 0;
		if ((r = sg_hdr_read(v, entry.child, &file)) ||
		    (r = sg_entry(v, entry.data, entry.slot, entry.child, &file.name)))
			return r;
	}
	if (p.journal == JOURNAL_WRITE && st_index_get(v, 2, &loc) &&
	    ((r = st_locate(v, 2, &loc)) || (r = st_delete_record(v, &loc))))
		return r;
	if (p.journal == JOURNAL_ACTIVE || p.journal == JOURNAL_WRITE)
		r = journal_end(v, p.offset);
	else if (p.journal == JOURNAL_PREPARED)
		r = journal_drop(v, p.offset);
	if (r)
		return r;
	return survey(v, &p) || v->read_errors ? SIEFFS_ERR_IO : SIEFFS_OK;
}

/* The blocks that are not formatted, which a format or an erase stopped half way leaves: one at
 * most, or -1. Another volume's block is not one. */
static int unformatted(const sieffs_volume_t *v) {
	int n = 0;
	for (uint32_t i = 0; i < v->flash->nblocks; i++) {
		if (v->blocks[i].flags & SIEFFS_BF_OTHER)
			return -1;
		n += !(v->blocks[i].flags & SIEFFS_BF_FORMATTED);
	}
	return n > 1 ? -1 : n;
}

/*
 * Mends what one interrupted operation left, after two scans of the flash agree on it: writes the
 * scan did not complete (W2, W4), a block being formatted or reclaimed (B4), a move the journal
 * holds, a torn or a missing link, and records nothing leads to. Returns 1 when the volume is
 * whole and may be written, 0 when it is not and stays as it is, or an error when it does not read
 * any more.
 */
int sg_recover(sieffs_volume_t *v) {
	plan_t first, again;
	uint32_t repairs = v->repairs, records = v->nrecords;
	int left = unformatted(v), n = survey(v, &first), r;
	st_unmark_all(v);
	if (left < 0 || n < 0)
		return 0;
	n += left + (v->resume != 0xffff);
	if (!n && !repairs)
		return 1;
	v->mended = (uint32_t)n;
	uint16_t resume = v->resume;
	r = st_scan(v, 0);
	if (!r)
		r = v->repairs != repairs || v->nrecords != records || v->resume != resume || unformatted(v) != left ||
		    survey(v, &again) < 0 || first.journal != again.journal || first.offset != again.offset ||
		    first.unreached != again.unreached ? SIEFFS_ERR_IO : SIEFFS_OK;
	st_unmark_all(v);
	if (!r) {
		v->readonly = 0;
		v->deleting = 1;
		r = mend(v);
		v->deleting = 0;
		st_unmark_all(v);
	}
	if (r) {
		/* What could not be written is left for another mount. The index must be whole again. */
		v->readonly = 1;
		v->verify_reads = 0;
		if (st_scan(v, 0) || !v->nformatted)
			return SIEFFS_ERR_IO;
	}
	v->repairs = repairs;
	return !r;
}

/* Mirror stock's active rename in RAM only, on a volume that stays read only. Keep the view only
 * if it accounts for every live record. */
void sg_project(sieffs_volume_t *v) {
	uint32_t off, id;
	plan_t p;
	v->replay.child = 0;
	v->torn_holder = 0;
	if (journal(v, &off, &id) != JOURNAL_ACTIVE)
		return;
	if (survey(v, &p) < 0)
		v->replay.child = 0;
	v->torn_holder = 0;
	st_unmark_all(v);
}
