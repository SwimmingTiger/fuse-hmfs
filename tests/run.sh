#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Self-contained test for mount.hmfs.
#
#   sudo sh tests/run.sh            # full test (creates a loop-mounted f2fs image)
#   sh tests/run.sh                 # query-only tests if not root
#
# Optional: HMFS_TEST_DEV=/dev/nvme1n1p118 sh tests/run.sh  -- also test a real
#           HarmonyOS userdata partition (read-only).
set -eu

BIN=${BIN:-$(pwd)/mount.hmfs}
[ -x "$BIN" ] || { echo "build first: make"; exit 1; }

pass=0; fail=0
ok()   { pass=$((pass+1)); printf '  ok   %s\n' "$*"; }
bad()  { fail=$((fail+1)); printf '  FAIL %s\n' "$*"; }
need() { command -v "$1" >/dev/null 2>&1 || { echo "skip: $1 not found"; exit 0; }; }

TMP=$(mktemp -d /tmp/hmfs-test-XXXXXX)
IMG="$TMP/img.f2fs"
SRC="$TMP/src"
MNT="$TMP/mnt"
mkdir -p "$SRC" "$MNT"
cleanup() {
	mountpoint -q "$MNT" 2>/dev/null && umount "$MNT" 2>/dev/null || true
	mountpoint -q "$TMP/mnt2" 2>/dev/null && umount "$TMP/mnt2" 2>/dev/null || true
	rm -rf "$TMP"
}
trap cleanup EXIT INT TERM

echo "== query mode on a real device (optional) =="
if [ -n "${HMFS_TEST_DEV:-}" ] && [ -e "$HMFS_TEST_DEV" ]; then
	"$BIN" --info "$HMFS_TEST_DEV" | grep -q blocksize= && ok "info on $HMFS_TEST_DEV" || bad "info on $HMFS_TEST_DEV"
	"$BIN" --ls "$HMFS_TEST_DEV" / >/dev/null && ok "ls / on $HMFS_TEST_DEV" || bad "ls / on $HMFS_TEST_DEV"
else
	echo "  (set HMFS_TEST_DEV=/dev/... to test a real partition)"
fi

if [ "$(id -u)" -ne 0 ]; then
	echo "== loop-image test skipped (needs root for mkfs/loop mount) =="
	echo "PASS=$pass FAIL=$fail"
	[ "$fail" -eq 0 ]
	exit
fi

need mkfs.f2fs
need mountpoint

echo "== build a throwaway f2fs image =="
truncate -s 256M "$IMG"
mkfs.f2fs -f -q "$IMG" >/dev/null 2>&1 || { echo "mkfs.f2fs failed"; exit 1; }
mount -o loop "$IMG" "$MNT"

printf 'hello hmfs\n' > "$MNT/hello.txt"
printf 'nested\n' > "$MNT/dir.txt" 2>/dev/null || true
mkdir -p "$MNT/dir/sub"
printf 'deep file\n' > "$MNT/dir/sub/deep.txt"
: > "$MNT/empty"
ln -s hello.txt "$MNT/link"

head -c 131072 /dev/urandom > "$SRC/rand.bin"
cp "$SRC/rand.bin" "$MNT/rand.bin"
# 3 MiB crosses the direct-node boundary and exercises indirect nodes
head -c 3145728 /dev/urandom > "$SRC/big.bin"
cp "$SRC/big.bin" "$MNT/dir/big.bin"

umount "$MNT"
ok "image created and unmounted"

echo "== read-only queries =="
"$BIN" --info "$IMG" | grep -q "blocksize=4096" && ok "--info" || bad "--info"

"$BIN" --cat "$IMG" /hello.txt > "$TMP/hello.out"
printf 'hello hmfs\n' > "$TMP/hello.exp"
cmp -s "$TMP/hello.out" "$TMP/hello.exp" && ok "--cat small file" || bad "--cat small file"

"$BIN" --cat "$IMG" /rand.bin > "$TMP/rand.out"
cmp -s "$TMP/rand.out" "$SRC/rand.bin" && ok "--cat 128K random file" || bad "--cat 128K random file"

"$BIN" --cat "$IMG" /dir/big.bin > "$TMP/big.out"
cmp -s "$TMP/big.out" "$SRC/big.bin" && ok "--cat 3M file (indirect nodes)" || bad "--cat 3M file (indirect nodes)"

"$BIN" --cat "$IMG" /dir/sub/deep.txt | grep -q 'deep file' && ok "nested path" || bad "nested path"

"$BIN" --ls "$IMG" / | grep -q ' hello.txt$' && ok "--ls lists names" || bad "--ls lists names"

echo "== FUSE mount =="
MNT2="$TMP/mnt2"
mkdir -p "$MNT2"
if "$BIN" "$IMG" "$MNT2" -o allow_other,uid="$(id -u)"; then
	sleep 0.3
	cmp -s "$MNT2/rand.bin" "$SRC/rand.bin" && ok "read via FUSE" || bad "read via FUSE"
	cmp -s "$MNT2/dir/big.bin" "$SRC/big.bin" && ok "read 3M via FUSE" || bad "read 3M via FUSE"
	[ "$(readlink "$MNT2/link")" = "hello.txt" ] && ok "symlink" || bad "symlink"
	"$BIN" -u "$MNT2" >/dev/null 2>&1 || umount "$MNT2" 2>/dev/null || true
	ok "unmount"
else
	bad "FUSE mount"
fi

echo
echo "PASS=$pass FAIL=$fail"
[ "$fail" -eq 0 ]
