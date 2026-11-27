#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a tree walk that cannot record a block it met stops, rather than risk walking it twice
#
# A walk of a deep extent tree records every block it passes, so a block
# named twice is walked once. A record that failed for any reason but
# "already there" (an allocation failure) was ignored: the block went
# unrecorded and could be walked twice -- for a walk that frees, a double
# free (audit 2026-11-22 N-221). The walk now fails instead.
#
#   setup: a depth-2 file, its block records made to fail, the
#          reader's retries included (tree_walk_seen_fail);
#   1. fiemap over it fails, and the kernel says why;
#   2. the next fiemap, with nothing injected, succeeds.
#
# DISCRIMINATION: tree_walk_seen_err_ignored=1 (the old walk) -- the
# first fiemap succeeds.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
IBP="$(ct_helper inode_block_poke)"
for k in tree_walk_seen_fail tree_walk_seen_err_ignored; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
command -v filefrag >/dev/null || { skip "filefrag is missing"; ct_exit; }
IMG="$(ct_image 600 twseen)"
DEV="$(ct_loop "$IMG")"
MNT="$(ct_mnt twseen)"
ct_track mnt "$MNT"
ct_param_set tree_walk_seen_fail 0
ct_param_set tree_walk_seen_err_ignored 0
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_mkfs "$DEV" -f >/dev/null
ct_mount "$DEV" "$MNT"
# a fallocated file, scattered blocks written: depth 2
python3 -I - "$MNT/f" 16384 1500 <<'PY'
import ctypes, os, random, sys
path, nblk, nw = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
l = ctypes.CDLL("libc.so.6", use_errno=True)
fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o644)
if l.fallocate(fd, 0, ctypes.c_long(0), ctypes.c_long(nblk * 4096)) != 0:
    sys.exit(3)
r = random.Random(7)
for b in [0] + [r.randrange(64, nblk) for _ in range(nw)]:
    os.pwrite(fd, b"x" * 4096, b * 4096)
os.fsync(fd)
os.close(fd)
PY
INO="$(stat -c %i "$MNT/f")"
ct_umount "$MNT"
DEPTH="$("$IBP" "$IMG" extents "$INO" 2>/dev/null | sed -n 's/^depth=\([0-9]*\).*/\1/p')"
[ "${DEPTH:-0}" -ge 2 ] || { fail "setup: the file's tree is depth ${DEPTH:-?}, not 2"; ct_exit; }
ct_mount "$DEV" "$MNT"

# <ignored 0|1> -> ok | failed
walk_once() {
    local r=ok
    echo 3 >/proc/sys/vm/drop_caches
    echo "$1" >/sys/module/cetrafs/parameters/tree_walk_seen_err_ignored
    echo 1000 >/sys/module/cetrafs/parameters/tree_walk_seen_fail
    filefrag "$MNT/f" >/dev/null 2>&1 || r=failed
    echo 0 >/sys/module/cetrafs/parameters/tree_walk_seen_fail
    echo 0 >/sys/module/cetrafs/parameters/tree_walk_seen_err_ignored
    echo "$r"
}
MARK="$(dmesg_mark)"
W="$(walk_once 0)"
grep -q 'could not record block' <<<"$(dmesg_since "$MARK")" && SAID=yes || SAID=no
W2=ok
filefrag "$MNT/f" >/dev/null 2>&1 || W2=failed
WC="$(walk_once 1)"
log "fixed: fiemap $W (said $SAID), then $W2; control (walks on): $WC"
[ "$W" = failed ] && [ "$SAID" = yes ] && pass "1: the walk stopped when it could not record a block" ||
    fail "1: fiemap $W, said $SAID"
[ "$W2" = ok ] && pass "2: the next walk, nothing injected, succeeds" || fail "2: fiemap $W2"
[ "$WC" = ok ] && pass "control: walking on unrecorded, fiemap succeeded" ||
    fail "control: fiemap $WC -- the knob does not reach the walk"
ct_umount "$MNT"
ct_exit
