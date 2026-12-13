/* SPDX-License-Identifier: MIT */
/* SGOLD has the SGOLD2 block packing but a separate 16-bit object format.
 * See doc/sgold.md. The mount never issues a program or erase. */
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

static int decode_name(sieffs_name_t *name, const uint8_t *bytes, uint32_t len) {
	static const uint16_t cp1252[] = {
		0x20ac, 0x81, 0x201a, 0x192, 0x201e, 0x2026, 0x2020, 0x2021,
		0x2c6, 0x2030, 0x160, 0x2039, 0x152, 0x8d, 0x17d, 0x8f,
		0x90, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014,
		0x2dc, 0x2122, 0x161, 0x203a, 0x153, 0x9d, 0x17e, 0x178
	};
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

static int dir_piece(sieffs_dir_t *dir, uint32_t prev, uint32_t data, uint32_t next) {
	rec_loc_t loc;
	int r = st_locate(dir->vol, data, &loc);
	if (r)
		return r;
	if (data != prev + 1 || loc.size != SG_DIRECTORY)
		return SIEFFS_ERR_INVAL;
	if ((r = st_read_record(dir->vol, &loc, 0, dir->entries, loc.size)))
		return r;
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
