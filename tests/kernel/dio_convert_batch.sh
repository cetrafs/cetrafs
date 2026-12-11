#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# O_DIRECT completions into preallocated space convert in batches, every unit still zeroed before it reads as written
#
# Each O_DIRECT write into preallocated blocks is converted by its
# completion, widened to its aligned unit, whose other blocks are zeroed
# on the device first. Completions took invalidate_lock one at a time and
# each waited for its own zeroing under it: ~1,200 first writes a second
# into a preallocated file at any queue depth. Now the completions queued
# on a file convert in one batch under one hold of the lock: every unit's
# zeroing planned, sent together and waited for once, then the
# conversions (file.c cetrafs_dio_cv_batch()).
#
# The preallocated blocks are filled with 0xAA on the device first, so a
# block nobody zeroed reads 0xAA there. Async O_DIRECT writes (dio_aio
# scatter: every 3rd block of 4,096, shuffled, 32 in flight), the first
# batch's leader held back so the completions behind it gather:
#   setup: batches held more than one write, and the plan zeroed units;
#   1. every written block reads back as written, every other block
#      zeros -- none 0xAA, none of the writes failed;
#   2. the same after a remount, and fsck finds the volume clean;
#   3. control, batching off (cv_batch_off=1): no batch, the same reads.
#
# DISCRIMINATION: cv_plan_skip_zero=1 (a plan that marks its units zeroed
# without zeroing them) -- 1 fails with blocks reading 0xAA. The in-flight
# rule (no unit zeroed over another write's landed data) is
# tests/kernel/convert_unit.sh's R, which runs through the batch too.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in cv_batch_off cv_lead_stall_ms cv_plan_skip_zero convert_unit_blocks; do
    [ -w /sys/module/cetrafs/parameters/$k ] || { skip "$k is missing"; ct_exit; }
done
# WRITE ZEROES on a loop device is FALLOC_FL_ZERO_RANGE on its backing
# file: tmpfs has none (as tests/kernel/convert_unit.sh).
export CT_IMG_DIR="${CT_IMG_DIR:-/var/tmp}"
ZR="$(mktemp "$CT_IMG_DIR/cetrafs-zr-XXXXXX")"
truncate -s 1M "$ZR"
if ! fallocate -z -o 0 -l 65536 "$ZR" 2>/dev/null; then
    rm -f "$ZR"
    skip "$CT_IMG_DIR cannot zero a range in place (FALLOC_FL_ZERO_RANGE) -- set CT_IMG_DIR to one that can"
    ct_exit
fi
rm -f "$ZR"
AIO="$(ct_helper dio_aio)"
MNT="$(ct_mnt cvb)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set convert_unit_blocks 16
ct_param_set cv_batch_off 0
ct_param_set cv_lead_stall_ms 0
ct_param_set cv_plan_skip_zero 0
P=/sys/module/cetrafs/parameters
NB=4096

# <file>: 0xAA straight to the device under every preallocated block of it
poison() {
    sync "$1"
    local ext
    ext="$(filefrag -v -b4096 "$1" | awk -F'[:. ]+' '/unwritten/ { print $5 "-" $6 }')"
    python3 -I - "$DEV" $ext <<'PY'
import os, sys, mmap
fd = os.open(sys.argv[1], os.O_WRONLY | os.O_DIRECT)
m = mmap.mmap(-1, 1 << 20); m.write(b"\xaa" * (1 << 20))
tot = 0
for r in sys.argv[2:]:
    a, b = (int(x) for x in r.split("-"))
    off, end = a * 4096, (b + 1) * 4096
    while off < end:
        n = min(1 << 20, end - off)
        os.pwritev(fd, [memoryview(m)[:n]], off)
        off += n
    tot += b + 1 - a
os.close(fd)
print(tot)
PY
}
# <file>: the scatter's pattern, read again -> "bad=<n> aa=<n>"
reverify() {
    python3 -I - "$1" "$NB" <<'PY'
import os, sys, mmap
fd = os.open(sys.argv[1], os.O_RDONLY | os.O_DIRECT)
m = mmap.mmap(-1, 4096)
bad = aa = 0
for b in range(int(sys.argv[2])):
    m.seek(0)
    os.preadv(fd, [m], b * 4096)
    if b % 3 == 0:
        tag = b"S%d\0" % b  # the helper: 'w' everywhere, then "S<block>" and its NUL
        want = tag + b"w" * (4096 - len(tag))
    else:
        want = b"\0" * 4096
    if m[:] != want:
        bad += 1
        aa += m[:] == b"\xaa" * 4096
os.close(fd)
print("bad=%d aa=%d" % (bad, aa))
PY
}
ctr() { sed -n "s/^$1: //p" "$PROC/info"; }
get() { sed -n "s/.*\b$1=\([0-9a-zA-Z]*\).*/\1/p" <<<"$2"; }

# <tag> <batch_off 0|1> <skip_zero 0|1> -> one line of results
round() {
    local pz b0 n0 p0 out re fsck=0
    DEV="$(ct_loop "$(ct_image 560 "cvb$1")")"
    ct_mkfs_small "$DEV" >/dev/null
    ct_mount "$DEV" "$MNT"
    PROC="$(ct_procdir "$DEV")"
    fallocate -l $((NB * 4096)) "$MNT/f"
    pz="$(poison "$MNT/f")"
    echo "$2" >$P/cv_batch_off
    echo "$3" >$P/cv_plan_skip_zero
    echo 300 >$P/cv_lead_stall_ms
    b0="$(ctr cv_batches)"
    n0="$(ctr cv_batched)"
    p0="$(ctr cv_planned)"
    out="$("$AIO" scatter "$MNT/f" "$NB" 3 32 || true)"
    echo 0 >$P/cv_lead_stall_ms
    echo 0 >$P/cv_plan_skip_zero
    echo 0 >$P/cv_batch_off
    local b=$(($(ctr cv_batches) - b0)) n=$(($(ctr cv_batched) - n0)) p=$(($(ctr cv_planned) - p0))
    ct_umount "$MNT"
    ct_mount "$DEV" "$MNT"
    re="$(reverify "$MNT/f")"
    ct_umount "$MNT"
    ct_fsck "$DEV" >/dev/null 2>&1 && fsck=1
    echo "poisoned=$pz batches=$b batched=$n planned=$p $out re_$re fsck=$fsck"
}

R="$(round b 0 0)"
log "batched: $R"
[ "$(get poisoned "$R")" = "$NB" ] || { fail "setup: the preallocated blocks were not all poisoned ($R)"; ct_exit; }
[ "$(get batched "$R")" -gt "$(get batches "$R")" ] && [ "$(get planned "$R")" -ge 1 ] ||
    { fail "setup: no batch held two writes, or the plan zeroed nothing ($R)"; ct_exit; }
pass "setup: $(get batched "$R") writes in $(get batches "$R") batches, $(get planned "$R") units zeroed together"
[ "$(get written "$R")" -gt 1000 ] && [ "$(get bad "$R")" = 0 ] && [ "$(get aa "$R")" = 0 ] &&
    [ "$(get failed "$R")" = 0 ] &&
    pass "1: every written block reads back, every other block reads zeros" || fail "1: $R"
[ "$(get re_bad "$R")" = 0 ] && [ "$(get fsck "$R")" = 1 ] &&
    pass "2: the same after a remount, and fsck is clean" || fail "2: $R"

C="$(round c 1 0)"
log "control (batching off): $C"
[ "$(get batches "$C")" = 0 ] && [ "$(get bad "$C")" = 0 ] && [ "$(get re_bad "$C")" = 0 ] &&
    pass "3: batching off, no batch, the same reads" || fail "3: $C"

N="$(round n 0 1)"
log "negative (the plan skips its zeroing): $N"
[ "$(get planned "$N")" -ge 1 ] && [ "$(get aa "$N")" -gt 0 ] &&
    pass "control: a plan that does not zero is caught -- $(get aa "$N") block(s) read 0xAA" ||
    fail "control: the skipped zeroing went unseen -- the assertion cannot fail ($N)"
ct_exit
