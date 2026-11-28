#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a mount whose re-assert a peer's steal beat still claims a Zone Group
#
# A mount re-asserts every Zone Group the device names as its own; a
# peer's steal that landed first beats the swap, and the group is not
# ours. Pass 1 counted the group as owned BEFORE the re-assert, so pass
# 2 -- claim one when nothing is owned -- was skipped: the mount owned no
# Zone Group at all, said "own 1", and refused writes until a heartbeat
# tick or the first allocation claimed one (audit 2026-11-22 N-118).
#
# Two Zone Groups; the first mount owns one. The next mount's re-assert
# reads as beaten (zg_reassert_lost_once):
#   fixed: the mount claims the other group -- write_ready at once;
# DISCRIMINATION: zg_count_before_reattach=1, the old count: the mount
# owns nothing (write_ready: no). Setup: the re-assert was the one beaten
# (the log says the group was taken while this node was away).
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for p in zg_reassert_lost_once zg_count_before_reattach; do
    [ -w "/sys/module/cetrafs/parameters/$p" ] || { skip "$p is missing"; ct_exit; }
done
DEV="$(ct_loop "$(ct_image 1300 zgrlc)")"
MNT="$(ct_mnt zgrlc)"
ct_track mnt "$MNT"
ct_param_set zg_reassert_lost_once 0
ct_mkfs "$DEV" -z 2 -b 512 -J 0 -N 1024 -f >/dev/null
ct_mount "$DEV" "$MNT"
require_cetrafs_mount "$MNT"
P="$(ct_procdir "$DEV")"
echo x >"$MNT/f"
sync
ct_umount "$MNT"

# <old>: remount with the re-assert beaten. Sets READY, TAKEN.
remount() {
    local mark
    ct_param_set zg_count_before_reattach "$1"
    mark="$(dmesg_mark)"
    ct_param_set zg_reassert_lost_once 1
    ct_mount "$DEV" "$MNT"
    ct_param_set zg_reassert_lost_once 0
    READY="$(sed -n 's/^write_ready: //p' "$P/info")"
    dmesg_since "$mark" | grep -q 'was taken by a peer while this node was away' && TAKEN=1 || TAKEN=0
    ct_param_set zg_count_before_reattach 0
    ct_umount "$MNT"
}

remount 1
[ "$TAKEN" = 1 ] || { fail "setup (control): the re-assert was not the one beaten"; ct_exit; }
[ "$READY" = no ] && pass "control: counted before the re-assert, the mount owns nothing" ||
    fail "control: write_ready=$READY with the old count -- the round cannot see the fix"
remount 0
[ "$TAKEN" = 1 ] || { fail "setup: the re-assert was not the one beaten"; ct_exit; }
[ "$READY" = yes ] && pass "fixed: the beaten group is not counted -- the mount claims another" ||
    fail "fixed: write_ready=$READY after a beaten re-assert"
OUT="$(ct_fsck "$DEV" 2>&1)" && pass "fsck clean" || fail "fsck: $(grep -m3 -E '^ERR' <<<"$OUT")"
ct_exit
