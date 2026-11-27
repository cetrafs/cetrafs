#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a live grow whose table link has an unknown outcome takes its credit back
#
# A table's second or later grow credits the pool, links the old table
# tail to the new segment, then publishes the superblock. A link whose
# outcome is unknown (a timed-out swap) stopped the grow with the
# credits left on the pool: statfs counted blocks the volume does not
# have until the next grow or mount (audit 2026-11-22 N-246). No publish
# follows that exit, so the credits are now taken back there, as on
# every other exit before the publish.
#
# Two grows: the first lays the table's first segment (no link); the
# second's link lands and reports -EIO (grow_link_lost_ack):
#   1. growfs fails, and layout_gen has not moved;
#   2. the free blocks statfs reports are unchanged;
#   3. after a remount the volume is its first-grown size and fsck is
#      clean (a link with no publish is a state mount accepts).
#
# DISCRIMINATION: grow_link_unknown_keeps_credit keeps the credit there,
# as before; statfs then counts the credited blocks.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
P=/sys/module/cetrafs/parameters
for k in grow_link_lost_ack grow_link_unknown_keeps_credit; do
    [ -w "$P/$k" ] || { skip "$k is missing"; ct_exit; }
done
MNT="$(ct_mnt glu)"
ct_track mnt "$MNT"
ct_param_set grow_link_lost_ack 0
ct_param_set grow_link_unknown_keeps_credit 0
FSCKOUT="$(ct_tmp glu)"; ct_track file "${FSCKOUT}0"; ct_track file "${FSCKOUT}1"

# <keeps_credit 0|1> -> "<growfs rc> <gen before> <gen after> <free delta> <fsck ok|bad> <link seen 0|1>"
probe() {
    local img dev pd g0 g1 b0 b1 rc=0 ok seen=0 s0 s1 out mk
    img="$(ct_image 2400 "glu$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs "$dev" -s 600M -b 512 -z 1 -J 0 -N 1024 -f >/dev/null
    ct_mount "$dev" "$MNT"
    pd="$(ct_procdir "$dev")"
    ct_growfs "$dev" -s 1200M >/dev/null 2>&1 || { ct_umount "$MNT" >/dev/null; echo "first-grow-failed"; return; }
    g0="$(sed -n 's/^layout_gen: //p' "$pd/info")"
    b0="$(stat -f -c %f "$MNT")"
    s0="$(stat -f -c %b "$MNT")"
    ct_param_set grow_link_unknown_keeps_credit "$1"
    ct_param_set grow_link_lost_ack 1
    mk="$(dmesg_mark)"
    ct_growfs "$dev" -s 1800M >/dev/null 2>&1 || rc=$?
    out="$(dmesg_since "$mk")"
    case "$out" in *"table link's outcome is unknown"*) seen=1 ;; esac
    ct_param_set grow_link_lost_ack 0
    ct_param_set grow_link_unknown_keeps_credit 0
    g1="$(sed -n 's/^layout_gen: //p' "$pd/info")"
    b1="$(stat -f -c %f "$MNT")"
    ct_umount "$MNT" >/dev/null
    ct_mount "$dev" "$MNT"
    s1="$(stat -f -c %b "$MNT")"
    ct_umount "$MNT" >/dev/null
    ct_fsck "$dev" >"$FSCKOUT$1" 2>&1 && ok=ok || ok=bad
    losetup -d "$dev" 2>/dev/null || true
    echo "$rc $g0 $g1 $((b1 - b0)) $ok $seen $((s1 - s0))"
}
read -r RC G0 G1 DB OK SEEN DS <<<"$(probe 0)"
read -r RCK K0 K1 DBK OKK SEENK DSK <<<"$(probe 1)"
log "link unknown: growfs rc $RC, layout_gen $G0 -> $G1, free delta $DB, size delta after remount $DS, fsck $OK"
log "control (credit kept): growfs rc $RCK, layout_gen $K0 -> $K1, free delta $DBK, fsck $OKK"
[ "$SEEN" = 1 ] && [ "$SEENK" = 1 ] || { fail "setup: the grow's table link was not reported unknown (no link on this grow?)"; ct_exit; }
[ "$RC" != 0 ] && [ "$G1" = "$G0" ] && pass "1: the grow failed and published nothing (layout_gen $G0)" ||
    fail "1: a grow whose link outcome was unknown published (rc $RC, layout_gen $G0 -> $G1)"
[ "$DB" = 0 ] && pass "2: the pool credit came back out (free blocks unchanged)" ||
    fail "2: the stopped grow left $DB free blocks credited"
[ "$OK" = ok ] && [ "$DS" = 0 ] && pass "3: after a remount the size is unchanged and fsck is clean" ||
    fail "3: after the remount: size delta $DS, fsck $OK: $(grep -m3 '^ERR' "${FSCKOUT}0" 2>/dev/null | tr '\n' ' ')"
[ "$DBK" -gt 0 ] && pass "control: with the credit kept, statfs counted $DBK blocks the volume does not have" ||
    fail "control: the kept credit did not show ($DBK) -- 2 cannot tell"
ct_exit
