# mount.hmfs

`mount.hmfs` is a **read-only FUSE driver for HarmonyOS PC "hmfs" volumes** —
the f2fs-derived filesystem used for `/data` (`userdata`) on HarmonyOS PCs and
2-in-1 devices.  It is meant for **data recovery**: plug a broken device's SSD
into a Linux box, point `mount.hmfs` at the `userdata` partition (or at a disk
image), and browse the filesystem like an ordinary directory.

It works **without the kernel's f2fs driver**, which is required here because
HarmonyOS formats `userdata` with the f2fs `device_alias` feature and stock
kernels refuse to mount it:

```
F2FS-fs (nvme1n1p118): Device aliasing requires a multi-device configuration
```

`mount.hmfs` implements the on-disk format in user space instead, so that error
is irrelevant.

```
$ sudo mount -t hmfs /dev/nvme1n1p118 /mnt/hmfs -o ro,allow_other
$ ls /mnt/hmfs/service/el0
$ qemu-img info "/mnt/hmfs/service/el0/.../img/vm.qcow2"
```

## Highlights

* **Read-only by construction** — the device is opened `O_RDONLY` and never
  written to.  Safe to use on evidence disks.
* **No kernel f2fs needed** — parses superblock, checkpoint, NAT (including the
  in-checkpoint NAT journal), inodes, direct/indirect/double-indirect nodes and
  inline data/dentry entries itself.
* **Random access** — files are read on demand, so you can inspect a 500 GiB
  VM image without copying it first (`qemu-img`, `qemu-nbd`, `dd skip=` all work).
* **Browsable encrypted trees** — directories protected by HarmonyOS fscrypt
  are listed; encrypted filenames are shown as `enc-<hex>` and reading their
  content returns `EIO` (the class key is sealed in the device TEE — see
  [docs/HARMONYOS-ENCRYPTION.md](docs/HARMONYOS-ENCRYPTION.md)).  `-o raw`
  returns the ciphertext instead.
* **Small and dependency-light** — C11 + libfuse3 + pthreads.
* **Works as a real mount helper** — install it as `mount.hmfs` and
  `mount -t hmfs …` / `umount` just work.

## Build

Requirements: a C compiler, `make`, `pkg-config`, and libfuse3 development
files (`fuse3` on Debian/Ubuntu/Arch, `fuse3-devel` on Fedora/openSUSE).

```sh
make
sudo make install        # installs mount.hmfs + man page (PREFIX=/usr/local)
```

## Usage

### Mount

```sh
sudo mount.hmfs <device-or-image> <mountpoint> [-o options]
```

Examples:

```sh
# HarmonyOS PC userdata partition
sudo mount.hmfs /dev/nvme1n1p118 /mnt/hmfs -o allow_other,uid=1000

# a whole-disk image, partition starts at 1 MiB
sudo mount.hmfs disk.img /mnt/hmfs -o offset=1048576

# via mount(8)
sudo mount -t hmfs /dev/nvme1n1p118 /mnt/hmfs -o ro,allow_other
```

### Unmount

```sh
sudo mount.hmfs -u /mnt/hmfs
# or: umount /mnt/hmfs / fusermount3 -u /mnt/hmfs
```

### Query without mounting

Handy for scripting and for checking that the partition is what you think it is:

```sh
mount.hmfs --info /dev/nvme1n1p118          # superblock/checkpoint summary
mount.hmfs --ls   /dev/nvme1n1p118 /        # list a directory
mount.hmfs --cat  /dev/nvme1n1p118 /path/to/file > out.bin
```

## Options

Options are passed with `-o`, comma separated (mount(8) style).

| Option | Meaning |
|---|---|
| `allow_other` | let other users access the mount (needed when mounting as root) |
| `uid=N` | present every file as owned by uid `N` and add read bits (convenient for browsing) |
| `offset=N` | byte offset of the f2fs partition inside a device/image |
| `nonempty` | allow mounting over a non-empty directory |
| `raw` | return ciphertext when reading encrypted files |
| `cache_blocks=N` | block-cache size in 4 KiB blocks (default 4096 = 16 MiB) |
| `cache=MiB` | same, in MiB |
| `default_permissions` | let the kernel enforce mode bits (default) |
| `nodefault_permissions` | do not enforce mode bits |
| `foreground`, `-f` | stay in the foreground (for debugging) |
| `debug`, `-d` | libfuse debug output, implies foreground |

Unknown options are ignored with a warning, so `mount -t hmfs … -o rw` and other
util-linux boilerplate won't break.

## What you can and cannot recover

| Area | Behaviour |
|---|---|
| `/service/el0/**`, unencrypted EL1 directories | **plaintext**, fully readable |
| fscrypt-protected directories (`/service/el1/*`, `/service/el2/*`, `/data/app/el2/**`, …) | tree is browsable, filenames appear as `enc-<hex>`, file contents fail with `EIO` |
| `-o raw` | ciphertext is returned for analysis / external tooling |

`mount.hmfs` deliberately does **not** attempt to break encryption.  On
HarmonyOS, the fscrypt class keys are wrapped by the device's TEE/HUKS and are
bound to the SoC; a recovery key can only be used *on the device*.  See
[docs/HARMONYOS-ENCRYPTION.md](docs/HARMONYOS-ENCRYPTION.md) for the full
analysis, including the one part that *is* decryptable offline (the escrowed
enterprise recovery key).

## Tested

Self-contained test (creates a throwaway f2fs image, writes files, reads them
back through both the query API and a real FUSE mount):

```sh
sudo sh tests/run.sh
```

Validated against a real HarmonyOS PC disk image (`/dev/nvme1n1p118`):

* `recovery_key_service.xml` (26 021 bytes) — byte-identical to an independent
  extraction with the reference `f2fs-tools`;
* two fscrypt-encrypted samples — ciphertext byte-identical (block mapping is
  correct);
* `sec_discard` (16 KiB) — sha256 identical;
* a 485 GB `vm.qcow2` — `qemu-img info` reports 512 GiB, `corrupt: false`;
* sequential read throughput ~145 MB/s on a SATA-class SSD.

## Project layout

```
src/hmfs.c        on-disk format reader (caches, NAT, inodes, dentries, reads)
src/hmfs.h        reader API
src/main.c        CLI, mount helper, FUSE operations
docs/             architecture, on-disk format, HarmonyOS encryption notes
man/              mount.hmfs(8)
tests/run.sh      self-contained test
```

## Status and limitations

* Read-only.  No write support is planned (would be dangerous on recovery media).
* `device_alias` is accepted but the alias device is assumed to live inside the
  same partition (true for single-disk HarmonyOS PCs).  Multi-device f2fs images
  are not supported.
* Only 4 KiB block size is supported (the HarmonyOS default).
* The checkpoint NAT journal is honoured; the SIT/journal roll-forward for
  *data* blocks is not needed for reading.
* Compressed files (`F2FS_COMPR_FL` with `i_compr_blocks > 0`) are not
  decompressed yet.  On current HarmonyOS images the flag is set on every inode
  but compression is not actually applied, so files read normally.
* No xattrs, ACLs, quotas or fs-verity information is exposed.

## Troubleshooting

* **`Transport endpoint is not connected`** — the FUSE daemon died (or was
  killed).  `sudo mount.hmfs -u <dir>` to clean the mount, then mount again.
* **`EIO` on some `stat`/`find` entries** — on HarmonyOS images this usually
  means the reader missed the 4-byte bitmap offset (see
  `docs/ON-DISK-FORMAT.md`); `f2fs-tools` makes the same mistake and prints
  `Invalid sit bitmap`.  Genuine stale entries after a crash are also possible
  but much rarer.
* **`EIO` when reading a file** — it is fscrypt-encrypted; content keys are in
  the device TEE.  Use `-o raw` to get the ciphertext.
* **Log noise** — the mount helper logs to `/tmp/hmfs-fuse.log` when started via
  `mount.hmfs` in the foreground with `-d`.

Contributions welcome — see [CONTRIBUTING.md](CONTRIBUTING.md).

## License

GPL-2.0-or-later.  The on-disk structures are derived from the f2fs on-disk
layout (Linux kernel / f2fs-tools, GPL-2.0).  See [COPYING](COPYING).

---

## 中文速览

`mount.hmfs` 是一个**只读的 FUSE 驱动**，用来在 Linux 上直接挂载鸿蒙 PC 的
`userdata`（HMFS，f2fs 分支）。它自己解析 f2fs 的磁盘结构，因此绕开了内核
因为 `device_alias` 特性而拒绝挂载的问题，也不会往盘里写任何东西。

```sh
make && sudo make install

sudo mount.hmfs /dev/nvme1n1p118 /mnt/hmfs -o allow_other,uid=1000
ls /mnt/hmfs/service/el0
qemu-img info "/mnt/hmfs/service/el0/.../vm.qcow2"   # 不用先拷 485G
sudo mount.hmfs -u /mnt/hmfs

# 也支持 mount(8)：
sudo mount -t hmfs /dev/nvme1n1p118 /mnt/hmfs -o ro,allow_other
```

能读明文区（`/service/el0/**` 等）；被 fscrypt 加密的目录能浏览、文件名显示成
`enc-<hex>`、正文读取返回 `EIO`（类密钥在设备 TEE 里，离线拿不到；加 `-o raw`
可以导出密文）。完整的中文分析见仓库外的 `分析报告.md`，或
[docs/HARMONYOS-ENCRYPTION.md](docs/HARMONYOS-ENCRYPTION.md)。
