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
* Correct handling of the f2fs bitmap bit order (MSB-first) and of the
  checkpoint NAT-bitmap location when `cp_payload > 0` (NAT bitmap first,
  SIT bitmap in the next block).
* Compressed files (`F2FS_COMPR_FL`) round `addrs_per_inode`/`addrs_per_node`
  down to the compression cluster size (861→856, 1018→1016); without this
  every block past ~3.4 MB maps five blocks late and large files read garbage.
* HarmonyOS large-NAT checkpoint layout: the bitmaps start 4 bytes after
  `CP_BITMAP_OFFSET` (private `ckpt_flags` bit 0x2000), which f2fs-tools 1.17
  misses; without this a subset of NAT lookups returns stale blocks.
* Inode validation (footer `nid` check, mode/size/extra-attr sanity) so that
  stale NAT entries from a crashed filesystem fail with `EIO` instead of being
  parsed as garbage or crashing the daemon.
* Self-contained test suite (`tests/run.sh`).
* Documentation: architecture, on-disk format, HarmonyOS encryption analysis,
  man page.
