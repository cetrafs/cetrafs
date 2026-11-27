#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a leaf split that names its new leaf in another interior and cannot narrow the old one marks the file damaged
#
# When the old leaf's interior is full, cetrafs_tree_split_leaf() names
# the new leaf in another interior (step 1), then narrows the old leaf's
# range in its own (step 1b), and only then takes the moved entries out
# of the old leaf (step 2). A failure at step 2 marked the file damaged;
# one at step 1b returned without marking it (audit 2026-11-22 N-273),
# though the tree then names the moved extents twice -- the new leaf in
# one interior, the old leaf, unshrunk, in the other -- and a delete
# frees them twice.
#
#   setup: a fallocated file built with leaf splits off and the tree
#          capped (tree_root_cap=2, tree_idx_cap=2) to the shape
#          root -> [I1 -> (L1, L2), I2 -> (L3)]; a split forced in L1
#          (leaf_split_force), whose interior I1 is full, places its new
#          leaf in I2; step 1b refused (leaf_split_fail_range), and the
#          kernel says so;
#   1. the next write to the file is refused;
#   2. so is its delete.
#
# DISCRIMINATION: leaf_split_range_unmarked=1 (the old behaviour) -- the
# write and the delete go through.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for p in leaf_split_force leaf_split_fail_range leaf_split_range_unmarked leaf_split_off tree_idx_cap \
    tree_root_cap convert_unit_blocks; do
    [ -w "/sys/module/cetrafs/parameters/$p" ] || { skip "$p is missing"; ct_exit; }
done
IBP="$(ct_helper inode_block_poke)"
MNT="$(ct_mnt splitrange)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set convert_unit_blocks 1
ct_param_set leaf_split_off 0
ct_param_set leaf_split_force 0
ct_param_set leaf_split_fail_range 0
ct_param_set leaf_split_range_unmarked 0
ct_param_set tree_root_cap 2
ct_param_set tree_idx_cap 2

# <tag> <unmarked 0|1> -> RES
round() {
    local img dev mark fired=no w d ino shape
    img="$(ct_image 600 "splitrange$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs "$dev" -f >/dev/null
    ct_mount "$dev" "$MNT"
    # About 600 extents: two full leaves and part of a third. Block 0
    # first, so the extent holding block 1 stays in the first leaf.
    echo 1 >/sys/module/cetrafs/parameters/leaf_split_off
    python3 -I - "$MNT/f" 16384 300 <<'PY'
import ctypes, os, random, sys
path, nblk, nw = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
l = ctypes.CDLL("libc.so.6", use_errno=True)
fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o644)
if l.fallocate(fd, 0, ctypes.c_long(0), ctypes.c_long(nblk * 4096)) != 0:
    sys.exit(3)
os.close(fd)
buf = ctypes.create_string_buffer(8192)
a = (ctypes.addressof(buf) + 4095) & ~4095
mv = (ctypes.c_char * 4096).from_address(a)
mv[:] = b"x" * 4096
fd = os.open(path, os.O_RDWR | os.O_DIRECT)
r = random.Random(7)
for b in [0] + [r.randrange(64, nblk) for _ in range(nw)]:
    os.pwrite(fd, mv, b * 4096)
os.fsync(fd)
os.close(fd)
PY
    echo 0 >/sys/module/cetrafs/parameters/leaf_split_off
    ino="$(stat -c %i "$MNT/f")"
    ct_umount "$MNT"
    shape="$("$IBP" "$img" extents "$ino" 2>/dev/null | head -1 | cut -d' ' -f1-2)"
    ct_mount "$dev" "$MNT"
    echo "$2" >/sys/module/cetrafs/parameters/leaf_split_range_unmarked
    mark="$(dmesg_mark)"
    echo 1 >/sys/module/cetrafs/parameters/leaf_split_fail_range
    echo 1 >/sys/module/cetrafs/parameters/leaf_split_force
    dd if=/dev/zero of="$MNT/f" bs=4096 count=1 seek=1 oflag=direct conv=notrunc status=none 2>/dev/null || true
    echo 0 >/sys/module/cetrafs/parameters/leaf_split_force
    echo 0 >/sys/module/cetrafs/parameters/leaf_split_fail_range
    grep -q 'TEST leaf_split_fail_range' <<<"$(dmesg_since "$mark")" && fired=yes
    w=refused
    dd if=/dev/zero of="$MNT/f" bs=4096 count=1 seek=200 oflag=direct conv=notrunc status=none 2>/dev/null && w=ok
    d=refused
    rm -f "$MNT/f" 2>/dev/null && d=ok
    echo 0 >/sys/module/cetrafs/parameters/leaf_split_range_unmarked
    sync
    ct_umount "$MNT"
    RES="shape=${shape// /,} fired=$fired write=$w delete=$d"
}

round f 0
F="$RES"
log "fixed: $F"
round c 1
C="$RES"
log "control (unmarked): $C"
field() { tr ' ' '\n' <<<"$2" | sed -n "s/^$1=//p" | head -1; }
if [ "$(field fired "$F")" != yes ] || [ "$(field fired "$C")" != yes ]; then
    fail "setup: no split placed its new leaf in another interior ($F / $C)"
    ct_exit
fi
pass "setup: a split into another interior failed narrowing the old leaf"
[ "$(field write "$F")" = refused ] && pass "1: the next write to the file is refused ($F)" || fail "1: $F"
[ "$(field delete "$F")" = refused ] && pass "2: its delete is refused too ($F)" || fail "2: $F"
[ "$(field write "$C")" = ok ] && [ "$(field delete "$C")" = ok ] &&
    pass "control: unmarked, the write and the delete go through ($C)" ||
    fail "control: the unmarked file was refused anyway -- something else marks it: $C"
ct_exit
