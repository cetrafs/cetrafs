#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a heartbeat's hand-back discards at most handback_discard_mib, and the rest follows on later beats
#
# A delete of a big image empties many Block Groups at once, and the next
# heartbeat handed them all back, discarding each whole: the array took
# one UNMAP burst the size of everything freed while it served every
# node's writes. The pass was budgeted in time only, so a fast array got
# it all at once. Now a pass also stops once it has sent
# handback_discard_mib (procfs controls, per mount; the module parameter
# seeds new mounts); the groups left stay empty and owned, and go on
# later beats. A pass's first group always goes, however large.
#
#   0. a new mount shows the module parameter's value in its controls,
#      and the control refuses what is not a number of MiB.
# About ten empty Block Groups, held back, then released:
#   setup: with no cap (0), every one goes back within the first window,
#          and none is kept by the cap -- the count the capped round
#          must reach;
#   1. with a 1 MiB cap (under one group), the same window hands back
#      only a few and counts groups kept by the cap;
#   2. the capped round keeps going: every group is handed back in the
#      end, none stranded.
#
# DISCRIMINATION: the setup round is the cap switched off, and it hands
# back every group in the window step 1 requires to hand back fewer.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
P=/sys/module/cetrafs/parameters
for p in handback_discard_mib bg_release_off; do
    [ -w $P/$p ] || { skip "$p is missing"; ct_exit; }
done
MNT="$(ct_mnt hbdc)"
ct_track mnt "$MNT"
for k in handback_discard_mib bg_release_off; do
    ct_param_set "$k" "$(cat $P/$k)"
done
ct_param_set scrub 0
ct_param_set auto_defrag 0
compress_timing
WINDOW=3

# <tag> <cap MiB> -> HANDED (in the window), CAPPED; FINAL (after waiting) when <cap> != 0
round() {
    local img dev proc h0 k0 t
    img="$(ct_big_image 5800 "hbdc$1")"
    dev="$(ct_loop "$img")"
    [ "$(cat "/sys/block/$(basename "$dev")/queue/discard_max_bytes")" != 0 ] ||
        { skip "this loop device takes no discards"; ct_exit; }
    ct_mkfs "$dev" -z 1 -b 512 -J 0 -N 1024 -f >/dev/null
    ct_param_set bg_release_off 1
    ct_param_set handback_discard_mib 777
    ct_mount "$dev" "$MNT"
    proc="$(ct_procdir "$dev")"
    info() { awk -v k="$1:" '$1 == k { print $2 }' "$proc/info"; }
    if [ "$1" = n ]; then
        ctl="$(cat "$proc/controls")"
        grep -q '^handback_discard_mib: 777$' <<<"$ctl" &&
            pass "0: a new mount starts with the module parameter's cap (777 MiB)" ||
            fail "0: controls show '$(grep handback_discard <<<"$ctl")', not the parameter's 777"
        if echo "handback_discard_mib=lots" >"$proc/controls" 2>/dev/null ||
            echo "handback_discard_mib=-1" >"$proc/controls" 2>/dev/null; then
            fail "0: the control took a value that is not a number of MiB"
        else
            pass "0: the control refuses 'lots' and -1"
        fi
    fi
    echo "handback_discard_mib=$2" >"$proc/controls"
    grep -q "^handback_discard_mib: $2\$" "$proc/controls" || { fail "setup: the control did not take $2"; ct_exit; }
    sleep 1
    h0="$(info discard_handback_bgs)"; k0="$(info discard_handback_capped)"
    ct_param_set bg_release_off 0
    sleep "$WINDOW"
    HANDED=$(($(info discard_handback_bgs) - h0))
    CAPPED=$(($(info discard_handback_capped) - k0))
    FINAL=$HANDED
    if [ "$2" != 0 ]; then
        for t in $(seq 1 60); do
            FINAL=$(($(info discard_handback_bgs) - h0))
            [ "$FINAL" -ge "$TOTAL" ] && break
            sleep 1
        done
    fi
    ct_param_set bg_release_off 1
    ct_umount "$MNT"
    losetup -d "$dev" 2>/dev/null || true
    rm -f "$img"
}

round n 0
TOTAL=$HANDED
log "no cap: $HANDED handed back in ${WINDOW}s, $CAPPED kept by the cap"
[ "$TOTAL" -ge 6 ] && [ "$CAPPED" = 0 ] ||
    { fail "setup: with no cap, $TOTAL group(s) handed back in ${WINDOW}s and $CAPPED kept by the cap"; ct_exit; }

round c 1
log "1 MiB cap: $HANDED handed back in ${WINDOW}s, $CAPPED kept by the cap, $FINAL in the end"
[ "$HANDED" -ge 1 ] && [ "$HANDED" -le $((TOTAL / 2)) ] && [ "$CAPPED" -ge 1 ] &&
    pass "1: capped, $HANDED of $TOTAL groups went back in ${WINDOW}s; $CAPPED kept for later beats" ||
    fail "1: capped, $HANDED of $TOTAL groups went back in ${WINDOW}s, $CAPPED kept by the cap"
[ "$FINAL" -ge "$TOTAL" ] &&
    pass "2: every group went back in the end ($FINAL of $TOTAL)" ||
    fail "2: only $FINAL of $TOTAL groups went back within a minute of beats"
ct_exit
