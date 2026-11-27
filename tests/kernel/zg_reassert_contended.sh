#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a mount whose ownership re-assert runs out of retries does not give up its Zone Group
#
# A mount re-asserts each Zone Group the device says is its own with a
# swap that moves hb_seq on. The swap answers -EBUSY both when a peer
# took the group while this node was away and when it ran out of retries
# on a contended record -- and the mount read both as "taken": it then
# left alone a group the device still named as its own, with nobody
# else able to claim it (audit N-179).
#
# zg_cas_contended_once makes the next Zone Group swap give up as a
# contended one does, without running its mutator:
#   1. that mount fails, saying the re-assert did not land -- not that a
#      peer took the group;
#   2. the next mount re-asserts it and owns it.
#
# DISCRIMINATION: with the old reading the mount succeeds, logs "taken by
# a peer while this node was away", and owns none of its old group.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
[ -w /sys/module/cetrafs/parameters/zg_cas_contended_once ] || { skip "zg_cas_contended_once is missing"; ct_exit; }
ZG_POKE="$(ct_helper zg_poke)"
DEV="$(ct_dev 560 zgrac)"
MNT="$(ct_mnt zgrac)"
ct_track mnt "$MNT"
ct_param_set zg_cas_contended_once 0
ct_mkfs_small "$DEV" >/dev/null
ct_mount "$DEV" "$MNT"
me="$(sed -n 's/^this_node_id: //p' "$(ct_procdir "$DEV")/info")"
echo x >"$MNT/f"
ct_umount "$MNT"
owner0="$("$ZG_POKE" "$DEV" 0 | sed -n 's/^owner_node_id=\([0-9]*\).*/\1/p')"
[ "$owner0" = "$me" ] || { fail "setup: Zone Group 0 is owned by '$owner0', not this node ($me), after unmount"; ct_exit; }

mark="$(dmesg_mark)"
echo 1 >/sys/module/cetrafs/parameters/zg_cas_contended_once
rc=0
mount -t cetrafs "$DEV" "$MNT" 2>/dev/null || rc=$?
echo 0 >/sys/module/cetrafs/parameters/zg_cas_contended_once
msgs="$(dmesg_since "$mark")"
if [ "$rc" = 0 ]; then
    taken="$(grep -c 'was taken by a peer while this node was away' <<<"$msgs" || true)"
    ct_umount "$MNT"
    fail "1: the mount succeeded with the re-assert not landed (taken-by-a-peer lines: $taken)"
else
    grep -q 'ZG 0 is still this node.s, but re-asserting it did not land' <<<"$msgs" &&
        ! grep -q 'was taken by a peer' <<<"$msgs" &&
        pass "1: the mount failed, saying the re-assert did not land" ||
        fail "1: the mount failed (rc=$rc), but not for the re-assert: $(grep -m3 -i 'ZG' <<<"$msgs")"
fi
ct_mount "$DEV" "$MNT"
grep -qP "^\s+zg 0: owner=$me " "$(ct_procdir "$DEV")/info" &&
    pass "2: the next mount owns Zone Group 0 again" || fail "2: Zone Group 0 is not this node's after a remount"
ct_umount "$MNT"
ct_exit
