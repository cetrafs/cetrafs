#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# fsck checks stat's block count against what the record holds
#
# An inode record's `blocks` (512-byte sectors, what stat(2) reports)
# is, by every kernel writer: the length of every extent, written or
# preallocated, plus every external tree block (index and leaf), times
# eight. The xattr block is not counted. fsck walked the whole tree and
# never compared, so a record claiming any count at all was clean.
#
# Every shape the kernel writes is covered: a plain file, a tree spilled
# to depth 1, a file with an xattr block, a preallocated file, a
# directory and a symlink. Each is first required to be clean as the
# kernel left it (the negative control, and the check that the kernel
# and fsck agree on the definition), then given a wrong count: fsck must
# name that inode and exit nonzero, `-r` must restore the counted value,
# and a second fsck must be clean.
#
# DISCRIMINATION: CETRAFS_FSCK_TEST_BLOCKS_UNCHECKED=1, the old pass, is
# clean over the same wrong count.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
IPOKE="$(ct_helper inode_block_poke)"
FSCK="$ROOT/userspace/fsck.cetra"

IMG="$(ct_image 560 fsckblk)"
DEV="$(ct_loop "$IMG")"
MNT="$(ct_mnt fsckblk)"
ct_mkfs_small "$DEV" >/dev/null
ct_track mnt "$MNT"
ct_mount "$DEV" "$MNT"
require_cetrafs_mount "$MNT"

dd if=/dev/urandom of="$MNT/plain" bs=4096 count=24 status=none
# Strided: one extent per block, more than the four inline slots.
python3 -I - "$MNT/spilled" <<'PY'
import os, sys
fd = os.open(sys.argv[1], os.O_CREAT | os.O_WRONLY, 0o644)
for i in range(30):
    os.pwrite(fd, os.urandom(4096), i * 2 * 4096)
os.fsync(fd); os.close(fd)
PY
dd if=/dev/urandom of="$MNT/xattr" bs=4096 count=3 status=none
python3 -I -c 'import os,sys; os.setxattr(sys.argv[1], "user.k", b"v" * 64)' "$MNT/xattr"
fallocate -l $((40 * 4096)) "$MNT/prealloc"
# Buffered writes into a preallocation, every other block: the close's
# conversion splits the extent past the four inline slots, so the tree
# grows a leaf at the conversion -- which the in-core count missed, and
# the record was published a leaf short.
python3 -I - "$MNT/convsplit" <<'PY'
import os, sys
fd = os.open(sys.argv[1], os.O_CREAT | os.O_RDWR, 0o644)
os.posix_fallocate(fd, 0, 32 * 4096)
os.fsync(fd)
for i in range(0, 32, 2):
    os.pwrite(fd, os.urandom(4096), i * 4096)
os.close(fd)
PY
mkdir "$MNT/dir"
for i in $(seq 1 100); do : >"$MNT/dir/entry_with_a_long_name_$i"; done
ln -s "$(printf 't%.0s' $(seq 1 200))" "$MNT/symlink"
sync
declare -A INO
for n in plain spilled xattr prealloc convsplit dir symlink; do INO[$n]="$(stat -c %i "$MNT/$n")"; done
STATB="$(stat -c %b "$MNT/convsplit")"
ct_umount "$MNT"
blockdev --flushbufs "$DEV"

# The setup produced each shape it is about to test.
ext() { "$IPOKE" "$IMG" extents "${INO[$1]}" 2>/dev/null | head -1; }
grep -q 'depth=1' <<<"$(ext spilled)" || { fail "setup: the strided file did not spill: $(ext spilled)"; ct_exit; }
grep -q 'depth=1' <<<"$(ext convsplit)" || { fail "setup: the converted file did not spill: $(ext convsplit)"; ct_exit; }
XB="$("$IPOKE" "$IMG" xattrblk "${INO[xattr]}" 2>/dev/null | grep -o '[0-9]\+' | tail -1)"
[ -n "$XB" ] && [ "$XB" != 0 ] || { fail "setup: the xattr file has no xattr block ($XB)"; ct_exit; }
for n in plain spilled xattr prealloc convsplit dir symlink; do
    B="$("$IPOKE" "$IMG" blocks "${INO[$n]}")"
    [ -n "$B" ] && [ "$B" -gt 0 ] || { fail "setup: $n holds no blocks ($B)"; ct_exit; }
done
pass "setup: seven shapes, two spilled to depth 1, one with an xattr block"
[ "$STATB" = "$("$IPOKE" "$IMG" blocks "${INO[convsplit]}")" ] &&
    pass "stat's count for the split conversion is the one the record carries ($STATB)" ||
    fail "stat said $STATB for the split conversion, the record says $("$IPOKE" "$IMG" blocks "${INO[convsplit]}")"

OUT="$("$FSCK" "$DEV" 2>&1)" && rc=0 || rc=$?
[ "$rc" = 0 ] && pass "control: fsck is clean over the counts the kernel wrote" ||
    { fail "control: fsck is not clean before any poke (exit $rc): $(grep -m3 '^ERR' <<<"$OUT" | tr '\n' ' ')"; ct_exit; }

for n in plain spilled xattr prealloc convsplit dir symlink; do
    I="${INO[$n]}"
    ORIG="$("$IPOKE" "$IMG" blocks "$I")"
    # Too many for the first half, too few for the rest.
    case "$n" in plain | spilled | xattr) BAD=$((ORIG + 8 * 7)) ;; *) BAD=$((ORIG - 8)) ;; esac
    "$IPOKE" "$IMG" setblocks "$I" "$BAD" 2>/dev/null
    blockdev --flushbufs "$DEV"

    OUT="$(CETRAFS_FSCK_TEST_BLOCKS_UNCHECKED=1 "$FSCK" "$DEV" 2>&1)" && rc=0 || rc=$?
    [ "$rc" = 0 ] && pass "$n: the old pass is clean over blocks=$BAD" ||
        fail "$n: the unchecked pass is not clean (exit $rc) -- the knob does not isolate the check: $(grep -m2 '^ERR' <<<"$OUT" | tr '\n' ' ')"

    OUT="$("$FSCK" "$DEV" 2>&1)" && rc=0 || rc=$?
    [ "$rc" != 0 ] && grep -q "^ERR: inode $I blocks=$BAD but its extents hold $ORIG " <<<"$OUT" &&
        pass "$n: fsck reports inode $I's blocks=$BAD against $ORIG and exits $rc" ||
        fail "$n: fsck missed the wrong count (exit $rc): $(grep -m3 '^ERR' <<<"$OUT" | tr '\n' ' ')"

    OUT="$("$FSCK" -r "$DEV" 2>&1)" || true
    blockdev --flushbufs "$DEV"
    NOW="$("$IPOKE" "$IMG" blocks "$I")"
    [ "$NOW" = "$ORIG" ] && pass "$n: fsck -r restored blocks=$ORIG" ||
        fail "$n: after fsck -r the record says blocks=$NOW, the extents hold $ORIG: $(grep -m2 "inode $I" <<<"$OUT" | tr '\n' ' ')"

    OUT="$("$FSCK" "$DEV" 2>&1)" && rc=0 || rc=$?
    [ "$rc" = 0 ] && pass "$n: and fsck is clean afterwards" ||
        fail "$n: fsck after the repair exits $rc: $(grep -m3 '^ERR' <<<"$OUT" | tr '\n' ' ')"
done

# And the repaired volume still mounts and stats the same.
ct_mount "$DEV" "$MNT"
S="$(stat -c %b "$MNT/spilled")"
[ "$S" = "$("$IPOKE" "$IMG" blocks "${INO[spilled]}")" ] && pass "the kernel reads the repaired count back ($S)" ||
    fail "stat reports $S for the spilled file after the repair"
ct_umount "$MNT"
ct_exit
