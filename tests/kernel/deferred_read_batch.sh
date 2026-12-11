#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a tree boundary reads its held-back blocks from the device together, and judges them as one read after another did
#
# A boundary that writes held-back tree blocks reads every one of them
# from the device twice: before the writes, to see that none changed
# since it was held back (BC-31), and after them, to see that none was
# written over (F-71). One block after another, those reads were the
# largest part of a converting fdatasync. They are now sent together and
# waited for once (leafdefer.c cetrafs_dev_reads_run()), and each check
# still judges the blocks in their order: the first that differs decides.
#
# One node, a preallocated file whose O_DIRECT writes spill its map into
# many leaves, then writes into several of those leaves and an fsync:
#   setup: the boundary held more than one block back;
#   1. its reads went out as batches (deferred_dev_read_batches), and
#      none with the reads serial (deferred_reads_serial=1, the control);
#   2. the same staging with the 2nd held block made to read as changed
#      (deferred_stale_at=2): both paths drop the set and name the SAME
#      block -- the batch judges in the order the single reads did;
#   3. unstaged, every write reads back after a remount, and fsck is
#      clean.
#
# These reads run only where this node does not hold the file's exclusive
# lock (nofilelock, a late close, an orphan): in the default mode the
# file's own boundaries skip them (docs/PERFORMANCE.md section 37). The
# suite turns that skip off (tree_flush_exclusive_off=1) to reach them on
# a default mount.
#
# DISCRIMINATION: 1 fails with the batch off (the control). 2 compares
# the batch against the serial path on identical staging; a batch that
# judged out of order would name another block.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in deferred_reads_serial deferred_stale_at convert_unit_blocks tree_flush_exclusive_off; do
    [ -w /sys/module/cetrafs/parameters/$k ] || { skip "$k is missing"; ct_exit; }
done
AIO="$(ct_helper dio_aio)"
MNT="$(ct_mnt drb)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set convert_unit_blocks 1 # every write its own extent: many leaves
ct_param_set deferred_reads_serial 0
ct_param_set deferred_stale_at 0
ct_param_set tree_flush_exclusive_off 1 # the reads this suite measures: see above
P=/sys/module/cetrafs/parameters
NB=8192
EDITS="2 2050 4098 6146" # gaps in four different stretches of the map

ctr() { sed -n "s/^$1: //p" "$PROC/info"; }
get() { sed -n "s/.*\b$1=\([0-9a-zA-Z]*\).*/\1/p" <<<"$2"; }
dio_write() { # <path> <fsync 0|1> <block>...
    python3 -I - "$@" <<'PY'
import mmap, os, sys
fd = os.open(sys.argv[1], os.O_RDWR | os.O_DIRECT)
buf = mmap.mmap(-1, 4096)
for b in sys.argv[3:]:
    buf.seek(0)
    buf.write(b"E%d\0" % int(b))
    os.pwritev(fd, [buf], int(b) * 4096)
if sys.argv[2] == "1":
    os.fsync(fd)
os.close(fd)
PY
}

# <tag> <serial 0|1> <stale_at> -> "batches= held= dropped=<lba|none> n=<n> fsync= re= fsck="
round() {
    local b0 mark d dropped=none n=0 fsck=0 re=0 out
    DEV="$(ct_loop "$(ct_image 560 "drb$1")")"
    ct_mkfs_small "$DEV" >/dev/null
    ct_mount "$DEV" "$MNT"
    PROC="$(ct_procdir "$DEV")"
    fallocate -l $((NB * 4096)) "$MNT/f"
    out="$("$AIO" scatter "$MNT/f" "$NB" 4 16 || true)"
    sync
    echo "$2" >$P/deferred_reads_serial
    echo "$3" >$P/deferred_stale_at
    b0="$(ctr deferred_dev_read_batches)"
    mark="$(dmesg_mark)"
    dio_write "$MNT/f" 1 $EDITS
    d="$(dmesg_since "$mark")"
    echo 0 >$P/deferred_stale_at
    echo 0 >$P/deferred_reads_serial
    local b=$(($(ctr deferred_dev_read_batches) - b0))
    if grep -q "changed on the device since this node held it back" <<<"$d"; then
        dropped="$(sed -n 's/.*tree block \([0-9]*\) changed on the device.*/\1/p' <<<"$d" | head -1)"
        n="$(sed -n 's/.*its \([0-9]*\) unwritten tree block(s) are dropped.*/\1/p' <<<"$d" | head -1)"
    fi
    ct_umount "$MNT"
    ct_mount "$DEV" "$MNT"
    re="$(python3 -I - "$MNT/f" $EDITS <<'PY'
import os, sys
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
    echo "batches=$b dropped=$dropped n=$n re=$re fsck=$fsck scatter_$out"
}

R="$(round a 0 0)"
log "batched: $R"
C="$(round c 1 0)"
log "control (serial reads): $C"
[ "$(get failed "$R")" = 0 ] && [ "$(get re "$R")" = 1 ] ||
    { fail "setup: the writes did not land ($R)"; ct_exit; }
[ "$(get batches "$R")" -ge 1 ] && [ "$(get batches "$C")" = 0 ] &&
    pass "1: the boundary's device reads went out as $(get batches "$R") batch(es); none with the reads serial" ||
    fail "1: batched $R | serial $C"
[ "$(get re "$R")" = 1 ] && [ "$(get fsck "$R")" = 1 ] && [ "$(get re "$C")" = 1 ] &&
    pass "3: every write reads back after a remount, and fsck is clean" || fail "3: $R | $C"

SB="$(round sb 0 2)"
log "stale 2nd block, batched: $SB"
SS="$(round ss 1 2)"
log "stale 2nd block, serial: $SS"
[ "$(get n "$SS")" -ge 2 ] || { fail "setup: the boundary did not hold two blocks back ($SS)"; ct_exit; }
pass "setup: the boundary held $(get n "$SS") blocks back"
[ "$(get dropped "$SB")" != none ] && [ "$(get dropped "$SB")" = "$(get dropped "$SS")" ] &&
    [ "$(get n "$SB")" = "$(get n "$SS")" ] &&
    pass "2: both paths dropped the set at the same block ($(get dropped "$SB") of $(get n "$SB"))" ||
    fail "2: batched $SB | serial $SS"
ct_exit
