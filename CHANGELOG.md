# Changelog

## 0.1.0 (2026-12-06)

Initial release.

* Read-only FUSE driver for HarmonyOS hmfs (f2fs fork) volumes.
* Works around the `device_alias` mount restriction without the kernel driver.
* On-disk reader: superblock, checkpoint selection, NAT with double-buffer
  bitmap, checkpoint NAT journal (compacted and normal summary layouts), inodes,
  direct/indirect/double-indirect node blocks, inline data, inline dentries.
* FUSE: getattr, readdir, open/read, readlink, statfs; block/inode/directory
  LRU caches; path resolution with `enc-<hex>` name escaping.
* Command line: mount helper (`mount.hmfs`, `mount -t hmfs`), `-u`,
  `--info`, `--ls`, `--cat`.
* Options: `allow_other`, `uid=`, `offset=`, `nonempty`, `raw`, `cache=`,
  `cache_blocks=`, `default_permissions`, `foreground`, `debug`.
* Self-contained test suite (`tests/run.sh`).
* Documentation: architecture, on-disk format, HarmonyOS encryption analysis,
  man page.
