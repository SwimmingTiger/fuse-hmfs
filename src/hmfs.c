/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * f2fs.c - read-only f2fs/hmfs metadata reader
 *
 * The on-disk layout is the standard f2fs one (HarmonyOS ships a fork named
 * "hmfs" which keeps the f2fs on-disk format and adds the device_alias
 * feature).  This file implements just enough of it to walk the tree and read
 * file data without mounting:
 *
 *   superblock -> checkpoint -> NAT -> inode -> direct/indirect nodes -> data
 *
 * Copyright (C) 2026 hmfs contributors
 */
#include "hmfs.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

/* ---- on-disk constants (see f2fs on-disk layout / include/f2fs_fs.h) ---- */
#define F2FS_MAGIC              0xF2F52010u
#define F2FS_SUPER_OFFSET       1024
#define DEF_ADDRS_PER_INODE     923
#define ADDRS_PER_BLOCK         1018
#define NIDS_PER_BLOCK          1018
#define F2FS_COMPR_FL           0x00000004
#define I_LOG_CLUSTER_OFF       393
#define I_ADDR_OFF              360
#define I_NID_OFF               (I_ADDR_OFF + DEF_ADDRS_PER_INODE * 4) /* 4052 */
#define FOOTER_OFF              (HMFS_BLKSIZE - 24)
#define NAT_ENTRY_PER_BLOCK     455
#define NAT_ENTRY_SIZE          9
#define DEFAULT_INLINE_XATTR    50
#define FEATURE_FLEXIBLE_INLINE_XATTR 0x0040u

#define F2FS_INLINE_XATTR       0x01
#define F2FS_INLINE_DATA        0x02
#define F2FS_INLINE_DENTRY      0x04
#define F2FS_EXTRA_ATTR         0x20

#define FADVISE_ENCRYPT_BIT     0x04
#define FADVISE_ENC_NAME_BIT    0x08

/* maximum logical block index addressable by the inode's pointer layout */
#define MAX_FILE_BLOCKS ((uint64_t)DEF_ADDRS_PER_INODE + 2 * ADDRS_PER_BLOCK + \
			 2 * (uint64_t)ADDRS_PER_BLOCK * NIDS_PER_BLOCK + \
			 (uint64_t)ADDRS_PER_BLOCK * NIDS_PER_BLOCK * NIDS_PER_BLOCK)

#define SIZE_OF_DIR_ENTRY       11
#define F2FS_SLOT_LEN           8
#define NR_DENTRY_IN_BLOCK      214
#define SIZE_OF_DENTRY_BITMAP   27
#define SIZE_OF_RESERVED        3

#define SUMMARY_SIZE            7
#define ENTRIES_IN_SUM          512
#define SUM_ENTRIES_SIZE        (SUMMARY_SIZE * ENTRIES_IN_SUM) /* 3584 */
#define SUM_JOURNAL_SIZE        (HMFS_BLKSIZE - 5 - SUM_ENTRIES_SIZE) /* 507 */
#define NAT_JOURNAL_ENTRIES     ((SUM_JOURNAL_SIZE - 2) / 13)
#define CP_LARGE_NAT_BITMAP_FLAG 0x00000400u
#define CP_COMPACT_SUM_FLAG     0x00000004u
#define CP_BITMAP_OFFSET        192

#define MAX(a, b) ((a) > (b) ? (a) : (b))

static inline uint16_t le16(const void *p) { const uint8_t *b = p; return (uint16_t)(b[0] | (b[1] << 8)); }
static inline uint32_t le32(const void *p) { const uint8_t *b = p; return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24); }
static inline uint64_t le64(const void *p) { return (uint64_t)le32(p) | ((uint64_t)le32((const uint8_t *)p + 4) << 32); }

/* ---------------------------------------------------------------- caches */

struct bc_ent {
	uint32_t blk;
	uint8_t *data;
	uint64_t stamp;
	struct bc_ent *hnext, *prev, *next;
};

struct ic_ent {
	uint32_t ino;
	struct hmfs_inode in;
	uint64_t stamp;
	struct ic_ent *hnext, *prev, *next;
};

struct dc_ent {
	uint32_t ino;
	struct hmfs_dir dir;
	uint64_t stamp;
	struct dc_ent *hnext, *prev, *next;
};

struct hmfs_fs {
	int fd;
	uint64_t dev_offset;

	uint32_t blocksize;
	uint32_t bps_log;
	uint32_t bps;
	uint64_t block_count;
	uint32_t cp_blkaddr, nat_blkaddr, sit_blkaddr, ssa_blkaddr, main_blkaddr;
	uint32_t root_ino, feature;
	uint32_t cp_payload, ckpt_cksum_off;

	uint64_t cp_ver;
	uint32_t cp_base;
	uint32_t cp_flags, cp_start_sum;
	uint32_t sit_bm_size, nat_bm_size;
	uint8_t *nat_bitmap;
	struct { uint32_t nid, ino, blk; } nat_j[NAT_JOURNAL_ENTRIES];
	int nat_j_n;

	pthread_mutex_t lock;

	/* block cache */
	uint32_t bc_cap, bc_mask, bc_hsize;
	struct bc_ent *bc_pool, **bc_hash, *bc_head, *bc_tail;

	/* inode cache */
	uint32_t ic_cap, ic_hsize;
	struct ic_ent *ic_pool, **ic_hash, *ic_head, *ic_tail;

	/* directory cache */
	uint32_t dc_cap, dc_hsize;
	struct dc_ent *dc_pool, **dc_hash, *dc_head, *dc_tail;

	uint64_t tick;
};

/* ---- LRU helpers ---- */
#define LRU_UNLINK(head, tail, e) do { \
	if ((e)->prev) \
		(e)->prev->next = (e)->next; \
	else \
		(head) = (e)->next; \
	if ((e)->next) \
		(e)->next->prev = (e)->prev; \
	else \
		(tail) = (e)->prev; \
	(e)->prev = (e)->next = NULL; \
} while (0)

#define LRU_PUSH(head, tail, e) do { \
	(e)->prev = NULL; \
	(e)->next = (head); \
	if ((head)) \
		(head)->prev = (e); \
	(head) = (e); \
	if (!(tail)) \
		(tail) = (e); \
} while (0)

static int pread_full(int fd, void *buf, size_t len, uint64_t off)
{
	uint8_t *p = buf;
	while (len) {
		ssize_t r = pread(fd, p, len, (off_t)off);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (r == 0) {
			memset(p, 0, len);
			return 0;
		}
		p += r;
		len -= (size_t)r;
		off += (uint64_t)r;
	}
	return 0;
}

static int dev_read_block(struct hmfs_fs *fs, uint32_t blk, void *buf)
{
	return pread_full(fs->fd, buf, HMFS_BLKSIZE,
			  fs->dev_offset + (uint64_t)blk * HMFS_BLKSIZE);
}

/*
 * Read a block through the LRU cache.  The caller gets a private copy, so no
 * cache pointer escapes the lock.
 */
static int fs_block(struct hmfs_fs *fs, uint32_t blk, void *out)
{
	uint32_t h = (blk * 2654435761u) & fs->bc_mask;
	struct bc_ent *e;

	pthread_mutex_lock(&fs->lock);
	for (e = fs->bc_hash[h]; e; e = e->hnext) {
		if (e->blk == blk) {
			memcpy(out, e->data, HMFS_BLKSIZE);
			e->stamp = ++fs->tick;
			LRU_UNLINK(fs->bc_head, fs->bc_tail, e);
			LRU_PUSH(fs->bc_head, fs->bc_tail, e);
			pthread_mutex_unlock(&fs->lock);
			return 0;
		}
	}
	pthread_mutex_unlock(&fs->lock);

	int ret = dev_read_block(fs, blk, out);
	if (ret)
		return ret;

	pthread_mutex_lock(&fs->lock);
	/* re-check (another thread may have inserted it) */
	for (e = fs->bc_hash[h]; e; e = e->hnext) {
		if (e->blk == blk) {
			pthread_mutex_unlock(&fs->lock);
			return 0;
		}
	}
	e = fs->bc_tail; /* evict LRU */
	uint32_t oh = (e->blk * 2654435761u) & fs->bc_mask;
	struct bc_ent **pp = &fs->bc_hash[oh];
	while (*pp && *pp != e)
		pp = &(*pp)->hnext;
	if (*pp)
		*pp = e->hnext;
	LRU_UNLINK(fs->bc_head, fs->bc_tail, e);
	e->blk = blk;
	memcpy(e->data, out, HMFS_BLKSIZE);
	e->stamp = ++fs->tick;
	e->hnext = fs->bc_hash[h];
	fs->bc_hash[h] = e;
	LRU_PUSH(fs->bc_head, fs->bc_tail, e);
	pthread_mutex_unlock(&fs->lock);
	return 0;
}

/* --------------------------------------------------------- superblock/CP */

static int load_checkpoint(struct hmfs_fs *fs, char *err, size_t errlen)
{
	const uint8_t *sb = NULL;
	uint8_t *sbuf, *cp = NULL;
	uint32_t best_ver = 0;
	int best_base = -1, ret;
	uint32_t i;

	sbuf = malloc(3072);
	if (!sbuf) {
		snprintf(err, errlen, "out of memory");
		return -1;
	}
	ret = pread_full(fs->fd, sbuf, 3072, fs->dev_offset + F2FS_SUPER_OFFSET);
	if (ret) {
		snprintf(err, errlen, "cannot read superblock: %s", strerror(-ret));
		free(sbuf);
		return -1;
	}
	sb = sbuf;
	if (le32(sb) != F2FS_MAGIC) {
		snprintf(err, errlen, "not an f2fs/hmfs superblock (magic 0x%08x)", le32(sb));
		free(sbuf);
		return -1;
	}
	fs->blocksize = 1u << le32(sb + 16);
	if (fs->blocksize != HMFS_BLKSIZE) {
		snprintf(err, errlen, "unsupported block size %u", fs->blocksize);
		free(sbuf);
		return -1;
	}
	fs->bps_log    = le32(sb + 20);
	fs->bps        = 1u << fs->bps_log;
	fs->block_count = le64(sb + 36);
	fs->cp_blkaddr = le32(sb + 76);
	fs->sit_blkaddr = le32(sb + 80);
	fs->nat_blkaddr = le32(sb + 84);
	fs->ssa_blkaddr = le32(sb + 88);
	fs->main_blkaddr = le32(sb + 92);
	fs->root_ino   = le32(sb + 96);
	fs->feature    = le32(sb + 2180);
	fs->cp_payload = le32(sb + 1664);
	if (!fs->root_ino)
		fs->root_ino = 3;

	/* pick the newer of the two checkpoint packs */
	for (i = 0; i < 2; i++) {
		uint32_t base = fs->cp_blkaddr + i * fs->bps;
		uint8_t hdr[HMFS_BLKSIZE];
		uint32_t sit, nat, ver;
		ret = dev_read_block(fs, base, hdr);
		if (ret)
			continue;
		sit = le32(hdr + 156);
		nat = le32(hdr + 160);
		ver = (uint32_t)le64(hdr);
		if (sit > (1u << 20) || nat > (1u << 20) || nat == 0)
			continue;
		if (best_base < 0 || ver > best_ver) {
			best_base = (int)base;
			fs->cp_base = base;
			best_ver = ver;
			fs->cp_ver = le64(hdr);
			fs->cp_flags = le32(hdr + 132);
			fs->cp_start_sum = le32(hdr + 140);
			fs->sit_bm_size = sit;
			fs->nat_bm_size = nat;
			fs->ckpt_cksum_off = le32(hdr + 164);
		}
	}
	if (best_base < 0) {
		snprintf(err, errlen, "no valid checkpoint found");
		free(sbuf);
		return -1;
	}

	/* the sit/nat version bitmap starts at offset 192 of the checkpoint
	 * block and spills into the following payload blocks. */
	size_t need = 192 + (size_t)fs->sit_bm_size + fs->nat_bm_size;
	uint32_t nblk = (uint32_t)((need + HMFS_BLKSIZE - 1) / HMFS_BLKSIZE);
	cp = calloc(nblk, HMFS_BLKSIZE);
	if (!cp) {
		snprintf(err, errlen, "out of memory");
		free(sbuf);
		return -1;
	}
	ret = pread_full(fs->fd, cp, (size_t)nblk * HMFS_BLKSIZE,
			 fs->dev_offset + (uint64_t)best_base * HMFS_BLKSIZE);
	if (ret) {
		snprintf(err, errlen, "cannot read checkpoint payload: %s", strerror(-ret));
		free(cp);
		free(sbuf);
		return -1;
	}
	fs->nat_bitmap = malloc(fs->nat_bm_size);
	if (!fs->nat_bitmap) {
		snprintf(err, errlen, "out of memory");
		free(cp);
		free(sbuf);
		return -1;
	}
	/*
	 * Location of the NAT version bitmap (see __bitmap_ptr() in f2fs):
	 *  - large NAT bitmap: ckpt + 192 (+4 when the checksum sits right after
	 *    the bitmap offset); SIT bitmap follows the NAT one
	 *  - cp_payload > 0:   NAT bitmap right after the checkpoint struct,
	 *    SIT bitmap in the next block
	 *  - otherwise:        SIT bitmap first, then the NAT bitmap
	 */
	size_t nat_base;
	if (fs->cp_flags & CP_LARGE_NAT_BITMAP_FLAG)
		nat_base = CP_BITMAP_OFFSET;
	else if (fs->cp_payload > 0)
		nat_base = CP_BITMAP_OFFSET;
	else
		nat_base = CP_BITMAP_OFFSET + fs->sit_bm_size;
	/* the checkpoint CRC is stored at checksum_offset; when it sits right
	 * at CP_BITMAP_OFFSET it occupies 4 bytes before the bitmaps */
	/*
	 * HarmonyOS uses the "large NAT bitmap" checkpoint layout and marks it
	 * with 0x2000 in ckpt_flags (mainline f2fs uses 0x400 for the same
	 * layout, which HarmonyOS does not set).  In that layout the 4 bytes at
	 * checksum_offset (== 192) precede the bitmaps, so the NAT bitmap starts
	 * at 196; the SIT bitmap follows the NAT one.
	 *
	 * Getting this wrong by 4 bytes shifts every bitmap bit and makes a
	 * subset of NAT blocks select the other (stale) copy: deleted inodes come
	 * back and live ones turn into EIO.
	 */
	if (fs->ckpt_cksum_off == CP_BITMAP_OFFSET ||
	    (fs->cp_flags & 0x2000))
		nat_base += sizeof(uint32_t);
	if (nat_base + fs->nat_bm_size > (size_t)nblk * HMFS_BLKSIZE) {
		snprintf(err, errlen, "NAT bitmap outside checkpoint payload");
		free(cp);
		free(sbuf);
		return -1;
	}
	memcpy(fs->nat_bitmap, cp + nat_base, fs->nat_bm_size);
	free(cp);
	free(sbuf);
	return 0;
}

/* ------------------------------------------------------- NAT journal */
/*
 * Recently updated NAT entries may live in the checkpoint journal instead of
 * the NAT blocks (f2fs only flushes them on checkpoint).  Both the compacted
 * and the normal summary layouts are supported.
 */
static void load_nat_journal(struct hmfs_fs *fs)
{
	uint8_t blk[HMFS_BLKSIZE];
	uint32_t addr = fs->cp_base + fs->cp_start_sum;
	size_t off;
	uint16_t n;

	if (fs->cp_start_sum == 0 || addr >= fs->block_count)
		return;
	if (dev_read_block(fs, addr, blk))
		return;

	if (fs->cp_flags & CP_COMPACT_SUM_FLAG)
		off = 0;               /* compact: journal at block start */
	else
		off = SUM_ENTRIES_SIZE; /* normal: journal after summary entries */

	if (off + 2 > HMFS_BLKSIZE)
		return;
	n = le16(blk + off);
	if (n > NAT_JOURNAL_ENTRIES)
		n = NAT_JOURNAL_ENTRIES;
	off += 2;
	for (uint16_t i = 0; i < n; i++, off += 13) {
		if (off + 13 > HMFS_BLKSIZE)
			break;
		fs->nat_j[fs->nat_j_n].nid = le32(blk + off);
		fs->nat_j[fs->nat_j_n].ino = le32(blk + off + 5);
		fs->nat_j[fs->nat_j_n].blk = le32(blk + off + 9);
		fs->nat_j_n++;
	}
}

/* ------------------------------------------------------------- NAT lookup */

/*
 * f2fs bitmaps are stored big-endian *within a byte* (see f2fs_test_bit()),
 * unlike the usual little-endian test_bit() encoding.
 */
static inline int bm_bit(const uint8_t *bm, uint64_t idx)
{
	return (bm[idx >> 3] >> (7 - (idx & 7))) & 1;
}

static int nat_lookup(struct hmfs_fs *fs, uint32_t nid,
		      uint32_t *ino_out, uint32_t *blk_out)
{
	uint64_t off = nid / NAT_ENTRY_PER_BLOCK;
	uint64_t seg = off >> fs->bps_log;
	uint64_t addr = (uint64_t)fs->nat_blkaddr +
			(seg << (fs->bps_log + 1)) +
			(off & (fs->bps - 1));
	uint8_t blk[HMFS_BLKSIZE];
	int ret;

	/* the checkpoint journal wins over the on-disk NAT blocks */
	for (int i = 0; i < fs->nat_j_n; i++) {
		if (fs->nat_j[i].nid == nid) {
			*ino_out = fs->nat_j[i].ino;
			*blk_out = fs->nat_j[i].blk;
			return 0;
		}
	}

	if (off / 8 < fs->nat_bm_size && bm_bit(fs->nat_bitmap, off))
		addr += fs->bps;
	if (addr >= fs->block_count) {
		*ino_out = 0;
		*blk_out = 0;
		return 0;
	}
	ret = fs_block(fs, (uint32_t)addr, blk);
	if (ret)
		return ret;
	const uint8_t *e = blk + (nid % NAT_ENTRY_PER_BLOCK) * NAT_ENTRY_SIZE;
	*ino_out = le32(e + 1);
	*blk_out = le32(e + 5);
	return 0;
}

static int node_block(struct hmfs_fs *fs, uint32_t nid, uint8_t *out)
{
	uint32_t ino = 0, blk = 0;
	int ret = nat_lookup(fs, nid, &ino, &blk);
	if (ret)
		return ret;
	if (blk == 0 || blk >= 0xFFFFFFFCu)
		return -ENOENT;
	ret = fs_block(fs, blk, out);
	if (ret)
		return ret;
	/* reject stale NAT entries: a node block always carries its own nid */
	if (le32(out + FOOTER_OFF) != nid)
		return -EIO;
	return 0;
}

/* ------------------------------------------------------------------ inode */

static int inode_parse(struct hmfs_fs *fs, uint32_t ino, const uint8_t *b,
			struct hmfs_inode *in)
{
	memset(in, 0, sizeof(*in));
	in->ino = ino;
	in->mode = le16(b);
	in->advise = b[2];
	in->inline_flags = b[3];
	in->uid = le32(b + 4);
	in->gid = le32(b + 8);
	in->nlink = le32(b + 12);
	in->size = le64(b + 16);
	in->blocks = le64(b + 24);
	in->atime = le64(b + 32);
	in->ctime = le64(b + 40);
	in->mtime = le64(b + 48);
	in->flags = le32(b + 80);
	in->pino = le32(b + 84);
	in->extra = 0;
	in->inline_xattr = 0;
	if (in->inline_flags & F2FS_EXTRA_ATTR)
		in->extra = le16(b + I_ADDR_OFF) / 4;
	if (fs->feature & FEATURE_FLEXIBLE_INLINE_XATTR) {
		if (in->inline_flags & F2FS_EXTRA_ATTR)
			in->inline_xattr = le16(b + I_ADDR_OFF + 2);
	} else if (in->inline_flags & (F2FS_INLINE_XATTR | F2FS_INLINE_DENTRY)) {
		in->inline_xattr = DEFAULT_INLINE_XATTR;
	}
	in->addrs_per_inode = DEF_ADDRS_PER_INODE - in->extra - in->inline_xattr;
	in->data_per_node = ADDRS_PER_BLOCK;
	memcpy(in->node, b, HMFS_BLKSIZE);

	/* sanity: corrupt inodes must not be walked further */
	if (in->extra < 0 || in->extra >= DEF_ADDRS_PER_INODE ||
	    in->inline_xattr < 0 || in->inline_xattr > DEF_ADDRS_PER_INODE ||
	    in->extra + in->inline_xattr >= DEF_ADDRS_PER_INODE)
		return -EIO;
	if (in->addrs_per_inode < 0)
		in->addrs_per_inode = 0;
	switch (in->mode & S_IFMT) {
	case S_IFREG: case S_IFDIR: case S_IFLNK:
	case S_IFCHR: case S_IFBLK: case S_IFIFO: case S_IFSOCK:
		break;
	default:
		return -EIO;
	}
	if (in->size > fs->block_count * (uint64_t)HMFS_BLKSIZE)
		return -EIO;

	/* compressed regular files round their address counts down to the
	 * compression cluster size; the kernel and f2fs-tools do the same */
	if (S_ISREG(in->mode) && (in->flags & F2FS_COMPR_FL)) {
		unsigned int cl = 1u << (in->node[I_LOG_CLUSTER_OFF] & 7);
		if (cl > 1 && cl <= 256) {
			in->addrs_per_inode &= ~(int)(cl - 1);
			in->data_per_node = ADDRS_PER_BLOCK & ~(cl - 1);
		}
	}

	in->encrypted = (in->advise & FADVISE_ENCRYPT_BIT) != 0;
	in->enc_name = (in->advise & FADVISE_ENC_NAME_BIT) != 0;
	return 0;
}

int hmfs_inode(struct hmfs_fs *fs, uint32_t ino, struct hmfs_inode *out)
{
	uint32_t h = (ino * 2654435761u) & (fs->ic_hsize - 1);
	struct ic_ent *e;
	uint8_t blk[HMFS_BLKSIZE];
	int ret;

	pthread_mutex_lock(&fs->lock);
	for (e = fs->ic_hash[h]; e; e = e->hnext) {
		if (e->ino == ino) {
			memcpy(out, &e->in, sizeof(*out));
			e->stamp = ++fs->tick;
			LRU_UNLINK(fs->ic_head, fs->ic_tail, e);
			LRU_PUSH(fs->ic_head, fs->ic_tail, e);
			pthread_mutex_unlock(&fs->lock);
			return 0;
		}
	}
	pthread_mutex_unlock(&fs->lock);

	ret = node_block(fs, ino, blk);
	if (ret)
		return ret;

	pthread_mutex_lock(&fs->lock);
	e = fs->ic_tail;
	if (e->ino) {
		uint32_t oh = (e->ino * 2654435761u) & (fs->ic_hsize - 1);
		struct ic_ent **pp = &fs->ic_hash[oh];
		while (*pp && *pp != e)
			pp = &(*pp)->hnext;
		if (*pp)
			*pp = e->hnext;
	}
	LRU_UNLINK(fs->ic_head, fs->ic_tail, e);
	int pr = inode_parse(fs, ino, blk, &e->in);
	if (pr) {
		pthread_mutex_unlock(&fs->lock);
		return pr;
	}
	e->ino = ino;
	e->stamp = ++fs->tick;
	e->hnext = fs->ic_hash[h];
	fs->ic_hash[h] = e;
	LRU_PUSH(fs->ic_head, fs->ic_tail, e);
	memcpy(out, &e->in, sizeof(*out));
	pthread_mutex_unlock(&fs->lock);
	return 0;
}

/* ------------------------------------------------------------ data mapping */

static inline uint32_t inode_addr(const struct hmfs_inode *in, uint32_t idx)
{
	return le32(in->node + I_ADDR_OFF + (in->extra + idx) * 4);
}

static inline uint32_t inode_nid(const struct hmfs_inode *in, int i)
{
	return le32(in->node + I_NID_OFF + i * 4);
}

static uint32_t node_addr_at(struct hmfs_fs *fs, uint32_t nid, uint32_t idx)
{
	uint8_t blk[HMFS_BLKSIZE];
	if (!nid || node_block(fs, nid, blk))
		return 0;
	return le32(blk + idx * 4);
}

static uint32_t data_block(struct hmfs_fs *fs, const struct hmfs_inode *in,
			   uint64_t idx)
{
	uint32_t n = (uint32_t)in->addrs_per_inode;
	uint32_t nid;

	if (idx < n)
		return inode_addr(in, (uint32_t)idx);
	idx -= n;

	const uint32_t dpn = in->data_per_node;
	if (idx < dpn) {
		nid = inode_nid(in, 0);
		return node_addr_at(fs, nid, (uint32_t)idx);
	}
	idx -= dpn;
	if (idx < dpn) {
		nid = inode_nid(in, 1);
		return node_addr_at(fs, nid, (uint32_t)idx);
	}
	idx -= dpn;

	const uint64_t span = (uint64_t)NIDS_PER_BLOCK * dpn;
	if (idx < span) {
		uint32_t i1 = (uint32_t)(idx / dpn);
		uint32_t j = (uint32_t)(idx % dpn);
		nid = inode_nid(in, 2);
		uint8_t blk[HMFS_BLKSIZE];
		if (!nid || node_block(fs, nid, blk))
			return 0;
		uint32_t dn = le32(blk + i1 * 4);
		return node_addr_at(fs, dn, j);
	}
	idx -= span;
	if (idx < span) {
		uint32_t i1 = (uint32_t)(idx / dpn);
		uint32_t j = (uint32_t)(idx % dpn);
		nid = inode_nid(in, 3);
		uint8_t blk[HMFS_BLKSIZE];
		if (!nid || node_block(fs, nid, blk))
			return 0;
		uint32_t dn = le32(blk + i1 * 4);
		return node_addr_at(fs, dn, j);
	}
	idx -= span;
	const uint64_t dspan = (uint64_t)NIDS_PER_BLOCK * NIDS_PER_BLOCK * dpn;
	if (idx < dspan) {
		uint32_t i1 = (uint32_t)(idx / ((uint64_t)NIDS_PER_BLOCK * dpn));
		uint32_t rest = (uint32_t)(idx % ((uint64_t)NIDS_PER_BLOCK * dpn));
		uint32_t i2 = rest / dpn;
		uint32_t j = rest % dpn;
		nid = inode_nid(in, 4);
		uint8_t blk[HMFS_BLKSIZE], blk1[HMFS_BLKSIZE];
		if (!nid || node_block(fs, nid, blk))
			return 0;
		uint32_t n1 = le32(blk + i1 * 4);
		if (!n1 || node_block(fs, n1, blk1))
			return 0;
		uint32_t n2 = le32(blk1 + i2 * 4);
		return node_addr_at(fs, n2, j);
	}
	return 0;
}

/* ---------------------------------------------------------------- reading */

static size_t inline_data_len(const struct hmfs_inode *in)
{
	int n = DEF_ADDRS_PER_INODE - in->inline_xattr - in->extra - 1;
	return n > 0 ? (size_t)n * 4 : 0;
}

static const uint8_t *inline_data_ptr(const struct hmfs_inode *in)
{
	size_t off = I_ADDR_OFF + (size_t)(in->extra + 1) * 4;
	if (off + inline_data_len(in) > HMFS_BLKSIZE)
		return NULL;
	return in->node + off;
}

ssize_t hmfs_read(struct hmfs_fs *fs, const struct hmfs_inode *in,
		    void *buf, size_t size, uint64_t off)
{
	uint8_t *out = buf;
	size_t done = 0;

	if (off >= in->size)
		return 0;
	if (size > in->size - off)
		size = (size_t)(in->size - off);
	if (!size)
		return 0;

	if (in->inline_flags & F2FS_INLINE_DATA) {
		const uint8_t *d = inline_data_ptr(in);
		size_t len = inline_data_len(in);
		if (!d)
			return -EIO;
		if (off >= len)
			return 0;
		if (size > len - off)
			size = len - (size_t)off;
		memcpy(out, d + off, size);
		return (ssize_t)size;
	}

	while (done < size) {
		uint64_t blk_idx = (off + done) / HMFS_BLKSIZE;
		size_t inner = (size_t)((off + done) % HMFS_BLKSIZE);
		size_t chunk = HMFS_BLKSIZE - inner;
		uint32_t addr = data_block(fs, in, blk_idx);
		uint8_t blk[HMFS_BLKSIZE];

		if (chunk > size - done)
			chunk = size - done;
		if (addr == 0 || addr >= 0xFFFFFFFCu) {
			memset(out + done, 0, chunk);
		} else {
			int ret = fs_block(fs, addr, blk);
			if (ret)
				return ret;
			memcpy(out + done, blk + inner, chunk);
		}
		done += chunk;
	}
	return (ssize_t)done;
}

/* -------------------------------------------------------------- directory */

/* validate UTF-8 and reject NUL and '/' (FUSE/syscall cannot handle them) */
static int name_is_printable(const uint8_t *s, size_t len)
{
	size_t i = 0;
	while (i < len) {
		uint8_t c = s[i];
		if (c == 0 || c == '/')
			return 0;
		if (c < 0x80) { i++; continue; }
		int n;
		uint32_t cp;
		if ((c & 0xE0) == 0xC0) { n = 1; cp = c & 0x1F; }
		else if ((c & 0xF0) == 0xE0) { n = 2; cp = c & 0x0F; }
		else if ((c & 0xF8) == 0xF0) { n = 3; cp = c & 0x07; }
		else return 0;
		if (i + (size_t)n >= len)
			return 0;
		for (int k = 1; k <= n; k++) {
			uint8_t cc = s[i + k];
			if ((cc & 0xC0) != 0x80)
				return 0;
			cp = (cp << 6) | (cc & 0x3F);
		}
		if ((n == 1 && cp < 0x80) || (n == 2 && cp < 0x800) ||
		    (n == 3 && cp < 0x10000) || cp > 0x10FFFF)
			return 0;
		i += (size_t)n + 1;
	}
	return 1;
}

static char *safe_name(const uint8_t *s, size_t len)
{
	char *out;
	if (len == 1 && s[0] == '.')
		return strdup(".");
	if (len == 2 && s[0] == '.' && s[1] == '.')
		return strdup("..");
	if (name_is_printable(s, len)) {
		out = malloc(len + 1);
		if (!out)
			return NULL;
		memcpy(out, s, len);
		out[len] = 0;
		return out;
	}
	/* encrypted / non-UTF-8 name: make it stable and kernel-safe */
	out = malloc(4 + len * 2 + 1);
	if (!out)
		return NULL;
	static const char hex[] = "0123456789abcdef";
	memcpy(out, "enc-", 4);
	for (size_t i = 0; i < len; i++) {
		out[4 + i * 2] = hex[s[i] >> 4];
		out[4 + i * 2 + 1] = hex[s[i] & 15];
	}
	out[4 + len * 2] = 0;
	return out;
}

static int dir_append(struct hmfs_dir *d, size_t *cap, const char *name,
		      uint32_t ino, uint8_t type)
{
	if (d->n == *cap) {
		size_t nc = *cap ? *cap * 2 : 32;
		struct hmfs_dirent *ne = realloc(d->ent, nc * sizeof(*ne));
		if (!ne)
			return -ENOMEM;
		d->ent = ne;
		*cap = nc;
	}
	d->ent[d->n].name = (char *)name;
	d->ent[d->n].ino = ino;
	d->ent[d->n].type = type;
	d->n++;
	return 0;
}

static int parse_dentry_block(const uint8_t *blk, size_t bitmap_size,
			      size_t reserved, uint32_t nr, struct hmfs_dir *d,
			      size_t *cap)
{
	size_t base = bitmap_size + reserved;
	size_t fn = base + (size_t)SIZE_OF_DIR_ENTRY * nr;
	uint32_t i;
	int ret;

	if (fn + (size_t)nr * F2FS_SLOT_LEN > HMFS_BLKSIZE)
		return -EINVAL;
	for (i = 0; i < nr; i++) {
		if (!((blk[i >> 3] >> (i & 7)) & 1))
			continue;
		const uint8_t *de = blk + base + (size_t)i * SIZE_OF_DIR_ENTRY;
		uint32_t ino = le32(de + 4);
		uint16_t nlen = le16(de + 8);
		uint8_t type = de[10];
		if (nlen == 0 || nlen > 255)
			continue; /* continuation slot of a long name */
		char *nm = safe_name(blk + fn + (size_t)i * F2FS_SLOT_LEN, nlen);
		if (!nm)
			return -ENOMEM;
		ret = dir_append(d, cap, nm, ino, type);
		if (ret) {
			free(nm);
			return ret;
		}
	}
	return 0;
}

static int build_dir(struct hmfs_fs *fs, const struct hmfs_inode *in,
		     struct hmfs_dir *out)
{
	size_t cap = 0;
	int ret;

	memset(out, 0, sizeof(*out));

	if (in->inline_flags & F2FS_INLINE_DENTRY) {
		size_t maxd = inline_data_len(in);
		uint32_t nr = (uint32_t)(maxd * 8 / ((SIZE_OF_DIR_ENTRY + F2FS_SLOT_LEN) * 8 + 1));
		size_t bitmap = (nr + 7) / 8;
		size_t reserved = maxd - ((size_t)(SIZE_OF_DIR_ENTRY + F2FS_SLOT_LEN) * nr + bitmap);
		const uint8_t *d = inline_data_ptr(in);
		if (!d)
			return -EIO;
		ret = parse_dentry_block(d, bitmap, reserved, nr, out, &cap);
		if (ret)
			goto fail;
	} else {
		if (in->size > fs->block_count * (uint64_t)HMFS_BLKSIZE)
			return -EIO;
		uint64_t nblocks = (in->size + HMFS_BLKSIZE - 1) / HMFS_BLKSIZE;
		uint64_t maxb = (uint64_t)in->addrs_per_inode +
				2ull * in->data_per_node +
				2ull * in->data_per_node * NIDS_PER_BLOCK +
				(uint64_t)in->data_per_node * NIDS_PER_BLOCK * NIDS_PER_BLOCK;
		if (nblocks > maxb)
			nblocks = maxb;
		for (uint64_t k = 0; k < nblocks; k++) {
			uint32_t addr = data_block(fs, in, k);
			uint8_t blk[HMFS_BLKSIZE];
			if (addr == 0 || addr >= 0xFFFFFFFCu)
				continue;
			ret = fs_block(fs, addr, blk);
			if (ret)
				goto fail;
			ret = parse_dentry_block(blk, SIZE_OF_DENTRY_BITMAP,
						 SIZE_OF_RESERVED,
						 NR_DENTRY_IN_BLOCK, out, &cap);
			if (ret)
				goto fail;
		}
	}
	/* materialise "." / ".." */
	if (out->n == 0) {
		char *dot = strdup(".");
		char *dotdot = strdup("..");
		if (!dot || !dotdot) { free(dot); free(dotdot); return -ENOMEM; }
		if ((ret = dir_append(out, &cap, dot, in->ino, 2)) ||
		    (ret = dir_append(out, &cap, dotdot, in->ino, 2))) {
			free(dot); free(dotdot);
			goto fail;
		}
	}
	return 0;
fail:
	hmfs_dir_free(out);
	return ret;
}

void hmfs_dir_free(struct hmfs_dir *d)
{
	if (!d)
		return;
	for (size_t i = 0; i < d->n; i++)
		free(d->ent[i].name);
	free(d->ent);
	d->ent = NULL;
	d->n = 0;
}

static struct dc_ent *dir_cache_get(struct hmfs_fs *fs, uint32_t ino)
{
	uint32_t h = (ino * 2654435761u) & (fs->dc_hsize - 1);
	struct dc_ent *e;
	for (e = fs->dc_hash[h]; e; e = e->hnext)
		if (e->ino == ino)
			return e;
	return NULL;
}

static int dir_cached(struct hmfs_fs *fs, const struct hmfs_inode *in,
		      struct hmfs_dir *out)
{
	uint32_t h = (in->ino * 2654435761u) & (fs->dc_hsize - 1);
	struct dc_ent *e;
	uint32_t ino = in->ino;

	pthread_mutex_lock(&fs->lock);
	e = dir_cache_get(fs, ino);
	if (e) {
		/* copy out while locked (names are strdup'ed) */
		out->n = e->dir.n;
		out->ent = e->dir.n ? calloc(e->dir.n, sizeof(*out->ent)) : NULL;
		if (out->ent) {
			for (size_t i = 0; i < e->dir.n; i++) {
				out->ent[i] = e->dir.ent[i];
				out->ent[i].name = strdup(e->dir.ent[i].name);
			}
		}
		e->stamp = ++fs->tick;
		LRU_UNLINK(fs->dc_head, fs->dc_tail, e);
		LRU_PUSH(fs->dc_head, fs->dc_tail, e);
		pthread_mutex_unlock(&fs->lock);
		return 0;
	}
	pthread_mutex_unlock(&fs->lock);

	int ret = build_dir(fs, in, out);
	if (ret)
		return ret;

	pthread_mutex_lock(&fs->lock);
	e = fs->dc_tail;
	if (e->ino) {
		uint32_t oh = (e->ino * 2654435761u) & (fs->dc_hsize - 1);
		struct dc_ent **pp = &fs->dc_hash[oh];
		while (*pp && *pp != e)
			pp = &(*pp)->hnext;
		if (*pp)
			*pp = e->hnext;
	}
	LRU_UNLINK(fs->dc_head, fs->dc_tail, e);
	hmfs_dir_free(&e->dir);
	e->ino = ino;
	e->dir.n = out->n;
	e->dir.ent = out->n ? calloc(out->n, sizeof(*out->ent)) : NULL;
	if (e->dir.ent) {
		for (size_t i = 0; i < out->n; i++) {
			e->dir.ent[i] = out->ent[i];
			e->dir.ent[i].name = strdup(out->ent[i].name);
		}
	}
	e->stamp = ++fs->tick;
	e->hnext = fs->dc_hash[h];
	fs->dc_hash[h] = e;
	LRU_PUSH(fs->dc_head, fs->dc_tail, e);
	pthread_mutex_unlock(&fs->lock);
	return 0;
}

int hmfs_listdir(struct hmfs_fs *fs, const struct hmfs_inode *in,
		   struct hmfs_dir *out)
{
	return dir_cached(fs, in, out);
}

int hmfs_lookup(struct hmfs_fs *fs, const char *path, uint32_t *ino)
{
	uint32_t cur = fs->root_ino;
	char *dup, *p, *save = NULL;
	int ret = 0;

	if (!path || path[0] != '/')
		return -EINVAL;
	if (!path[1]) {
		*ino = cur;
		return 0;
	}
	dup = strdup(path + 1);
	if (!dup)
		return -ENOMEM;
	p = strtok_r(dup, "/", &save);
	while (p) {
		struct hmfs_inode dir;
		struct hmfs_dir d;
		uint32_t next = 0;

		ret = hmfs_inode(fs, cur, &dir);
		if (ret)
			goto out;
		if (!S_ISDIR(dir.mode)) {
			ret = -ENOTDIR;
			goto out;
		}
		ret = hmfs_listdir(fs, &dir, &d);
		if (ret)
			goto out;
		for (size_t i = 0; i < d.n; i++) {
			if (!strcmp(d.ent[i].name, p)) {
				next = d.ent[i].ino;
				break;
			}
		}
		hmfs_dir_free(&d);
		if (!next) {
			ret = -ENOENT;
			goto out;
		}
		cur = next;
		p = strtok_r(NULL, "/", &save);
	}
	*ino = cur;
out:
	free(dup);
	return ret;
}

/* ---------------------------------------------------------------- helpers */

uint32_t hmfs_root_ino(const struct hmfs_fs *fs)
{
	return fs->root_ino;
}

uint64_t hmfs_block_count(const struct hmfs_fs *fs)
{
	return fs->block_count;
}

void hmfs_info(const struct hmfs_fs *fs, char *buf, size_t len)
{
	char feat[256] = "";
	struct { uint32_t bit; const char *n; } ft[] = {
		{0x0001, "encrypt"}, {0x0008, "extra_attr"}, {0x0010, "project_quota"},
		{0x0020, "inode_chksum"}, {0x0040, "flexible_inline_xattr"},
		{0x0080, "quota_ino"}, {0x0100, "inode_crtime"}, {0x0200, "lost_found"},
		{0x0400, "verity"}, {0x0800, "sb_chksum"}, {0x1000, "casefold"},
		{0x2000, "compression"}, {0x4000, "readonly"}, {0x8000, "device_alias"},
	};
	for (size_t i = 0; i < sizeof(ft) / sizeof(ft[0]); i++) {
		if (fs->feature & ft[i].bit) {
			if (feat[0])
				strncat(feat, " ", sizeof(feat) - strlen(feat) - 1);
			strncat(feat, ft[i].n, sizeof(feat) - strlen(feat) - 1);
		}
	}
	snprintf(buf, len,
		 "blocksize=%u blocks_per_seg=%u block_count=%llu root_ino=%u\n"
		 "cp: ver=%#llx flags=%#x sit_bitmap=%u nat_bitmap=%u\n"
		 "features: %s",
		 fs->blocksize, fs->bps, (unsigned long long)fs->block_count,
		 fs->root_ino, (unsigned long long)fs->cp_ver, fs->cp_flags,
		 fs->sit_bm_size, fs->nat_bm_size, feat[0] ? feat : "-");
}

/* ------------------------------------------------------------ open/close */

struct hmfs_fs *hmfs_open(const char *path, uint64_t offset,
			    uint32_t cache_blocks, char *err, size_t errlen)
{
	struct hmfs_fs *fs;
	struct stat st;
	uint32_t cap, i;

	fs = calloc(1, sizeof(*fs));
	if (!fs) {
		snprintf(err, errlen, "out of memory");
		return NULL;
	}
	fs->fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fs->fd < 0) {
		snprintf(err, errlen, "cannot open %s: %s", path, strerror(errno));
		free(fs);
		return NULL;
	}
	fs->dev_offset = offset;
	pthread_mutex_init(&fs->lock, NULL);

	if (fstat(fs->fd, &st) == 0 && S_ISREG(st.st_mode) && offset >= (uint64_t)st.st_size) {
		snprintf(err, errlen, "offset %llu is beyond the image (%llu bytes)",
			 (unsigned long long)offset, (unsigned long long)st.st_size);
		goto fail;
	}
	if (load_checkpoint(fs, err, errlen))
		goto fail;
	load_nat_journal(fs);

	/* caches */
	cap = cache_blocks ? cache_blocks : 4096;
	for (i = 1; i < cap; i <<= 1)
		;
	cap = i;
	fs->bc_cap = cap;
	fs->bc_mask = cap - 1;
	fs->bc_hsize = cap;
	fs->bc_pool = calloc(cap, sizeof(struct bc_ent));
	fs->bc_hash = calloc(cap, sizeof(struct bc_ent *));
	if (!fs->bc_pool || !fs->bc_hash) {
		snprintf(err, errlen, "out of memory");
		goto fail;
	}
	for (i = 0; i < cap; i++) {
		fs->bc_pool[i].data = malloc(HMFS_BLKSIZE);
		if (!fs->bc_pool[i].data) {
			snprintf(err, errlen, "out of memory");
			goto fail;
		}
		fs->bc_pool[i].blk = 0xFFFFFFFFu; /* mark free */
		LRU_PUSH(fs->bc_head, fs->bc_tail, &fs->bc_pool[i]);
	}

	fs->ic_cap = 512;
	fs->ic_hsize = 512;
	fs->ic_pool = calloc(fs->ic_cap, sizeof(struct ic_ent));
	fs->ic_hash = calloc(fs->ic_cap, sizeof(struct ic_ent *));
	if (!fs->ic_pool || !fs->ic_hash) {
		snprintf(err, errlen, "out of memory");
		goto fail;
	}
	for (i = 0; i < fs->ic_cap; i++)
		LRU_PUSH(fs->ic_head, fs->ic_tail, &fs->ic_pool[i]);

	fs->dc_cap = 64;
	fs->dc_hsize = 64;
	fs->dc_pool = calloc(fs->dc_cap, sizeof(struct dc_ent));
	fs->dc_hash = calloc(fs->dc_cap, sizeof(struct dc_ent *));
	if (!fs->dc_pool || !fs->dc_hash) {
		snprintf(err, errlen, "out of memory");
		goto fail;
	}
	for (i = 0; i < fs->dc_cap; i++)
		LRU_PUSH(fs->dc_head, fs->dc_tail, &fs->dc_pool[i]);

	return fs;
fail:
	hmfs_close(fs);
	return NULL;
}

void hmfs_close(struct hmfs_fs *fs)
{
	if (!fs)
		return;
	for (uint32_t i = 0; fs->dc_pool && i < fs->dc_cap; i++)
		hmfs_dir_free(&fs->dc_pool[i].dir);
	for (uint32_t i = 0; fs->bc_pool && i < fs->bc_cap; i++)
		free(fs->bc_pool[i].data);
	free(fs->dc_pool);
	free(fs->dc_hash);
	free(fs->ic_pool);
	free(fs->ic_hash);
	free(fs->bc_pool);
	free(fs->bc_hash);
	free(fs->nat_bitmap);
	if (fs->fd >= 0)
		close(fs->fd);
	pthread_mutex_destroy(&fs->lock);
	free(fs);
}
