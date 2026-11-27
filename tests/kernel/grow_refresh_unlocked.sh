#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a layout refresh does not wait behind a live grow while nothing has moved
#
# A live grow holds layout_mutex across its whole walk and commit, and
# every layout refresh took it -- the heartbeat, the address check in
# writeback, a Zone Group claim -- so each slept uninterruptibly behind
# the grow although block 0 still named the layout it had (audit
# 2026-11-22 N-62). A refresh now answers "current" without the mutex
# when a fresh read of block 0 names the published layout, and takes it
# only when the layout moved.
#
# A grow is held inside its commit, before the superblock swap
# (grow_publish_stall_ms), while the heartbeat beats every second:
#   1. refreshes complete during the hold (layout_refresh_calls moves);
#   2. the grow then publishes, and this node has the new layout;
#   3. fsck is clean.
#
# DISCRIMINATION: layout_refresh_always_locked takes the mutex on every
# refresh, as before; no refresh completes during the hold.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
P=/sys/module/cetrafs/parameters
for k in grow_publish_stall_ms layout_refresh_always_locked; do
    [ -w "$P/$k" ] || { skip "$k is missing"; ct_exit; }
done
MNT="$(ct_mnt gru)"
ct_track mnt "$MNT"
ct_param_set hb_interval_secs 1
ct_param_set grow_publish_stall_ms 0
ct_param_set layout_refresh_always_locked 0

held_now() { # 0 once the grow says it is held before its publish
    local o
    o="$(dmesg_since "$MK")"
    case "$o" in *"before the publish"*) return 0 ;; esac
    return 1
}
# <always_locked 0|1> -> "<refreshes during the hold> <growfs rc> <gen before> <gen after> <fsck ok|bad> <held 0|1>"
probe() {
    local img dev pd g0 g1 c0 c1 rc=0 ok held=0 gpid
    img="$(ct_image 1600 "gru$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs "$dev" -s 600M -b 512 -z 1 -J 0 -N 1024 -f >/dev/null
    ct_mount "$dev" "$MNT"
    pd="$(ct_procdir "$dev")"
    g0="$(sed -n 's/^layout_gen: //p' "$pd/info")"
    ct_param_set layout_refresh_always_locked "$1"
    ct_param_set grow_publish_stall_ms 4000
    MK="$(dmesg_mark)"
    ct_growfs "$dev" -s 1200M >/dev/null 2>&1 &
    gpid=$!
    wait_for 10 held_now && held=1
    c0="$(sed -n 's/^layout_refresh_calls: //p' "$pd/info")"
    sleep 2.5
    c1="$(sed -n 's/^layout_refresh_calls: //p' "$pd/info")"
    wait "$gpid" || rc=$?
    ct_param_set grow_publish_stall_ms 0
    ct_param_set layout_refresh_always_locked 0
    g1="$(sed -n 's/^layout_gen: //p' "$pd/info")"
    ct_umount "$MNT" >/dev/null
    ct_fsck "$dev" >/dev/null 2>&1 && ok=ok || ok=bad
    losetup -d "$dev" 2>/dev/null || true
    echo "$((c1 - c0)) $rc $g0 $g1 $ok $held"
}
read -r N RC G0 G1 OK HELD <<<"$(probe 0)"
read -r NK RCK K0 K1 OKK HELDK <<<"$(probe 1)"
log "refreshes completed during the held grow: $N (control, always locked: $NK)"
[ "$HELD" = 1 ] && [ "$HELDK" = 1 ] || { fail "setup: the grow was not held before its publish"; ct_exit; }
[ "$N" -ge 2 ] && pass "1: $N refreshes completed while the grow held layout_mutex" ||
    fail "1: only $N refreshes completed while the grow held layout_mutex"
[ "$RC" = 0 ] && [ "$G1" != "$G0" ] && [ "$RCK" = 0 ] && [ "$K1" != "$K0" ] &&
    pass "2: both grows published (layout_gen $G0 -> $G1)" ||
    fail "2: a grow did not publish (rc $RC/$RCK, layout_gen $G0 -> $G1, control $K0 -> $K1)"
[ "$OK" = ok ] && [ "$OKK" = ok ] && pass "3: fsck is clean after both grows" || fail "3: fsck: $OK / $OKK"
[ "$NK" = 0 ] && pass "control: with every refresh locked none completed during the hold -- the suite discriminates" ||
    fail "control: $NK refreshes completed with every refresh locked -- 1 cannot tell"
ct_exit
