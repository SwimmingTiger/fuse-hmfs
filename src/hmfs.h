/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * hmfs.h - read-only reader for HarmonyOS "hmfs" (f2fs fork) userdata
 *
 * Copyright (C) 2026 hmfs contributors
 */
#ifndef HMFS_H
#define HMFS_H

#include <stdint.h>
#include <stddef.h>
#include <sys/types.h>

#define HMFS_BLKSIZE 4096

struct hmfs_fs;

struct hmfs_inode {
	uint32_t ino;
	uint32_t mode;
	uint8_t  advise;        /* FADVISE_* bits: 0x04 = content encrypted */
	uint8_t  inline_flags;  /* F2FS_INLINE_* bits */
	uint32_t uid, gid, nlink;
	uint64_t size;
	uint64_t blocks;
	uint64_t atime, mtime, ctime;
	uint32_t flags;
	uint32_t pino;
	int extra;              /* extra attr size, in 4-byte words */
	int inline_xattr;       /* inline xattr addrs (default 50) */
	int addrs_per_inode;
	uint32_t data_per_node;    /* data pointers inside the inode */
	int encrypted;          /* content is fscrypt-encrypted */
	int enc_name;           /* name is fscrypt-encrypted */
	uint8_t node[HMFS_BLKSIZE]; /* raw inode block (i_addr / i_nid live here) */
};

struct hmfs_dirent {
	char    *name;          /* kernel-safe name (plain UTF-8 or "enc-<hex>") */
	uint32_t ino;
	uint8_t  type;
};

struct hmfs_dir {
	struct hmfs_dirent *ent;
	size_t n;
};

/* Open a block device or image.  offset = byte offset of the f2fs partition.
 * Returns NULL and fills err on failure. */
struct hmfs_fs *hmfs_open(const char *path, uint64_t offset,
			    uint32_t cache_blocks, char *err, size_t errlen);
void hmfs_close(struct hmfs_fs *fs);

uint32_t hmfs_root_ino(const struct hmfs_fs *fs);
uint64_t hmfs_block_count(const struct hmfs_fs *fs);
void hmfs_info(const struct hmfs_fs *fs, char *buf, size_t len);

int hmfs_inode(struct hmfs_fs *fs, uint32_t ino, struct hmfs_inode *out);
int hmfs_lookup(struct hmfs_fs *fs, const char *path, uint32_t *ino);

ssize_t hmfs_read(struct hmfs_fs *fs, const struct hmfs_inode *in,
		    void *buf, size_t size, uint64_t off);

int  hmfs_listdir(struct hmfs_fs *fs, const struct hmfs_inode *in,
		    struct hmfs_dir *out);
void hmfs_dir_free(struct hmfs_dir *d);

#endif /* HMFS_H */
