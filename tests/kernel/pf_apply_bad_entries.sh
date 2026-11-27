#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a pending-free entry naming no data region is counted as damage, and bits found already free are counted
#
# A drain applies each queued free. An entry whose LBA is in no data
# region of the current layout was logged and consumed, with no damage
# count, unlike its two neighbours -- an entry naming another Zone
# Group's group, or crossing out of one (audit 2026-11-22 N-202). And
# bits an apply found already clear (a replayed entry, or a double free)
# were skipped in silence (N-203); they are now counted
# (pf_apply_already_free), as a replay is not damage by itself.
#
#   1. an entry naming the inode table: the damage count moves, the
#      volume's data is untouched;
#   2. the same leaked range queued and drained twice: the second apply
#      counts every block as already free.
#
# DISCRIMINATION: pf_apply_uncounted=1 (the old apply) -- neither count
# moves.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
LEAK="$(ct_helper data_leak_poke)"
PENDPOKE="$(ct_helper pending_poke)"
SBPOKE="$(ct_helper sb_poke)"
for k in pf_apply_uncounted hb_drain_off; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
N=100
MNT="$(ct_mnt pfbad)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set hb_drain_off 1
ct_param_set pf_apply_uncounted 0
P=/sys/module/cetrafs/parameters

# drain <img>: let the heartbeat drain ZG 0's queue until it is empty
drain() {
    local i
    echo 0 >$P/hb_drain_off
    for i in $(seq 60); do
        [ "$("$PENDPOKE" "$1" dump 0 | grep -c .)" -eq 0 ] && break
        sleep 0.5
    done
    sleep 1
    echo 1 >$P/hb_drain_off
}

# <tag> <uncounted 0|1> -> RES
round() {
    local img dev lba itab info c0 c1 a0 a1
    img="$(ct_image 560 "pfbad$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs_small "$dev" >/dev/null
    itab="$("$SBPOKE" "$dev" | sed -n 's/^inode_table_start=//p')"
    lba="$("$LEAK" "$dev" 0 100 "$N" | sed -n 's/.* lba \([0-9]*\).*/\1/p')"
    [ -n "$lba" ] && [ -n "$itab" ] || { RES="setup=no"; return; }
    ct_mount "$dev" "$MNT"
    info="$(ct_procdir "$dev")/info"
    echo "$2" >$P/pf_apply_uncounted
    # 1: an entry naming the inode table
    c0="$(sed -n 's/^corruptions: //p' "$info")"
    "$PENDPOKE" "$img" add 0 "$((itab + 2))" 1 >/dev/null
    drain "$img"
    c1="$(sed -n 's/^corruptions: //p' "$info")"
    # 2: the leaked range freed, then queued again
    "$PENDPOKE" "$img" add 0 "$lba" "$N" >/dev/null
    drain "$img"
    a0="$(sed -n 's/^pf_apply_already_free: //p' "$info")"
    "$PENDPOKE" "$img" add 0 "$lba" "$N" >/dev/null
    drain "$img"
    a1="$(sed -n 's/^pf_apply_already_free: //p' "$info")"
    echo 0 >$P/pf_apply_uncounted
    ct_umount "$MNT"
    RES="setup=yes damage=$((c1 - c0)) already=$((a1 - a0)) itab_ok=$(ct_fsck "$dev" 2>&1 | grep -c 'root is not a dir' || true)"
}

round f 0
F="$RES"
log "fixed: $F"
round c 1
C="$RES"
log "control (uncounted): $C"
field() { tr ' ' '\n' <<<"$2" | sed -n "s/^$1=//p" | head -1; }
[ "$(field setup "$F")" = yes ] && [ "$(field setup "$C")" = yes ] ||
    { fail "setup: no leaked range or no inode table offset ($F / $C)"; ct_exit; }
[ "$(field damage "$F")" -ge 1 ] && [ "$(field itab_ok "$F")" = 0 ] &&
    pass "1: an entry naming the inode table counted as damage and freed nothing ($F)" || fail "1: $F"
[ "$(field already "$F")" = "$N" ] && pass "2: the second apply counted all $N blocks as already free ($F)" ||
    fail "2: $F"
[ "$(field damage "$C")" = 0 ] && [ "$(field already "$C")" = 0 ] &&
    pass "control: the old apply counted neither ($C)" ||
    fail "control: $C -- the knob does not reach the counts"
ct_exit
