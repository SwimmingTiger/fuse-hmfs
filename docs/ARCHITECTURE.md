# Architecture

```
                 +-------------------------------+
 mount.hmfs ---> | main.c: CLI, mount helper,    |
                 |         FUSE operations       |
                 +---------------+---------------+
                                 |  hmfs_* API
                 +---------------v---------------+
                 | hmfs.c: on-disk reader        |
                 |  superblock / checkpoint      |
                 |  NAT + NAT journal            |
                 |  inodes, nodes, dentries      |
                 |  block / inode / dir caches   |
                 +---------------+---------------+
                                 |  pread(2)
                 +---------------v---------------+
                 | device or disk image (O_RDONLY)
                 +-------------------------------+
```

## Layers

`main.c` is deliberately thin:

* argument/option parsing (`-o` list, mount(8) conventions),
* the three scriptable sub-commands (`--info`, `--ls`, `--cat`),
* FUSE callbacks, which translate paths into `hmfs_inode` lookups and call into
  the reader.

`hmfs.c` owns everything that knows about the disk format and never calls back
into FUSE.  It is usable as a small library (`hmfs_open`, `hmfs_inode`,
`hmfs_lookup`, `hmfs_read`, `hmfs_listdir`).

## Mount lifecycle

1. The device/image is opened and the filesystem is fully validated
   (superblock, checkpoint selection, NAT bitmap, NAT journal) **before** the
   mount is created.  Bad input therefore produces a message and a non-zero
   exit status instead of a half-mounted filesystem.
2. `fuse_new()` + `fuse_mount()` create the mount.
3. Unless `-f`/`foreground` is given, `fuse_daemonize(0)` detaches: the parent
   (the one `mount(8)` is waiting on) exits, the child keeps serving.  This is
   what makes `mount.hmfs` behave like a normal mount helper.
4. `fuse_loop()` serves requests until unmount; then the device is closed.

`mount.hmfs -u` tries `umount2(MNT_DETACH)` and falls back to
`fusermount3 -uz`.

## Caches

All three caches are LRU lists with hash bucket chains, protected by one mutex.
They always copy data out while holding the lock, so no pointer ever escapes.

| Cache | Key | Default capacity | Purpose |
|---|---|---|---|
| block | block number | 4096 blocks (16 MiB) | every metadata/data block read |
| inode | inode number | 512 entries (2 MiB) | parsed inode + raw inode block |
| directory | inode number | 64 directories | parsed, name-escaped dirents |

`-o cache_blocks=N` / `-o cache=MiB` changes the block cache.  Cached blocks are
copied (`memcpy`) to the caller, which keeps the locking trivial; the cost is
negligible compared to the `pread` it avoids.

Sequential reads are one `pread` per 4 KiB block, which measured ~145 MB/s on a
real disk.  There is no readahead yet; a simple one-block lookahead would
roughly double throughput on spinning media and is an easy contribution.

## Path resolution

`hmfs_lookup("/a/b/c")` walks components from the root inode:

```
for each component:
    read directory inode (inode cache)
    list its entries (directory cache)
    compare the escaped name
```

Names are compared in their **kernel-facing escaped form**: plain UTF-8 names
are unchanged, everything else (non-UTF-8, embedded NUL, `/`) becomes
`enc-<hex>`.  This is exactly what `readdir()` hands to the kernel, so lookups
of names produced by `ls` always succeed.

`getattr`/`open` are the hot path for tools like `find`: they walk the path each
time.  Directory and inode caches keep that cheap (a typical lookup is a hash
hit plus a linear scan of one directory's entry array).

## FUSE operations

| op | notes |
|---|---|
| `getattr` | resolve path, fill `struct stat` from the inode (with optional `uid=` remap) |
| `readdir` | `opendir` materialises the whole directory once, `readdir` walks it with an index offset |
| `open` | stores the inode number in `fi->fh`, so `read` needs no path walk |
| `read` | calls `hmfs_read`; encrypted inode → `EIO` unless `-o raw` |
| `readlink` | fast symlinks are inline data; content is read with the normal path |
| `statfs` | block size and total block count from the superblock |

No write operations are registered at all: the kernel will reject them with
`EROFS` (and the mount is additionally marked `ro`).

## Threading

libfuse runs the loop single-threaded (`fuse_loop`).  The caches are nevertheless
mutex-protected so that using `hmfs.c` from a multi-threaded embedding is safe.
Switching to `fuse_loop_mt` is a one-line change and is on the roadmap.

## Error model

* `hmfs_*` functions return `0`/`-errno`.
* `main.c` maps those to FUSE return codes directly.
* A missing/zero NAT entry is treated as a hole (`ENOENT` for inodes, zeros for
  file data), which matches how f2fs represents deleted/never-written blocks.

## Why not use `f2fs-tools` as a library?

The reference `dump.f2fs` can read this filesystem, but it is a batch dumper: it
walks the whole tree, refuses to output encrypted files, and cannot serve random
reads.  Implementing the format directly keeps `mount.hmfs` small, lets us
control caching and error semantics, and avoids shipping GPL code from another
project.  `f2fs-tools` is still used in the test suite as an independent
reference when comparing extracted bytes.
