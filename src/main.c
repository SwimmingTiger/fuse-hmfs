/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * mount.hmfs - mount a HarmonyOS "hmfs" (f2fs fork) volume read-only
 *
 * Copyright (C) 2026 hmfs contributors
 */
#define FUSE_USE_VERSION 31
#include <errno.h>
#include <fcntl.h>
#include <fuse.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "hmfs.h"

#define HMFS_VERSION "0.1.0"

struct hmfs_opts {
	uint64_t offset;
	uint32_t cache_blocks;
	int allow_other;
	int nonempty;
	int raw;
	int foreground;
	int debug;
	int default_permissions;
	long as_uid; /* -1 = keep real ids */
};

struct hmfs_ctx {
	struct hmfs_fs *fs;
	struct hmfs_opts *opt;
};

static struct hmfs_ctx g_ctx;

/* ------------------------------------------------------------- utilities */

static void usage(FILE *out)
{
	fprintf(out,
"mount.hmfs " HMFS_VERSION " - read-only FUSE mount for HarmonyOS hmfs (f2fs)\n"
"\n"
"Usage:\n"
"  mount.hmfs [options] <device> <mountpoint>\n"
"  mount.hmfs -u <mountpoint>\n"
"  mount.hmfs --info <device>\n"
"  mount.hmfs --ls <device> <path>\n"
"  mount.hmfs --cat <device> <path>      # writes file to stdout\n"
"\n"
"Also usable via mount(8):\n"
"  mount -t hmos /dev/nvme1n1p118 /mnt/hmfs -o ro,allow_other\n"
"\n"
"Options (comma separated, after -o):\n"
"  allow_other         let other users access the mount\n"
"  nonempty            allow mounting over a non-empty directory\n"
"  raw                 also return ciphertext of encrypted files\n"
"  uid=N               present all files as owned by uid N, +read bits\n"
"  offset=N            byte offset of the f2fs partition inside device/image\n"
"  cache_blocks=N      block cache entries (default 4096 = 16 MiB)\n"
"  default_permissions enforce file modes in the kernel (default on)\n"
"  nodefault_permissions  let the daemon only check mount-level access\n"
"  debug               libfuse debug output, implies foreground\n"
"  foreground, -f      stay in foreground\n"
"\n"
"Notes:\n"
"  * read-only by design; never writes to the device\n"
"  * encrypted files (fscrypt) are listed but cannot be read; use raw to\n"
"    get their ciphertext\n"
"  * hmfs does NOT decrypt: class keys live in the device TEE (HUKS)\n");
}

static int parse_num(const char *s, uint64_t *out)
{
	char *end = NULL;
	errno = 0;
	unsigned long long v = strtoull(s, &end, 0);
	if (errno || !end || *end || end == s)
		return -1;
	*out = v;
	return 0;
}

static int parse_opts(struct hmfs_opts *o, const char *s)
{
	char *dup = strdup(s), *p, *save = NULL;
	if (!dup)
		return -1;
	for (p = strtok_r(dup, ",", &save); p; p = strtok_r(NULL, ",", &save)) {
		uint64_t v;
		if (!strcmp(p, "ro") || !strcmp(p, "rw") || !strcmp(p, "suid") ||
		    !strcmp(p, "dev") || !strcmp(p, "exec") || !strcmp(p, "auto") ||
		    !strcmp(p, "user") || !strcmp(p, "users") || !strcmp(p, "_netdev"))
			continue;
		if (!strncmp(p, "fsname=", 7) || !strncmp(p, "subtype=", 8))
			continue;
		if (!strcmp(p, "allow_other"))
			o->allow_other = 1;
		else if (!strcmp(p, "nonempty"))
			o->nonempty = 1;
		else if (!strcmp(p, "raw"))
			o->raw = 1;
		else if (!strcmp(p, "foreground") || !strcmp(p, "-f"))
			o->foreground = 1;
		else if (!strcmp(p, "debug"))
			o->debug = o->foreground = 1;
		else if (!strcmp(p, "default_permissions"))
			o->default_permissions = 1;
		else if (!strcmp(p, "nodefault_permissions") ||
			 !strcmp(p, "no_default_permissions"))
			o->default_permissions = 0;
		else if (!strncmp(p, "uid=", 4)) {
			if (parse_num(p + 4, &v))
				goto bad;
			o->as_uid = (long)v;
		} else if (!strncmp(p, "offset=", 7)) {
			if (parse_num(p + 7, &v))
				goto bad;
			o->offset = v;
		} else if (!strncmp(p, "cache_blocks=", 13)) {
			if (parse_num(p + 13, &v) || v == 0)
				goto bad;
			o->cache_blocks = (uint32_t)v;
		} else if (!strncmp(p, "cache=", 6)) {
			if (parse_num(p + 6, &v) || v == 0)
				goto bad;
			o->cache_blocks = (uint32_t)(v * 256); /* MiB -> blocks */
		} else {
			fprintf(stderr, "mount.hmfs: ignoring unknown option '%s'\n", p);
		}
	}
	free(dup);
	return 0;
bad:
	fprintf(stderr, "mount.hmfs: bad option '%s'\n", p);
	free(dup);
	return -1;
}

static mode_t dirent_type_mode(uint8_t type)
{
	switch (type) {
	case 1: return S_IFREG;
	case 2: return S_IFDIR;
	case 3: return S_IFCHR;
	case 4: return S_IFBLK;
	case 5: return S_IFIFO;
	case 6: return S_IFSOCK;
	case 7: return S_IFLNK;
	default: return 0;
	}
}

static void fill_stat(const struct hmfs_inode *in, const struct hmfs_opts *o,
		      struct stat *st)
{
	memset(st, 0, sizeof(*st));
	st->st_ino = in->ino;
	st->st_mode = in->mode;
	st->st_nlink = in->nlink ? in->nlink : 1;
	st->st_uid = in->uid;
	st->st_gid = in->gid;
	st->st_size = (off_t)in->size;
	st->st_blocks = (blkcnt_t)in->blocks;
	st->st_blksize = HMFS_BLKSIZE;
	st->st_atime = (time_t)in->atime;
	st->st_mtime = (time_t)in->mtime;
	st->st_ctime = (time_t)in->ctime;
	if (o->as_uid >= 0) {
		st->st_uid = st->st_gid = (uid_t)o->as_uid;
		st->st_mode |= S_ISDIR(in->mode) ? 0555 : 0444;
	}
}

static int resolve(const char *path, struct hmfs_inode *in)
{
	uint32_t ino;
	int ret = hmfs_lookup(g_ctx.fs, path, &ino);
	if (ret)
		return ret;
	return hmfs_inode(g_ctx.fs, ino, in);
}

/* ------------------------------------------------------------ FUSE ops */

static int h_getattr(const char *path, struct stat *st, struct fuse_file_info *fi)
{
	struct hmfs_inode in;
	int ret = resolve(path, &in);
	if (ret)
		return ret;
	fill_stat(&in, g_ctx.opt, st);
	return 0;
}

static int h_readlink(const char *path, char *buf, size_t size)
{
	struct hmfs_inode in;
	int ret = resolve(path, &in);
	if (ret)
		return ret;
	if (!S_ISLNK(in.mode))
		return -EINVAL;
	if (size == 0)
		return 0;
	ssize_t n = hmfs_read(g_ctx.fs, &in, buf, size - 1, 0);
	if (n < 0)
		return (int)n;
	buf[n] = 0;
	return 0;
}

static int h_opendir(const char *path, struct fuse_file_info *fi)
{
	struct hmfs_inode in;
	struct hmfs_dir *d;
	int ret = resolve(path, &in);
	if (ret)
		return ret;
	if (!S_ISDIR(in.mode))
		return -ENOTDIR;
	d = calloc(1, sizeof(*d));
	if (!d)
		return -ENOMEM;
	ret = hmfs_listdir(g_ctx.fs, &in, d);
	if (ret) {
		free(d);
		return ret;
	}
	fi->fh = (uint64_t)(uintptr_t)d;
	return 0;
}

static int h_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
		     off_t off, struct fuse_file_info *fi,
		     enum fuse_readdir_flags flags)
{
	struct hmfs_dir *d = (struct hmfs_dir *)(uintptr_t)fi->fh;
	(void)path;
	(void)flags;
	if (!d)
		return -EBADF;
	for (size_t i = (size_t)off; i < d->n; i++) {
		struct stat st;
		memset(&st, 0, sizeof(st));
		st.st_ino = d->ent[i].ino;
		st.st_mode = dirent_type_mode(d->ent[i].type);
		if (filler(buf, d->ent[i].name, &st, (off_t)(i + 1), 0))
			break;
	}
	return 0;
}

static int h_releasedir(const char *path, struct fuse_file_info *fi)
{
	struct hmfs_dir *d = (struct hmfs_dir *)(uintptr_t)fi->fh;
	(void)path;
	if (d) {
		hmfs_dir_free(d);
		free(d);
		fi->fh = 0;
	}
	return 0;
}

static int h_open(const char *path, struct fuse_file_info *fi)
{
	struct hmfs_inode in;
	int ret = resolve(path, &in);
	if (ret)
		return ret;
	if (S_ISDIR(in.mode))
		return -EISDIR;
	fi->fh = in.ino;
	return 0;
}

static int h_read(const char *path, char *buf, size_t size, off_t off,
		  struct fuse_file_info *fi)
{
	struct hmfs_inode in;
	int ret;

	if (fi && fi->fh)
		ret = hmfs_inode(g_ctx.fs, (uint32_t)fi->fh, &in);
	else
		ret = resolve(path, &in);
	if (ret)
		return ret;

	if (in.encrypted && !g_ctx.opt->raw) {
		static int warned;
		if (!warned) {
			fprintf(stderr,
				"mount.hmfs: '%s' is fscrypt-encrypted; content key is "
				"sealed in the device TEE and cannot be recovered "
				"offline (use -o raw for ciphertext)\n", path);
			warned = 1;
		}
		return -EIO;
	}
	ssize_t n = hmfs_read(g_ctx.fs, &in, buf, size, (uint64_t)off);
	return n < 0 ? (int)n : (int)n;
}

static int h_statfs(const char *path, struct statvfs *st)
{
	(void)path;
	memset(st, 0, sizeof(*st));
	st->f_bsize = HMFS_BLKSIZE;
	st->f_frsize = HMFS_BLKSIZE;
	st->f_blocks = hmfs_block_count(g_ctx.fs);
	st->f_files = 1u << 20;
	st->f_namemax = 255;
	st->f_bfree = 0;
	st->f_bavail = 0;
	return 0;
}

static const struct fuse_operations hmfs_ops = {
	.getattr = h_getattr,
	.readlink = h_readlink,
	.opendir = h_opendir,
	.readdir = h_readdir,
	.releasedir = h_releasedir,
	.open = h_open,
	.read = h_read,
	.statfs = h_statfs,
};

/* -------------------------------------------------------------- queries */

static int do_info(const char *device, const struct hmfs_opts *o)
{
	char err[256], info[1024];
	struct hmfs_fs *fs = hmfs_open(device, o->offset, o->cache_blocks,
					 err, sizeof(err));
	struct hmfs_inode root;
	if (!fs) {
		fprintf(stderr, "mount.hmfs: %s\n", err);
		return 1;
	}
	hmfs_info(fs, info, sizeof(info));
	printf("%s\n", info);
	if (!hmfs_inode(fs, hmfs_root_ino(fs), &root))
		printf("root inode: %u mode=0o%o size=%llu\n", root.ino,
		       root.mode, (unsigned long long)root.size);
	hmfs_close(fs);
	return 0;
}

static int do_ls(const char *device, const char *path, const struct hmfs_opts *o)
{
	char err[256];
	uint32_t ino;
	struct hmfs_inode in;
	struct hmfs_dir d;
	struct hmfs_fs *fs = hmfs_open(device, o->offset, o->cache_blocks,
					 err, sizeof(err));
	if (!fs) {
		fprintf(stderr, "mount.hmfs: %s\n", err);
		return 1;
	}
	if (hmfs_lookup(fs, path, &ino) || hmfs_inode(fs, ino, &in)) {
		fprintf(stderr, "mount.hmfs: no such path %s\n", path);
		hmfs_close(fs);
		return 1;
	}
	if (!S_ISDIR(in.mode)) {
		fprintf(stderr, "mount.hmfs: not a directory: %s\n", path);
		hmfs_close(fs);
		return 1;
	}
	if (hmfs_listdir(fs, &in, &d)) {
		fprintf(stderr, "mount.hmfs: cannot read directory\n");
		hmfs_close(fs);
		return 1;
	}
	for (size_t i = 0; i < d.n; i++)
		printf("%10u %s%s\n", d.ent[i].ino, d.ent[i].name,
		       d.ent[i].name[0] == 'e' && !strncmp(d.ent[i].name, "enc-", 4) ?
		       "  [name encrypted]" : "");
	hmfs_dir_free(&d);
	hmfs_close(fs);
	return 0;
}

static int do_cat(const char *device, const char *path, const struct hmfs_opts *o)
{
	char err[256];
	uint32_t ino;
	struct hmfs_inode in;
	struct hmfs_fs *fs = hmfs_open(device, o->offset, o->cache_blocks,
					 err, sizeof(err));
	if (!fs) {
		fprintf(stderr, "mount.hmfs: %s\n", err);
		return 1;
	}
	if (hmfs_lookup(fs, path, &ino) || hmfs_inode(fs, ino, &in)) {
		fprintf(stderr, "mount.hmfs: no such path %s\n", path);
		hmfs_close(fs);
		return 1;
	}
	if (S_ISDIR(in.mode)) {
		fprintf(stderr, "mount.hmfs: is a directory\n");
		hmfs_close(fs);
		return 1;
	}
	if (in.encrypted && !o->raw) {
		fprintf(stderr, "mount.hmfs: %s is encrypted (use -o raw)\n", path);
		hmfs_close(fs);
		return 1;
	}
	char buf[1 << 20];
	uint64_t off = 0;
	while (off < in.size) {
		size_t want = sizeof(buf);
		if (want > in.size - off)
			want = (size_t)(in.size - off);
		ssize_t n = hmfs_read(fs, &in, buf, want, off);
		if (n < 0) {
			fprintf(stderr, "mount.hmfs: read failed: %s\n", strerror(-(int)n));
			hmfs_close(fs);
			return 1;
		}
		if (n == 0)
			break;
		if (fwrite(buf, 1, (size_t)n, stdout) != (size_t)n) {
			perror("write");
			hmfs_close(fs);
			return 1;
		}
		off += (uint64_t)n;
	}
	hmfs_close(fs);
	return 0;
}

static int do_umount(const char *target)
{
	if (umount2(target, MNT_DETACH) == 0)
		return 0;
	/* fall back to fusermount3 */
	char *argv[] = { "fusermount3", "-uz", (char *)target, NULL };
	execvp(argv[0], argv);
	fprintf(stderr, "mount.hmfs: cannot unmount %s: %s\n", target, strerror(errno));
	return 1;
}

/* ---------------------------------------------------------------- mount */

static int do_mount(const char *device, const char *mountpoint,
		    struct hmfs_opts *o)
{
	char err[256];
	struct fuse_args args = FUSE_ARGS_INIT(0, NULL);
	struct fuse *fuse = NULL;
	struct fuse_session *se;
	char optstr[PATH_MAX + 256];
	int rc = 1;

	/* validate the filesystem before creating the mount */
	g_ctx.fs = hmfs_open(device, o->offset, o->cache_blocks, err, sizeof(err));
	if (!g_ctx.fs) {
		fprintf(stderr, "mount.hmfs: %s\n", err);
		return 1;
	}
	g_ctx.opt = o;

	fuse_opt_add_arg(&args, "mount.hmfs");
	if (o->debug)
		fuse_opt_add_arg(&args, "-d");
	snprintf(optstr, sizeof(optstr),
		 "ro,fsname=%s,subtype=hmfs%s%s%s%s",
		 device,
		 o->default_permissions ? ",default_permissions" : "",
		 o->allow_other ? ",allow_other" : "",
		 o->nonempty ? ",nonempty" : "",
		 o->debug ? ",debug" : "");
	fuse_opt_add_arg(&args, "-o");
	fuse_opt_add_arg(&args, optstr);

	fuse = fuse_new(&args, &hmfs_ops, sizeof(hmfs_ops), &g_ctx);
	if (!fuse) {
		fprintf(stderr, "mount.hmfs: fuse_new failed\n");
		goto out;
	}
	if (fuse_mount(fuse, mountpoint) != 0) {
		fprintf(stderr, "mount.hmfs: cannot mount on %s\n", mountpoint);
		goto out;
	}
	se = fuse_get_session(fuse);
	if (fuse_set_signal_handlers(se) != 0) {
		fprintf(stderr, "mount.hmfs: cannot install signal handlers\n");
		fuse_unmount(fuse);
		goto out;
	}
	if (!o->foreground && fuse_daemonize(0) != 0) {
		fprintf(stderr, "mount.hmfs: cannot daemonize\n");
		fuse_remove_signal_handlers(se);
		fuse_unmount(fuse);
		goto out;
	}
	if (o->debug)
		fprintf(stderr, "mount.hmfs: mounted %s on %s\n", device, mountpoint);
	rc = fuse_loop(fuse) ? 1 : 0;
	fuse_remove_signal_handlers(se);
	fuse_unmount(fuse);
out:
	if (fuse)
		fuse_destroy(fuse);
	fuse_opt_free_args(&args);
	hmfs_close(g_ctx.fs);
	return rc;
}

int main(int argc, char **argv)
{
	struct hmfs_opts o = {
		.offset = 0,
		.cache_blocks = 4096,
		.default_permissions = 1,
		.as_uid = -1,
	};
	const char *pos[4] = { NULL, NULL, NULL, NULL };
	int npos = 0;
	enum { M_MOUNT, M_UMOUNT, M_INFO, M_LS, M_CAT } mode = M_MOUNT;

	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (!strcmp(a, "-o")) {
			if (++i >= argc) {
				fprintf(stderr, "mount.hmfs: -o needs an argument\n");
				return 1;
			}
			if (parse_opts(&o, argv[i]))
				return 1;
		} else if (!strcmp(a, "-f") || !strcmp(a, "--foreground")) {
			o.foreground = 1;
		} else if (!strcmp(a, "-d") || !strcmp(a, "--debug")) {
			o.debug = o.foreground = 1;
		} else if (!strcmp(a, "-u") || !strcmp(a, "--umount")) {
			mode = M_UMOUNT;
		} else if (!strcmp(a, "--info")) {
			mode = M_INFO;
		} else if (!strcmp(a, "--ls")) {
			mode = M_LS;
		} else if (!strcmp(a, "--cat")) {
			mode = M_CAT;
		} else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
			usage(stdout);
			return 0;
		} else if (!strcmp(a, "-V") || !strcmp(a, "--version")) {
			printf("mount.hmfs " HMFS_VERSION "\n");
			return 0;
		} else if (a[0] == '-' && a[1]) {
			fprintf(stderr, "mount.hmfs: unknown option %s\n", a);
			usage(stderr);
			return 1;
		} else {
			if (npos >= 4) {
				fprintf(stderr, "mount.hmfs: too many arguments\n");
				return 1;
			}
			pos[npos++] = a;
		}
	}

	if (mode == M_UMOUNT) {
		if (npos < 1) {
			fprintf(stderr, "mount.hmfs: -u needs a mountpoint\n");
			return 1;
		}
		return do_umount(pos[0]);
	}
	if (mode == M_INFO) {
		if (npos < 1) {
			fprintf(stderr, "mount.hmfs: --info needs a device\n");
			return 1;
		}
		return do_info(pos[0], &o);
	}
	if (mode == M_LS || mode == M_CAT) {
		if (npos < 2) {
			fprintf(stderr, "mount.hmfs: --%s needs <device> <path>\n",
				mode == M_LS ? "ls" : "cat");
			return 1;
		}
		return mode == M_LS ? do_ls(pos[0], pos[1], &o)
				    : do_cat(pos[0], pos[1], &o);
	}

	if (npos < 2) {
		usage(stderr);
		return 1;
	}
	return do_mount(pos[0], pos[1], &o);
}
