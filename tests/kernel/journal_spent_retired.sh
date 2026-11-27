#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a journal entry whose consume did not land is retired at the next sync
#
# A journaled write consumes its entry -- zeroes the slot's header --
# once the target is durable. A consume that did not reach the device
# left the slot held, the entry live and harmless (its target is
# durable, so replay skips it), waiting for a later write of the same
# block to take the slot over. A block never written again never brings
# one: the slot stayed held for the life of the mount, and its block
# refused a hand-back (audit N-196). The zero is now retried at a sync
# and at the unmount.
#
# journal_consume_zero_fail_once loses one consume (a create's dirent
# write):
#   setup: the slot is held (journal_slots_stuck 1);
#   1. after sync it is not;
#   2. the entry's name is there and fsck is clean after the unmount.
#
# DISCRIMINATION: journal_spent_kept=1 (as before): the slot stays held
# through the sync.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in journal_consume_zero_fail_once journal_spent_kept; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
P=/sys/module/cetrafs/parameters
MNT="$(ct_mnt jspent)"
ct_track mnt "$MNT"
ct_param_set journal_consume_zero_fail_once 0
ct_param_set journal_spent_kept 0
ct_param_set scrub 0
ct_param_set auto_defrag 0

# <kept 0|1> -> "before=<n> after=<n> name=<yes|no> fsck=<ok|bad>"
probe() {
    local dev proc b a nm ok
    dev="$(ct_dev 560 "jspent$1")"
    ct_mkfs "$dev" -z 1 -b 512 -J 4 -M 4 -N 1024 -f >/dev/null # journaled: -J 0 disables it
    ct_mount "$dev" "$MNT"
    proc="$(ct_procdir "$dev")"
    mkdir "$MNT/d"
    sync
    echo "$1" >$P/journal_spent_kept
    echo 1 >$P/journal_consume_zero_fail_once
    : >"$MNT/d/x"
    echo 0 >$P/journal_consume_zero_fail_once
    b="$(sed -n 's/^journal_slots_stuck: //p' "$proc/info")"
    sync
    a="$(sed -n 's/^journal_slots_stuck: //p' "$proc/info")"
    echo 0 >$P/journal_spent_kept
    [ -e "$MNT/d/x" ] && nm=yes || nm=no
    ct_umount "$MNT"
    ct_fsck "$dev" >/dev/null 2>&1 && ok=ok || ok=bad
    echo "before=$b after=$a name=$nm fsck=$ok"
}
get() { grep -o "$1=[^ ]*" <<<"$2" | head -1 | cut -d= -f2; }

R="$(probe 0)"
log "fixed: $R"
C="$(probe 1)"
log "control (spent entry kept): $C"
[ "$(get before "$R")" = 1 ] && [ "$(get before "$C")" = 1 ] ||
    { fail "setup: the lost consume did not hold a slot ($R / $C)"; ct_exit; }
pass "setup: the lost consume held its slot"
[ "$(get after "$R")" = 0 ] && pass "1: the sync retired it" || fail "1: still held after sync ($R)"
[ "$(get name "$R")" = yes ] && [ "$(get fsck "$R")" = ok ] && pass "2: the name is there and fsck is clean" ||
    fail "2: $R"
[ "$(get after "$C")" = 1 ] && pass "control: kept as before, the slot stays held through the sync" ||
    fail "control: $C -- the sync retired it anyway; the suite does not reach the hold"
ct_exit
