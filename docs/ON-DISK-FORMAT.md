# On-disk format notes

Everything below is little-endian, block size = 4096 bytes, and was verified
against a real HarmonyOS PC `userdata` image.  This document records the
*non-obvious* parts — the ones that cost time to figure out.

The base format is f2fs; HarmonyOS calls its fork **hmfs** and keeps the f2fs
on-disk layout, adding the `device_alias` feature and a private extension to the
fscrypt inode context (see the last section).

## Superblock (`offset 1024`, 3072 bytes, magic `0xF2F52010`)

| offset | field |
|---|---|
| 0 | magic |
| 4 / 6 | major / minor version |
| 16 | log2(block size) |
| 20 | log2(blocks per segment) |
| 36 | block count (u64) |
| 48 | segment count |
| 52/56/60/64/68 | segment count for ckpt / sit / nat / ssa / main |
| 72/76/80/84/88/92 | segment0 / cp / sit / nat / ssa / main block addresses |
| 96/100/104 | root / node / meta inode numbers |
| **1664** | `cp_payload` |
| **2180** | `feature` flags |
| 2184 | `encryption_level` |

Two gotchas:

* `volume_name` is `__le16[512]`, i.e. **1024 bytes**, not 512 — this shifts
  everything after it by 512 bytes.  A wrong `feature` offset silently produces
  a bogus feature list (e.g. "flexible_inline_xattr" on a filesystem that does
  not have it), which then breaks inline-xattr accounting.
* The superblock is a fixed 3072-byte structure, so the CRC lives at 0xFFC of
  the block.

## Checkpoint

Two packs, at `cp_blkaddr` and `cp_blkaddr + blocks_per_seg`; pick the one with
the higher `checkpoint_ver` (offset 0).

| offset | field |
|---|---|
| 0 | checkpoint version (u64) |
| 36 | `cur_node_segno[8]` (8 × u32) |
| 68 | `cur_node_blkoff[8]` (8 × u16) |
| 84 | `cur_data_segno[8]` |
| 116 | `cur_data_blkoff[8]` |
| **132** | `ckpt_flags` |
| 136 | `cp_pack_total_block_count` |
| **140** | `cp_pack_start_sum` |
| 144 | valid node count |
| 148 | valid inode count |
| 152 | next free nid |
| **156** | `sit_ver_bitmap_bytesize` |
| **160** | `nat_ver_bitmap_bytesize` |
| 164 | checksum offset |
| 168 | elapsed time |
| 176 | `alloc_type[16]` |
| **192** | `sit_nat_version_bitmap[]` |

Notes:

* The arrays are `MAX_ACTIVE_NODE_LOGS = MAX_ACTIVE_DATA_LOGS = 8` and
  `MAX_ACTIVE_LOGS = 16` — that is what makes the struct 192 bytes and the
  bitmap start at **192**.
* The version bitmap is contiguous from offset 192 and **spills into the
  following payload blocks** of the same pack.  Read
  `ceil((192 + sit_size + nat_size) / 4096)` blocks from the pack base.
* SIT bitmap = first `sit_ver_bitmap_bytesize` bytes, NAT bitmap =
  the next `nat_ver_bitmap_bytesize` bytes.
* `cp_flags & 0x4` (`CP_COMPACT_SUM_FLAG`) selects the *compacted* summary
  layout used by the NAT journal (see below).

## NAT

```
nat_block(nid) = nat_blkaddr
               + (nid / 455 / blocks_per_seg) * blocks_per_seg * 2
               + (nid / 455) % blocks_per_seg
               + (bit_set(nat_bitmap, nid / 455) ? blocks_per_seg : 0)
entry = nat_block + (nid % 455) * 9      /* version u8, ino u32, blkaddr u32 */
```

The `+ blocks_per_seg` term is the *second copy* of the NAT block; which copy is
current is recorded in the checkpoint bitmap.  Ignoring it works on some images
and fails mysteriously on others.

### Bitmap bit order (easy to get wrong)

f2fs bitmaps are **most-significant-bit first inside each byte**:

```
bit(nr) = (p[nr >> 3] >> (7 - (nr & 7))) & 1
```

This is the convention of `f2fs_test_bit()` in both the kernel and
f2fs-tools — it is *not* the usual little-endian `test_bit()` encoding.  Using
the LSB-first convention silently selects the wrong NAT copy for a small number
of inodes, which then parse as garbage (and can crash a naive reader).

### Where the NAT version bitmap lives

Depends on the checkpoint layout (see `__bitmap_ptr()` in f2fs):

| condition | NAT bitmap | SIT bitmap |
|---|---|---|
| large-NAT layout | `ckpt + 196` (4 bytes at 192 are reserved/CRC) | immediately after the NAT bitmap |
| `cp_payload == 0` | `ckpt + 192 + sit_ver_bitmap_bytesize` | `ckpt + 192` |

Mainline f2fs marks the large-NAT layout with `CP_LARGE_NAT_BITMAP_FLAG`
(0x400) and checks `checksum_offset == CP_BITMAP_OFFSET` (192) before adding the
4-byte skip.  **HarmonyOS does not set 0x400**; on the reference image
`ckpt_flags = 0x2044`, i.e. a private bit 0x2000 marks the same layout and
`checksum_offset == 192`, so the bitmaps start at **196**.  The sizes confirm it:
this image has `nat_ver_bitmap_bytesize = 13312`, which cannot start at 192
without overlapping the SIT bitmap in the next block.

Practical consequence: f2fs-tools 1.17 does not know about 0x2000, reads the
bitmaps at 192 and therefore selects the *stale* copy of a subset of NAT blocks.
It then reports `Invalid sit bitmap` for perfectly good inodes.  Do not treat
those messages as authoritative on HarmonyOS images.

HarmonyOS images normally have `cp_payload > 0` (e.g. 3), so the NAT bitmap
starts **right after the 192-byte checkpoint struct**, not after the SIT bitmap.
A reader that assumes "SIT first" misplaces every NAT bit.

### Case study: the 4-byte bitmap offset

The first version of this reader started the NAT bitmap at 192 for every image.
On the reference HarmonyOS image that shifted the bitmap by 4 bytes and made a
subset of NAT lookups select the stale copy.  Symptoms: ~800 `EIO`s while
walking the tree, and `f2fs-tools` "confirmed" them with `Invalid sit bitmap`
because it makes the same mistake (unknown 0x2000 flag).

Evidence that 196 is correct and 192 is not:

* for the affected inodes, the 192 copy points at a block that is free or has
  been reused (its footer `nid` does not match), while the 196 copy has a valid
  footer and a sane mode;
* with the bitmap at 196, **10/10** sampled "broken" entries resolve to live
  directories with hundreds of children each, and **8/8** known-good inodes
  still resolve; with 192 only 4/10 do;
* the directory in question (`shader_cache/.../super_cache`) has 64 shard
  directories of identical shape — having 11 of them point at freed blocks is
  not a plausible filesystem state;
* `nat_ver_bitmap_bytesize = 13312` cannot start at 192 without overlapping the
  SIT bitmap, so the 192 layout is arithmetically impossible for this image.

Genuine stale entries can still exist after a crash, and `mount.hmfs` validates
`footer.nid == nid` to avoid parsing unrelated block content — but they are not
what produced the original error storm.

### NAT journal

Recent updates may not be in the NAT area at all; they live in the checkpoint's
hot-data summary (f2fs journals NAT and SIT deltas there).

* compacted summary (`cp_flags & 0x4`): block at
  `cp_base + cp_pack_start_sum`, journal at **offset 0**;
* normal summary: same block address, journal at **offset 3584**
  (`512 * 7` summary entries).

Journal layout: `u16 n_nats`, then `n_nats` × 13-byte entries
(`u32 nid`, `u8 version`, `u32 ino`, `u32 blkaddr`).  Maximum 38 entries.

The journal must be consulted **before** the NAT blocks.  On a freshly created
image this is the only place the root inode exists, which is why a reader that
skips it cannot even list `/`.

## Inode

`i_addr` starts at **offset 360** of the inode block, `i_nid[5]` at 4052, the
node footer at 4072.

```
360:  __le32 i_addr[923]
4052: __le32 i_nid[5]
4072: footer { nid, ino, flag, cp_ver(u64), next_blkaddr }
```

* With `F2FS_EXTRA_ATTR` (0x20): `extra_isize = u16@360 / 4` (12 for the usual
  48-byte extra area) and the data pointers start at `i_addr[extra]`.
* With `F2FS_INLINE_XATTR` (0x01) — or inline dentry (0x04) — and *without*
  the `flexible_inline_xattr` feature, the **last 50 entries** of `i_addr` are
  the inline xattr area.  The data-pointer count is therefore
  `923 - extra - inline_xattr`.  (This is why an inode can have
  `i_addr[12]` valid *and* an inline xattr at the same time.)
* Inline data lives at `i_addr[extra + 1]`, up to
  `4 * (923 - inline_xattr - extra - 1)` bytes.

Data block for logical block `n`:

1. `n < addrs_per_inode` → `i_addr[extra + n]`
2. next `1018` → `i_nid[0]` direct node
3. next `1018` → `i_nid[1]`
4. next `1018 × 1018` → `i_nid[2]` / `i_nid[3]` indirect
5. next `1018³` → `i_nid[4]` double indirect

Node block address = NAT entry of the nid.  `0` and `0xFFFFFFFF-3..` are holes /
`NEW_ADDR`-style sentinels.

## Directory entries

Block layout:

```
0    : bitmap[SIZE_OF_DENTRY_BITMAP]   (27 bytes for 214 entries)
27   : reserved[3]
30   : struct f2fs_dir_entry[214]       (11 bytes each: hash u32, ino u32,
                                         name_len u16, file_type u8)
2384 : filename[214][8]
```

**The bitmap is per 8-byte name slot, not per entry.**  A name of length
`L` occupies `ceil(L/8)` slots; every occupied slot has its bit set, but only
the first slot's `name_len` is non-zero.  Continuation slots have
`name_len = 0`.

Skipping that detail makes a parser emit one bogus empty entry per name slot —
this is exactly why stock `dump.f2fs` listing output contains hundreds of blank
lines and inflated entry counts.  `mount.hmfs` skips `name_len == 0`.

Inline dentry directories (`F2FS_INLINE_DENTRY`) use the same layout, but the
entry count is

```
nr      = max_inline_len * 8 / (19 * 8 + 1)
bitmap  = (nr + 7) / 8
reserved= max_inline_len - (19 * nr + bitmap)
dentry  = base + bitmap + reserved
names   = dentry + 11 * nr
```

## Name escaping

HarmonyOS encrypts filenames in some directories (fscrypt).  The stored bytes
are raw ciphertext — not valid UTF-8, sometimes containing NUL or `/`.  The
kernel refuses such names, so `mount.hmfs` maps them to `enc-<hex>`:

* printable UTF-8 without `/` or NUL → unchanged;
* anything else → `enc-` + lowercase hex of the raw bytes.

The mapping is stable, so `readdir()` and path lookups agree.

## fscrypt context (harmony-specific)

HarmonyOS stores an **108-byte** value in the `c` xattr (index 9) of encrypted
inodes, instead of the standard 28-byte fscrypt v1 context:

```
01 01 04 03                          version=1, contents mode, filenames mode, flags
3c5a41b0a4a9f4af                     master key descriptor (8 bytes)
ec55f8af...19409b23                  per-inode nonce (16 bytes)
5adac06d...99560486                  80-byte HarmonyOS extension
```

The trailing 80 bytes differ per file and are not decryptable with the recovery
key; they are part of the TEE-bound key wrapping.  `mount.hmfs` only reads the
descriptor/nonce for reporting and treats the inode as "encrypted" based on the
`FADVISE_ENCRYPT_BIT` in `i_advise`.

## device_alias

`feature & 0x8000` means the filesystem was created with `device_alias`
(multi-device f2fs).  Stock kernels refuse to mount such a filesystem with

```
Device aliasing requires a multi-device configuration
```

On single-disk HarmonyOS PCs the aliased blocks are inside the same partition,
so a reader that ignores the feature reads the same data the kernel would.  The
flag is accepted and reported, but a genuinely multi-device image is not
supported (the extra device's offset is not stored in the superblock we read).
