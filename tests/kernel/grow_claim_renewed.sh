#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a live grow renews its growfs claim while the kernel writes under it
#
# growfs renews its claim on a SIGALRM timer, and the handler cannot run
# while growfs sits in CETRAFS_IOC_GROW. The walk reads one header per
# new Block Group, so a large grow on a slow LUN ran longer than a watch
# window with the claim's hb_seq standing still: a second grower, an
# fsck -r or a mount gate could call it dead and reap it while the
# credits, the links and the publish went on under it (audit 2026-11-22
# N-124). The kernel now renews the claim -- one swap that requires it to
# be the caller's -- before each of those writes and every
# CETRAFS_REPAIR_RENEW_SECS of the walk.
#
# The kernel's first renewal used to wait a whole interval into the
# call, as if the claim had been renewed on entry; growfs's last one can
# be an interval older, so the claim stood still for up to two -- the
# tool's whole lease -- before the walk even began to count. It is now
# due at the walk's first chance.
#
# A grow adds about twenty 512 MiB groups (sparse) and each header check
# is stretched (grow_walk_stall_ms), so the walk lasts about twenty
# seconds. Once growfs is seen inside the ioctl (its kernel stack):
#   3. the claim's hb_seq moves within 3 s of that (the first renewal
#      is not an interval late);
#   1. read twice more, six seconds apart, both inside the ioctl, it
#      moved between the two;
#   2. the grow published, growfs reports success (its own lease reads
#      the kernel's renewals, not a lapse), and fsck is clean after a
#      remount.
#
# DISCRIMINATION: grow_claim_renew_off only checks the claim, as before;
# hb_seq then stands still across the same interval, and growfs, seeing
# no renewal for longer than its lease, fails a grow that published.
# 3 has no knob: with the first renewal an interval late (fs.c's
# claim_renewed set to the entry time) it fails, the first move coming
# about five seconds in.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in grow_walk_stall_ms grow_claim_renew_off; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
NPOKE="$(ct_helper node_poke)"
MNT="$(ct_mnt gcr)"
ct_track mnt "$MNT"
ct_param_set grow_walk_stall_ms 0
ct_param_set grow_claim_renew_off 0
P=/sys/module/cetrafs/parameters

hb_of() { "$NPOKE" "$1" "$2" 2>&1 | sed -n 's/.*hb_seq=\([0-9]*\).*/\1/p'; }
in_ioctl() { grep -q cetrafs_ "/proc/$1/stack" 2>/dev/null; }

# <renew_off 0|1> -> "<growfs rc> <gen before> <gen after> <fsck> <row> <hb0> <hb1>
#                     <both reads inside the ioctl 0|1> <first renewal, tenths of a second after entry, or none>"
probe() {
    local img dev pd g0 g1 rc=0 r row="" st ok hb0="" hb1="" inside=0 gpid gfs="" ref="" first=none i
    img="$(ct_image 11000 "gcr$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs "$dev" -s 600M -b 512 -z 1 -J 0 -N 1024 -f >/dev/null
    ct_mount "$dev" "$MNT"
    pd="$(ct_procdir "$dev")"
    g0="$(sed -n 's/^layout_gen: //p' "$pd/info")"
    echo "$1" >$P/grow_claim_renew_off
    echo 1000 >$P/grow_walk_stall_ms
    ct_growfs "$dev" -s 10600M >/dev/null 2>&1 &
    gpid=$!
    for _ in $(seq 1 40); do
        sleep 0.2
        for r in $(seq 0 63); do
            st="$("$NPOKE" "$img" "$r" 2>&1 || true)"
            case "$st" in *state=2*) row="$r"; break ;; esac
        done
        [ -n "$row" ] && break
    done
    for _ in $(seq 1 50); do
        gfs="$(pgrep -P "$gpid" -x growfs.cetra || true)"
        [ -n "$gfs" ] && break
        sleep 0.1
    done
    if [ -n "$row" ] && [ -n "$gfs" ]; then
        # The last value before the call: anything after it is the kernel's.
        for _ in $(seq 1 300); do
            in_ioctl "$gfs" && break
            ref="$(hb_of "$img" "$row")"
            sleep 0.1
        done
        if in_ioctl "$gfs" && [ -n "$ref" ]; then
            for i in $(seq 0 40); do
                [ "$(hb_of "$img" "$row")" -gt "$ref" ] 2>/dev/null && { first=$i; break; }
                sleep 0.1
            done
            hb0="$(hb_of "$img" "$row")"
            sleep 6
            hb1="$(hb_of "$img" "$row")"
            in_ioctl "$gfs" && inside=1
        fi
    fi
    wait "$gpid" || rc=$?
    echo 0 >$P/grow_walk_stall_ms
    echo 0 >$P/grow_claim_renew_off
    g1="$(sed -n 's/^layout_gen: //p' "$pd/info")"
    ct_umount "$MNT" >/dev/null
    ct_mount "$dev" "$MNT"
    ct_umount "$MNT" >/dev/null
    ct_fsck "$dev" >/dev/null 2>&1 && ok=ok || ok=bad
    echo "$rc $g0 $g1 $ok ${row:-none} ${hb0:-x} ${hb1:-x} $inside $first"
}
read -r RC G0 G1 OK ROW A0 A1 W F <<<"$(probe 0)"
read -r RCc H0 H1 OKc ROWc B0 B1 Wc Fc <<<"$(probe 1)"
log "renewed: growfs rc $RC, layout_gen $G0 -> $G1, fsck $OK, row $ROW hb_seq $A0 -> $A1 (inside $W, first move after $F tenths of a second)"
log "control: growfs rc $RCc, layout_gen $H0 -> $H1, fsck $OKc, row $ROWc hb_seq $B0 -> $B1 (inside $Wc, first move ${Fc})"
[ "$ROW" != none ] && [ "$ROWc" != none ] && [ "$A0" != x ] && [ "$B0" != x ] ||
    { fail "setup: the grow's claim row was never found, or growfs never entered the ioctl"; ct_exit; }
[ "$W" = 1 ] && [ "$Wc" = 1 ] ||
    { fail "setup: growfs had left the ioctl before the second read -- the interval was not inside it"; ct_exit; }
[ "$F" != none ] && [ "$F" -lt 30 ] && pass "3: the kernel's first renewal came ${F} tenths of a second into the call" ||
    fail "3: no renewal within 3 s of entering the call (first move: $F, in tenths of a second)"
[ "$A1" -gt "$A0" ] && pass "1: the claim's hb_seq moved inside the ioctl ($A0 -> $A1)" ||
    fail "1: the claim's hb_seq stood still for six seconds inside the ioctl ($A0)"
[ "$RC" = 0 ] && [ "$G1" != "$G0" ] && [ "$OK" = ok ] && pass "2: the grow published and fsck is clean" ||
    fail "2: grow rc $RC, layout_gen $G0 -> $G1, fsck $OK"
[ "$RCc" != 0 ] && [ "$H1" != "$H0" ] &&
    pass "control: growfs failed a grow that published (rc $RCc) when nothing renewed during the ioctl" ||
    fail "control: growfs rc $RCc, layout_gen $H0 -> $H1 -- the lapse 2 guards against did not show"
[ "$B1" = "$B0" ] && pass "control: checking only, hb_seq stood still ($B0) -- the suite discriminates" ||
    fail "control: hb_seq moved without the renewal ($B0 -> $B1) -- the suite cannot tell"
ct_exit
