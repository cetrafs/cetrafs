#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# under its own exclusive file lock a tree boundary skips the checks for a peer; under nofilelock it never does
#
# A boundary that writes held-back tree blocks claims the file's stamp
# (F-71), checks the device still holds what each block was held back
# against (BC-31), and reads back what it wrote (F-71): all three look
# for ANOTHER node writing the file, and exist because nofilelock took
# the lock away (CLAUDE.md rule 9). In the default lock mode, a boundary
# of the inode's own flush, while this node holds the file's exclusive
# write lock, skips them (leafdefer.c cetrafs_deferred_set_exclusive());
# every other boundary keeps them.
#
# One node, a preallocated file whose O_DIRECT writes spill its map into
# leaves, then more writes and an fsync:
#   1. default lock mode: the boundary was taken as exclusive
#      (deferred_exclusive_sets), the writes read back after a remount,
#      fsck is clean;
#   2. control, tree_flush_exclusive_off=1: none taken as exclusive;
#   3. nofilelock, this node the file's only opener: none taken as
#      exclusive -- being alone is not holding a lock (rule 10).
#
# NOT STAGED HERE: a suspend (flock LOCK_UN, the migration handoff)
# racing a boundary. The suspend holds invalidate_lock exclusively from
# its own boundary to setting lock_suspended, and every exclusive
# boundary holds it too (shared), so the two cannot overlap; a peer
# writing after the handoff is ctest's.
#
# DISCRIMINATION: tree_flush_exclusive_loose=1 (decide by the nofilelock
# presence verdict): 3 fails -- the sole opener's boundaries are taken as
# exclusive.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in tree_flush_exclusive_off tree_flush_exclusive_loose convert_unit_blocks; do
    [ -w /sys/module/cetrafs/parameters/$k ] || { skip "$k is missing"; ct_exit; }
done
AIO="$(ct_helper dio_aio)"
MNT="$(ct_mnt dex)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set convert_unit_blocks 1 # every write its own extent: the map spills into leaves
ct_param_set tree_flush_exclusive_off 0
ct_param_set tree_flush_exclusive_loose 0
P=/sys/module/cetrafs/parameters
NB=4096
EDITS="2 1026 2050 3074"

ctr() { sed -n "s/^$1: //p" "$PROC/info"; }
get() { sed -n "s/.*\b$1=\([0-9a-zA-Z]*\).*/\1/p" <<<"$2"; }
dio_write() { # <path> <block>... then fsync
    python3 -I - "$@" <<'PY'
import mmap, os, sys
fd = os.open(sys.argv[1], os.O_RDWR | os.O_DIRECT)
buf = mmap.mmap(-1, 4096)
for b in sys.argv[2:]:
    buf.seek(0)
    buf.write(b"E%d\0" % int(b))
    os.pwritev(fd, [buf], int(b) * 4096)
os.fsync(fd)
os.close(fd)
PY
}

# <tag> <mount opts> <off 0|1> <loose 0|1> -> "excl= re= fsck= scatter_..."
round() {
    local e0 re fsck=0 out
    DEV="$(ct_loop "$(ct_image 560 "dex$1")")"
    ct_mkfs_small "$DEV" >/dev/null
    if [ -n "$2" ]; then mount -t cetrafs -o "$2" "$DEV" "$MNT"; else ct_mount "$DEV" "$MNT"; fi
    PROC="$(ct_procdir "$DEV")"
    fallocate -l $((NB * 4096)) "$MNT/f"
    out="$("$AIO" scatter "$MNT/f" "$NB" 4 16 || true)"
    sync
    echo "$3" >$P/tree_flush_exclusive_off
    echo "$4" >$P/tree_flush_exclusive_loose
    e0="$(ctr deferred_exclusive_sets)"
    dio_write "$MNT/f" $EDITS
    local e=$(($(ctr deferred_exclusive_sets) - e0))
    echo 0 >$P/tree_flush_exclusive_off
    echo 0 >$P/tree_flush_exclusive_loose
    ct_umount "$MNT"
    if [ -n "$2" ]; then mount -t cetrafs -o "$2" "$DEV" "$MNT"; else ct_mount "$DEV" "$MNT"; fi
    re="$(python3 -I - "$MNT/f" $EDITS <<'PY'
import sys
ok = 1
with open(sys.argv[1], "rb") as f:
    for b in sys.argv[2:]:
        f.seek(int(b) * 4096)
        if not f.read(16).startswith(b"E%d\0" % int(b)):
            ok = 0
print(ok)
PY
)"
    ct_umount "$MNT"
    ct_fsck "$DEV" >/dev/null 2>&1 && fsck=1
    echo "excl=$e re=$re fsck=$fsck scatter_$out"
}

R="$(round a "" 0 0)"
log "default lock mode: $R"
[ "$(get failed "$R")" = 0 ] && [ "$(get re "$R")" = 1 ] || { fail "setup: the writes did not land ($R)"; ct_exit; }
[ "$(get excl "$R")" -ge 1 ] && [ "$(get fsck "$R")" = 1 ] &&
    pass "1: under the exclusive lock the boundary skipped the peer checks; the writes read back, fsck clean" ||
    fail "1: $R"
C="$(round c "" 1 0)"
log "control (exclusive off): $C"
[ "$(get excl "$C")" = 0 ] && [ "$(get re "$C")" = 1 ] && [ "$(get fsck "$C")" = 1 ] &&
    pass "2: control -- with the skip off, no boundary was exclusive" || fail "2: $C"
N="$(round n nofilelock 0 0)"
log "nofilelock, sole opener: $N"
[ "$(get excl "$N")" = 0 ] && [ "$(get re "$N")" = 1 ] && [ "$(get fsck "$N")" = 1 ] &&
    pass "3: under nofilelock no boundary was taken as exclusive" || fail "3: $N"
L="$(round l nofilelock 0 1)"
log "negative (presence taken for the lock): $L"
[ "$(get excl "$L")" -ge 1 ] && pass "control: the presence verdict would have skipped them -- 3 can fail" ||
    fail "control: the loose predicate skipped nothing -- the assertion in 3 cannot fail ($L)"
ct_exit
