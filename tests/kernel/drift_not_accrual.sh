#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a recount reports drift only when the count was wrong, not an unflushed accrual
#
# A recount compares a Block Group's bitmap with its count. The count a
# node holds is its descriptor PLUS what it has accrued in memory since
# the last flush. The warning compared the descriptor alone, so a group
# filled between two heartbeats was reported as "drift" by everything it
# had accrued -- 24,262 blocks on a busy node, with nothing wrong: the
# correction applied was right, only the warning was not.
#
# Staged: 1000 blocks written with O_DIRECT through a descriptor kept
# open, so they are accrued and not in the descriptor (a close flushes
# the counts, and hb_interval_secs 30 keeps the tick from doing it), then
# a forced ENOSPC (alloc_force_enospc_once) makes the next write recount
# the group while the file is still open:
#   setup: the recount ran and found the descriptor behind the bitmap
#          (its event line shows a nonzero difference);
#   1. no drift is reported;
#   2. fsck clean: the count it left is right.
#
# DISCRIMINATION: drift_vs_descriptor=1 (the comparison as before): the
# same recount reports the accrual as drift.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in alloc_force_enospc_once drift_vs_descriptor hb_interval_secs; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
DEV="$(ct_dev 1200 drnacc)"
MNT="$(ct_mnt drnacc)"
ct_track mnt "$MNT"
ct_param_set alloc_force_enospc_once 0
ct_param_set drift_vs_descriptor 0
ct_param_set alloc_run_blocks 0
ct_param_set hb_interval_secs 30
ct_param_set scrub 0
ct_param_set auto_defrag 0

# <tag> <control 0|1> -> RES "<recount difference> <drift lines> <fsck rc>"
round() {
    local mark diff drifts rc=0
    ct_mkfs "$DEV" -z 2 -b 512 -J 2 -N 1024 -f >/dev/null
    ct_mount "$DEV" "$MNT"
    require_cetrafs_mount "$MNT"
    ct_param_set drift_vs_descriptor "$2"
    mark="$(dmesg_mark)"
    exec 3>"$MNT/a"
    dd if=/dev/urandom bs=4096 count=1000 oflag=direct status=none >&3
    ct_param_set alloc_force_enospc_once 1
    dd if=/dev/urandom bs=4096 count=1 oflag=direct status=none >&3 2>/dev/null || true
    ct_param_set alloc_force_enospc_once 0
    exec 3>&-
    diff="$(dmesg_since "$mark" | sed -n 's/.*reported free space but its bitmap is full -- recounted (delta \(-*[0-9]*\)).*/\1/p' | head -1)"
    drifts="$(dmesg_since "$mark" | grep -c "correcting (drift" || true)"
    ct_param_set drift_vs_descriptor 0
    ct_umount "$MNT"
    ct_fsck "$DEV" >/dev/null 2>&1 || rc=$?
    RES="${diff:-none} $drifts $rc"
    log "$1: recount difference ${diff:-none}, drift lines $drifts, fsck $rc"
}

round fixed 0
read -r d n rc <<<"$RES"
if [ "$d" = none ] || [ "$d" = 0 ]; then
    fail "setup: no recount found the descriptor behind the bitmap (difference ${d}) -- nothing was staged"
    ct_exit
fi
[ "$n" = 0 ] && pass "1: a recount of a group $((-d)) blocks behind on its flush reports no drift" ||
    fail "1: the unflushed accrual was reported as drift ($n lines)"
[ "$rc" = 0 ] && pass "2: the count the recount left is right (fsck clean)" || fail "2: fsck exit $rc"

round control 1
read -r d n rc <<<"$RES"
[ "$d" != none ] && [ "$d" != 0 ] && [ "$n" -ge 1 ] &&
    pass "control: compared with the descriptor alone, the accrual reads as drift ($n line(s), difference $d)" ||
    fail "control: the old comparison reported no drift (difference $d, $n lines) -- assertion 1 cannot fail"
ct_exit
