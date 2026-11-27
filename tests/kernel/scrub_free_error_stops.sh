#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a scrub free that fails stops that group's reclaim for the cycle
#
# The scrub frees a group's leaked runs one call each. A call that failed
# hard -- a write error, a fence, damage -- was followed by the next run's
# call in the same group, which met the same, each logging (audit
# 2026-11-22 N-247). Now the first hard failure ends that group for the
# cycle, and what is left stays allocated for the next.
#
#   setup: four separate leaked blocks in one group, every scrub free made
#          to fail (scrub_free_fail), the scrub run until a cycle ends;
#   1. one free call per cycle, not one per leaked run;
#   2. with the failure lifted, the four are reclaimed.
#
# DISCRIMINATION: scrub_free_error_continues=1 (the old loop) -- a call
# per leaked run, every cycle.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
LEAK="$(ct_helper data_leak_poke)"
for k in scrub_free_fail scrub_free_error_continues; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
MNT="$(ct_mnt scrubstop)"
ct_track mnt "$MNT"
ct_param_set trim_quarantine_secs 1 # else every claim holds the scrub off for 600 s
ct_param_set scrub_interval_secs 2
ct_param_set scrub_gap_floor_secs 1
ct_param_set scrub_gap_secs 1
ct_param_set scrub 0 # armed per round, below
ct_param_set scrub_free_fail 0
ct_param_set scrub_free_error_continues 0
P=/sys/module/cetrafs/parameters

# <tag> <continues 0|1> -> RES
round() {
    local dev pd c0 k0 c1 k1 r0 i
    dev="$(ct_dev 560 "scrubstop$1")"
    ct_mkfs_small "$dev" >/dev/null
    for i in 100 300 500 700; do "$LEAK" "$dev" 0 "$i" 1 >/dev/null; done
    ct_mount "$dev" "$MNT"
    pd="$(ct_procdir "$dev")"
    v() { sed -n "s/^$1: //p" "$pd/info"; }
    echo "$2" >$P/scrub_free_error_continues
    echo 1000 >$P/scrub_free_fail
    c0="$(v scrub_free_calls)"
    k0="$(v scrub_cycles)"
    echo 1 >$P/scrub
    for _ in $(seq 1 30); do
        [ $(($(v scrub_cycles) - k0)) -ge 2 ] && break
        sleep 1
    done
    echo 0 >$P/scrub
    sleep 3 # a cycle under way finishes
    c1="$(v scrub_free_calls)"
    k1="$(v scrub_cycles)"
    # 2: the failure lifted, the leaks go
    echo 0 >$P/scrub_free_fail
    echo 0 >$P/scrub_free_error_continues
    r0="$(v scrub_reclaimed)"
    echo 1 >$P/scrub
    for _ in $(seq 1 30); do
        [ $(($(v scrub_reclaimed) - r0)) -ge 4 ] && break
        sleep 1
    done
    echo 0 >$P/scrub
    sleep 3
    RES="cycles=$((k1 - k0)) calls=$((c1 - c0)) reclaimed=$(($(v scrub_reclaimed) - r0))"
    ct_umount "$MNT"
}

round f 0
F="$RES"
log "fixed: $F"
round c 1
C="$RES"
log "control (goes on): $C"
field() { tr ' ' '\n' <<<"$2" | sed -n "s/^$1=//p" | head -1; }
[ "$(field cycles "$F")" -ge 1 ] && [ "$(field calls "$F")" -ge 1 ] && [ "$(field cycles "$C")" -ge 1 ] ||
    { fail "setup: no scrub cycle tried a free ($F / $C)"; ct_exit; }
[ "$(field calls "$F")" -le "$(field cycles "$F")" ] && pass "1: one failed free per cycle, then the group stopped ($F)" ||
    fail "1: $F"
[ "$(field reclaimed "$F")" = 4 ] && pass "2: with the failure lifted, the four leaks were reclaimed ($F)" || fail "2: $F"
[ "$(field calls "$C")" -ge 4 ] && [ "$(field calls "$C")" -gt "$(field cycles "$C")" ] &&
    pass "control: going on, every leaked run got its own failing call ($C)" ||
    fail "control: $C -- the suite does not reach the per-run calls"
ct_exit
