/* SPDX-License-Identifier: MIT */
/*
 * sieffs: a driver for the Siemens file system of SGOLD, SGOLD2 and SGOLD2 ELKA phones, written to do
 * what the phones' firmware does to the flash (doc/stock-ffs.md; the numbers in comments are that
 * document's).
 *
 * The driver owns no hardware and no memory: the caller gives it the flash through
 * sieffs_flash_t and the memory it needs through sieffs_config_t. It does not lock: callers that
 * share a volume between threads lock around its functions.
 */
#ifndef SIEFFS_H
#define SIEFFS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The header's attributes, FAT's: the firmware sets bit 4 for a directory and bit 15 on the
 * root (F12). */
#define SIEFFS_ATTR_READONLY 0x0001
#define SIEFFS_ATTR_HIDDEN   0x0002
#define SIEFFS_ATTR_SYSTEM   0x0004
#define SIEFFS_ATTR_DIR      0x0010
#define SIEFFS_ATTR_ARCHIVE  0x0020

/* Build every translation unit using this API with identical limits.
 * They affect caller-owned structures. Names over 126 UTF-16 units are
 * for private volumes only and can prevent Siemens firmware from booting. */
#ifndef SIEFFS_NAME_MAX
#define SIEFFS_NAME_MAX 126   /* UTF-16 units per component (stock limit, F6) */
#endif
#ifndef SIEFFS_PATH_MAX
#define SIEFFS_PATH_MAX 512   /* UTF-8 bytes including the terminating NUL */
#endif
#if SIEFFS_NAME_MAX < 1 || SIEFFS_NAME_MAX > 256
#error "SIEFFS_NAME_MAX must be between 1 and 256 UTF-16 units"
#endif
#if SIEFFS_PATH_MAX < 3 || SIEFFS_PATH_MAX > 1024
#error "SIEFFS_PATH_MAX must be between 3 and 1024 bytes"
#endif

/* Result codes: 0 or a negative SIEFFS_ERR_*. */
#define SIEFFS_OK             0
#define SIEFFS_ERR_IO        (-1)   /* the flash refused an operation */
#define SIEFFS_ERR_INVAL     (-2)   /* an argument, a name or a path */
#define SIEFFS_ERR_NOENT     (-3)   /* no such file or directory */
#define SIEFFS_ERR_EXIST     (-4)   /* a file or directory of that name is there */
#define SIEFFS_ERR_NOTDIR    (-5)
#define SIEFFS_ERR_ISDIR     (-6)
#define SIEFFS_ERR_NOTEMPTY  (-7)
#define SIEFFS_ERR_NOSPC     (-8)
#define SIEFFS_ERR_ROFS      (-9)   /* the volume is damaged, or mounted read only */
#define SIEFFS_ERR_NAMETOOLONG (-10)
#define SIEFFS_ERR_TOOBIG    (-11)  /* a record larger than the driver can move */
#define SIEFFS_ERR_OVERFLOW  (-12) /* the caller's memory is too small */
#define SIEFFS_ERR_RANGE     (-13) /* seek or write outside what a file can be */
#define SIEFFS_ERR_BUSY      (-14) /* the file is open for writing already, or SIEFFS_WRITERS files are */

/* Files open for writing at once, as many as the firmware's record 4 lists (J1). */
#define SIEFFS_WRITERS 25

/* The volume's block layout. */
typedef enum {
	SIEFFS_LAYOUT_ELKA  = 0, /* EL71: records of up to 512 bytes inline under their FIT entry (F3) */
	SIEFFS_LAYOUT_SGOLD2 = 1, /* S75: the data packed after the block header */
	SIEFFS_LAYOUT_SGOLD = 2, /* S66: 16-bit object IDs, read-only unless sgold_write */
} sieffs_layout_t;

/* The flash of one volume: nblocks erase blocks of block_size bytes. base is for the port's own
 * use: the driver never reads it, and off counts from the volume's start. A read-only SGOLD mount
 * permits NULL program and erase callbacks. */
typedef struct sieffs_flash {
	void *ctx;
	/* Reads len bytes at off. Returns 0 or SIEFFS_ERR_IO. */
	int (*read)(struct sieffs_flash *f, uint32_t off, void *buf, uint32_t len);
	/*
	 * Programs len bytes at off. The bytes given may differ from what is there only in bits that
	 * are set there (NOR rule); the driver never relies on more. The port programs as the chip
	 * takes it: on the EL71, 16 bytes in the first half of every 32 of the index area, and whole
	 * 1 KiB regions in the data area (F5).
	 */
	int (*program)(struct sieffs_flash *f, uint32_t off, const void *buf, uint32_t len);
	/* Erases block number i. Returns 0 or SIEFFS_ERR_IO. */
	int (*erase)(struct sieffs_flash *f, uint32_t i);

	uint32_t base;
	uint32_t block_size;
	uint32_t nblocks;
	/*
	 * Optional, NULL when the chip has none: the chip's own check that block i is completely
	 * erased (the blank check, 0xBC and 0xD0, of Intel and ST chips of the performance command
	 * set). Returns 1 when the chip finds the block blank, else 0. A block that reads all FF and
	 * passes it is formatted without an erase.
	 */
	int (*blank)(struct sieffs_flash *f, uint32_t i);
} sieffs_flash_t;

typedef struct sieffs_block {
	uint32_t fit_next;    /* offset of the FIT entry the next record takes */
	uint32_t data_end;    /* offset after the data area */
	uint32_t valid_bytes; /* what the valid records take up, FIT entries included */
	uint32_t dead_bytes;  /* what the deleted ones do */
	uint16_t erase_count; /* the block header's counter */
	uint16_t nentries;    /* entries the FIT holds, valid or not */
	uint16_t valid;       /* of which valid */
	uint8_t flags;        /* SIEFFS_BF_* */
	uint8_t end_pad;      /* SGOLD2: the byte data_end has past the last record's data (odd size) */
} sieffs_block_t;

/*
 * The memory the driver runs in. Every array is the caller's and stays where it is while the
 * volume is mounted: nothing is allocated.
 */
typedef struct sieffs_config {
	sieffs_layout_t layout;
	/* The name in the blocks' headers, 8 bytes at most, zero padded: "FFS_0", "FFS_1", "FFS_2". */
	const char *name;
	/*
	 * The size of the pieces a file's data is cut in, a power of two from 256 to 4096. A
	 * formatted volume's is its record 0's (F11), which may be smaller: piece buffers of
	 * sieffs_piece_size(chunk_size) hold either, and a volume of larger pieces does not mount
	 * (SIEFFS_ERR_OVERFLOW). sieffs_format() of a volume never formatted writes this one. The
	 * firmware's drives: 2048 for FFS_0 and FFS_1, 4096 for FFS_2.
	 */
	uint32_t chunk_size;
	/* The record index: n entries of 8 bytes in two arrays, n a power of two. A volume with more
	 * valid records than 3n/4 does not mount (SIEFFS_ERR_OVERFLOW); a record that would take the
	 * volume past them is refused (SIEFFS_ERR_NOSPC). */
	struct { uint32_t *keys; uint32_t *vals; uint32_t n; } index;
	/* The blocks' states: flash->nblocks entries. */
	sieffs_block_t *blocks;
	/* Scratch for the records the driver composes: sieffs_scratch_size() bytes. */
	uint8_t *scratch;
	uint32_t scratch_size;
	/* The block the phone's block table lists first; the blocks before it come after the last
	 * (W4: the order of the mount's scan). 0 but for the S75's FFS_0 in its two runs mapped as
	 * one from 0xA1C00000: 32, the first block of 0xA2000000. */
	uint32_t scan_first;
	/* Mount without writing anything: what a cut of power left is not repaired (W2, W4, B4), and
	 * the volume is read only. */
	uint8_t readonly;
	/*
	 * The ids the firmware's index holds for the volume (F14): a record of a higher id stops the
	 * phone at every boot, so new ones are given out below it. The firmware's drive table says
	 * it: EL71 0xC400, 0x3000, 0x2000 and S75 0xFFFA, 0xC00, 0x1800 for FFS_0, FFS_1, FFS_2.
	 * 0 for the driver's own limit, 0xFFFF ids, on a volume no firmware reads.
	 */
	uint32_t id_limit;
	/*
	 * Static wear levelling: when a reclaim runs and the least erased block holding records lags
	 * the most erased one by more than this, its records are moved to the empty block and it
	 * joins the blocks being rewritten. 0: SIEFFS_WEAR_SPREAD; 0xFFFF: never.
	 */
	uint16_t wear_spread;
	/* Experimental SGOLD edits on private volumes and disposable copies.
	 * Zero keeps the original read-only behaviour. readonly takes priority. */
	uint8_t sgold_write;
	/*
	 * Format a block that reads all FF without erasing it, at the mount's repair and at
	 * sieffs_format(). Zero erases every block formatted, as the firmware does, unless the
	 * flash's blank check passes it: an erase cut by power late can leave weak cells that read
	 * as ones. Set it only when the caller has itself erased every block of the volume to
	 * completion since power on, and mounts to format them.
	 */
	uint8_t trust_blank;
} sieffs_config_t;

#define SIEFFS_WEAR_SPREAD 64

#define SIEFFS_BF_FORMATTED 1 /* the block's header names this volume (F1) */
#define SIEFFS_BF_GC       2 /* the block is being reclaimed: nothing is placed in it */
#define SIEFFS_BF_SPARE    4 /* the block has no valid record: left empty for a reclaim */
#define SIEFFS_BF_FORMAT   8 /* the block is erased or its format was cut: formatted at the mount */
#define SIEFFS_BF_OTHER   16 /* the block is formatted under another volume's name */

struct sieffs_file;

typedef struct sieffs_volume {
	const sieffs_flash_t *flash;
	sieffs_config_t cfg;  /* the caller's, but for the name: cfg.name points to name below */
	char name[9];
	sieffs_block_t *blocks;
	/* The record index: open addressing in two arrays; key 0xFFFFFFFF is a free slot. */
	uint32_t *keys;
	uint32_t *vals;
	uint32_t nslots;
	uint32_t nrecords;
	uint32_t reader_epoch; /* advances before a 16-bit reader tag can repeat */
	uint16_t reader_tag;
	uint32_t chunk_size;
	uint32_t last_id;    /* the last id pair given out (F10) */
	uint32_t time;       /* the FAT time new files and changes are stamped with */
	uint32_t total_bytes;    /* what the valid records take up, FIT entries included */
	uint32_t capacity;       /* what all the formatted blocks could take */
	uint32_t capacity_usable; /* less a block's worth, kept in hand for reclaims (B2) */
	uint16_t nformatted;
	uint8_t layout;
	uint8_t readonly;
	uint8_t in_gc;
	uint8_t deleting;     /* a deletion's directory record is being written: it may use the room kept for it */
	uint8_t verify_reads; /* compare fresh reads during object recovery */
	uint32_t place_block, place_gap; /* last best fit and largest gap it skipped, or zero for no hint */
	uint16_t spare;     /* the block a reclaim moves to, 0xFFFF for none (B2) */
	uint16_t resume;    /* a block a cut of power left being reclaimed, 0xFFFF for none (B4) */
	uint16_t fresh_count; /* the erase counter of a block formatted at the mount */
	uint32_t repairs;   /* what the mount found to repair of what a cut of power left (W2, W4) */
	uint32_t mended;    /* entries and records a cut left in an operation, found by the mount */
	uint32_t read_errors; /* reads the flash failed; one in a mount leaves the volume read only */
	uint32_t gen;         /* counts the mounts and formats: a handle opened before one is closed */
	uint32_t cuts;        /* ids freed and chains cut: a walk found before the last one may be wrong */
	uint32_t changes;     /* records written, deleted or patched: what a handle read before stands
	                       * while this does not change */
	struct sieffs_walk_hint {
		uint32_t id, piece, part, cuts;   /* a file's header id, and a piece's part a walk found */
	} hints[4];           /* so that a file opened again does not walk its chain again */
	uint32_t hint_next;
	/* Checkpoints in one reader's part chain, shared across opens. */
	uint32_t chain_id, chain_changes, chain_count;
	uint32_t chain_shift;
	/* Recent positive lookups. Recheck the name in the current header on every hit. */
	struct sieffs_name_hint {
		uint16_t parent, hash, child, data, slot;
	} names[4];
	/* Virtual entry during validated journal replay and read-only inspection. */
	struct sieffs_name_hint replay;
	/* SGOLD: the record whose link a cut tore or kept from being written, 0 for none, and the
	 * part it leads to, until the mount writes it. */
	uint16_t torn_holder, torn_part;
	/* SGOLD: the directory record with an entry a cut left half cleared, 0 for none, and its slot. */
	uint16_t torn_data;
	uint8_t torn_slot;
	/* The file whose interrupted write the mount undoes: its header can be ahead of its chain. */
	uint16_t rewriting;
	uint32_t name_next;
	uint8_t *scratch;
	/* The handles open for writing: a file has one at most. */
	struct sieffs_file *writers[SIEFFS_WRITERS];
	/* Names are looked up by the headers' names too, not by their entries' hashes alone: the
	 * mount did not mend what a cut rename leaves (obj_check), or a rename failed and could not
	 * be undone. */
	uint8_t by_name;
	uint8_t index_shift; /* high bits of the multiplicative hash */
	uint8_t chunk_shift; /* log2 of the mounted piece size */
	/* Recent record locations. A zero tag means empty, otherwise id + 1. */
	uint16_t fit_tags[256];
	struct sieffs_fit_hint {
		uint32_t block, fit, size, data;
	} fits[256];
	uint32_t chain[512];
} sieffs_volume_t;

typedef struct sieffs_stat {
	char name[SIEFFS_NAME_MAX * 4 + 1]; /* the name as it is kept, in its case; empty for the root */
	uint32_t size;
	uint32_t time;       /* FAT time as the firmware keeps it */
	uint16_t attributes; /* SIEFFS_ATTR_* */
} sieffs_stat_t;

typedef struct sieffs_dirent {
	char name[SIEFFS_NAME_MAX * 4 + 1];
	uint32_t size;
	uint16_t attributes;
	uint8_t is_dir;
} sieffs_dirent_t;

/*
 * An open file: the caller allocates it, with a piece buffer when it is written to, and does not
 * move it until it is closed. What is written is on the flash in whole pieces (W3): the piece
 * being filled waits in the buffer until it is complete, the write goes on elsewhere, the file
 * is truncated, flushed or closed (the writer's reads take it from the buffer); and the header
 * is written by sieffs_flush() and sieffs_truncate(), not after every write. Until then the
 * header on the flash is the file's as it was opened: another handle, and stat(), see that one.
 * A reader uses the size and chain from open until a volume change requires a refresh
 * on read or seek from the end. A handle open for writing opened again without a close is closed first.
 * A file created by a writing open is written as the firmware writes one, its data, then its
 * header, then its entry, at its first flush, truncate or close: until then no path leads to
 * it, and its name is taken.
 */
typedef struct sieffs_file {
	sieffs_volume_t *vol;
	uint32_t id;        /* the header's id */
	uint32_t size;
	uint32_t pos;
	uint32_t next;      /* the first part of the chain, as the header will say it */
	uint16_t attributes;
	uint8_t open;
	uint8_t writing;
	uint8_t trunc;      /* opened with SIEFFS_O_TRUNC over a file not truncated yet */
	uint8_t dirty;      /* the header on the flash is not the file's */
	uint8_t *piece;     /* caller's buffer, waiting bytes at their final offsets */
	uint32_t pend_piece;   /* the piece the waiting bytes belong to, */
	uint32_t pend_off;     /* where they start in it, */
	uint32_t pend_len;     /* and how many there are: none when 0 */
	uint32_t pend_part;    /* the piece's part and data records, when it has them, and the chain
	                        * records around them, as the write that left them found them */
	uint32_t pend_data;
	uint32_t pend_link;
	uint32_t pend_size;    /* the piece's length */
	uint8_t pend_have;
	uint32_t walk_piece;   /* a piece of the chain and its part, where the last read or write found
	                        * them: the next one walks on from there (0: none) */
	uint32_t walk_part;
	uint32_t walk_cuts;    /* the volume's cuts when the walk was found */
	uint32_t pend_old;     /* the file's size before the bytes waiting: what the piece held past
	                        * it is not the file's */
	uint8_t unlisted;      /* created, its header and entry not written yet: */
	uint32_t parent;       /* its directory */
	uint16_t name_len;     /* and its name, UTF-16 */
	uint16_t name[SIEFFS_NAME_MAX];
	uint32_t gen;          /* the volume's when it was opened */
	uint32_t incarnation;
	uint8_t seen_ok;       /* the header was read while the volume's changes were seen: */
	uint32_t seen;
	uint32_t seen_piece;   /* a piece read then, ID_NONE for none, and where its data record is */
	uint32_t seen_data, seen_block, seen_fit, seen_size, seen_off;
	/* Unlisted writers and readers never need these hints at the same time. */
	union {
		struct { uint32_t data, slot; } free_entry;
		uint32_t next_part;
	} hint;
} sieffs_file_t;

/* A directory being read: the caller allocates it. */
typedef struct sieffs_dir {
	sieffs_volume_t *vol;
	uint32_t id;
	uint32_t data_id;   /* the record of entries being read */
	uint32_t next_part; /* the part after it */
	uint32_t entry;     /* the next entry of the record */
	uint32_t seen;      /* volume changes when the entries were read */
	uint8_t entries[256];
	uint32_t records, checkpoint; /* cycle detection across readdir calls */
	uint8_t open;
	uint32_t gen;       /* the volume's when it was opened */
	uint32_t incarnation;
} sieffs_dir_t;

/* Scratch per volume and one piece per open writer. */
size_t sieffs_scratch_size(void);
size_t sieffs_piece_size(uint32_t chunk_size);

/* FAT time of a calendar time. The firmware keeps UTC on these platforms: pass the UTC time. A
 * field out of its range is held to it. */
uint32_t sieffs_fat_time(uint32_t year, uint8_t month, uint8_t day, uint8_t hour, uint8_t min, uint8_t sec);
/* The time new files and changes are stamped with (0 until it is set). */
void sieffs_set_clock(sieffs_volume_t *vol, uint32_t fat_time);

/*
 * Mounts the volume. A volume whose blocks were never formatted, or whose format a cut of power
 * stopped before its root (no record of a file on it), mounts empty and read only (SIEFFS_OK,
 * sieffs_formatted() false) until sieffs_format() is called. One with a record outside its
 * block, a state the firmware does not know, a read the flash refused, or files but no root it
 * can read, mounts read only and formatted: what it holds can be read, and it is not to be
 * formatted over. Otherwise the mount writes what the stock firmware's boot writes after a cut
 * of power (W2, W4, B4): an entry whose write was cut is deleted, of two valid records of one id
 * the one found first in the firmware's order is kept and the other deleted, a block whose
 * format was cut is formatted, and a reclaim that was cut is finished. Nothing is written when
 * there is nothing of the kind, or with cfg->readonly. A repair the flash or the space refuses
 * does not fail the mount: a block that does not format stays out of the volume, and a repair
 * of the scan or a reclaim that does not finish leaves it read only. A mount that fails leaves
 * the volume unmounted. Zero-initialize the volume before its first mount. Preserve it across
 * mounts so old handles stay invalid. Every mount attempt discards pending writes and invalidates
 * existing handles. Call sieffs_unmount first to flush writers.
 * Object cleanup requires a fresh index scan and a second object check. Disagreement
 * or a file chain ending before its declared length leaves the volume read only,
 * as do multiple disconnected file headers. Stable corruption which resembles a
 * single interrupted operation cannot always be distinguished.
 * An ELKA or SGOLD2 header exceeding this build's SIEFFS_NAME_MAX
 * rejects the mount with SIEFFS_ERR_NAMETOOLONG before object repair.
 * With writes requested, an ELKA or SGOLD2 op 4 rename of a file or a
 * directory can be completed from its current header on a verified volume
 * without conflicting names, missing pieces, other outstanding repairs or
 * open stock writers, and an op 11 file write without 33CC is undone.
 * An unresolved or malformed stock journal keeps the volume read only,
 * including format. No FIT or object repairs precede the journal check.
 * SGOLD is read only unless cfg->sgold_write is set, cfg->readonly is clear and
 * the caller supplies both write callbacks. With writes requested the mount repairs
 * what one interrupted operation explains and leaves anything else read only, so the
 * callbacks must take writes during the mount already. See doc/sgold.md.
 */
int sieffs_mount(sieffs_volume_t *vol, const sieffs_flash_t *flash, const sieffs_config_t *cfg);
/* Writes what the writers hold and closes every handle. SIEFFS_ERR_ROFS when a volume that went
 * read only had a writer holding what the flash does not have: that is lost. */
int sieffs_unmount(sieffs_volume_t *vol);
/* Whether the volume's blocks are formatted. */
int sieffs_formatted(const sieffs_volume_t *vol);
/* Formats every block, as the firmware does (F1). Everything on the volume is lost. A block the
 * flash does not erase is left out if its records are invisible and two blocks remain.
 * If a scan could find old records, format returns SIEFFS_ERR_IO and disables writes.
 * When no block matches the volume name, format leaves other volumes' blocks alone and
 * returns SIEFFS_ERR_EXIST if fewer than two blocks remain. */
int sieffs_format(sieffs_volume_t *vol);

/* Paths are UTF-8, '/' separates names, names are found as the firmware finds them (D2).
 * Readers of removed files and directories return SIEFFS_ERR_NOENT even after ID reuse.
 * A mount assigns a 16-bit tag on the first read-only open of each object. Exhausting
 * these tags invalidates outstanding readers before the next tag is assigned. */
int sieffs_open(sieffs_volume_t *vol, const char *path, int flags, uint8_t *piece, sieffs_file_t *file);
#define SIEFFS_O_RDONLY 0
#define SIEFFS_O_WRONLY 1
#define SIEFFS_O_RDWR   2
#define SIEFFS_O_CREAT  4
#define SIEFFS_O_TRUNC  8
#define SIEFFS_O_EXCL   16
int sieffs_close(sieffs_file_t *file);
/* Writes what waits in an open file, its truncation, its pieces and its header (W3). */
int sieffs_flush(sieffs_file_t *file);
int sieffs_read(sieffs_file_t *file, void *buf, uint32_t len);
/* Where a file open for reading lies, for a caller that reads the flash without this driver: its
 * *len bytes from pos on are at *off of the volume, or, *off SIEFFS_SCATTERED, not in one run (the
 * inline bytes of an ELKA record): sieffs_read() gets those. *len is 0 from the file's end on; one
 * call goes no further than a piece's end, and the next piece may follow it on the flash. The
 * file's position stays. The answer holds until anything writes to the volume.
 * SIEFFS_ERR_BUSY for a handle open for writing, SIEFFS_ERR_INVAL on an SGOLD volume mounted read
 * only. */
int sieffs_extent(sieffs_file_t *file, uint32_t pos, uint32_t *off, uint32_t *len);
#define SIEFFS_SCATTERED 0xFFFFFFFFu
/* Writes at the file's position; every changed piece becomes a new record (W1), a piece
 * that is not complete yet once it is (W3). Returns len, or an error: then the whole pieces
 * written before it stay, the file may be longer, the position is where it was, and the same
 * call made again writes the same bytes. */
int sieffs_write(sieffs_file_t *file, const void *buf, uint32_t len);
int sieffs_seek(sieffs_file_t *file, int32_t off, int whence);
#define SIEFFS_SEEK_SET 0
#define SIEFFS_SEEK_CUR 1
#define SIEFFS_SEEK_END 2
/* Sets the size, writing zeros to grow; the position stays where it is. Growing, an error may
 * leave the file grown part of the way. */
int sieffs_truncate(sieffs_file_t *file, uint32_t size);

int sieffs_unlink(sieffs_volume_t *vol, const char *path);
int sieffs_mkdir(sieffs_volume_t *vol, const char *path);
int sieffs_rmdir(sieffs_volume_t *vol, const char *path);
/* Moves or renames within the volume, as the firmware does (D1): a name that is taken is refused,
 * SIEFFS_ERR_EXIST (ISDIR or NOTDIR when one of the two is a directory and the other not).
 * What the file's writer holds is written first. The room of every record of the rename is found
 * before the first is written: SIEFFS_ERR_NOSPC leaves the volume as it was. */
int sieffs_rename(sieffs_volume_t *vol, const char *from, const char *to);
int sieffs_stat(sieffs_volume_t *vol, const char *path, sieffs_stat_t *st);
int sieffs_set_time(sieffs_volume_t *vol, const char *path, uint32_t fat_time);
/* Sets the attributes but the directory bit, which stays what the object is. */
int sieffs_set_attr(sieffs_volume_t *vol, const char *path, uint16_t attributes);

int sieffs_opendir(sieffs_volume_t *vol, const char *path, sieffs_dir_t *dir);
/* Returns 1 and fills entry, or 0 at the end. */
int sieffs_readdir(sieffs_dir_t *dir, sieffs_dirent_t *entry);
int sieffs_closedir(sieffs_dir_t *dir);

/*
 * Estimated capacity and free space in file data bytes, after the driver's reclaim
 * and write reserves and per-piece storage costs. File and directory metadata,
 * fragmentation and index or id limits can reduce what a particular write fits.
 */
void sieffs_statvfs(const sieffs_volume_t *vol, uint32_t *total, uint32_t *free_bytes);
/* Capacity and free space in bytes as the stock firmware reports over OBEX (F13). */
void sieffs_obex_space(const sieffs_volume_t *vol, uint32_t *total, uint32_t *free_bytes);
/*
 * Reclaims blocks with deleted records until at most keep such blocks remain (0 reclaims all).
 * Picks the most dead bytes first, breaking ties by fewer valid records then fewer erases.
 * Returns the number of blocks reclaimed, or an error.
 */
int sieffs_gc(sieffs_volume_t *vol, uint32_t keep);
/*
 * Reclaims one block if the volume has less than room bytes for records before a write has to
 * reclaim one itself, and a block has enough deleted records to be worth its erase. For an idle
 * caller: on a full volume every few saves otherwise wait for an erase. A larger room can cost
 * more erases: a block is reclaimed while it still has some room left, up to twice as many at
 * half an erase block. Returns 1 when it reclaimed a block (call again for more), 0 when there
 * is nothing to do, or an error.
 */
int sieffs_gc_ahead(sieffs_volume_t *vol, uint32_t room);

#ifdef __cplusplus
}
#endif

#endif /* SIEFFS_H */
