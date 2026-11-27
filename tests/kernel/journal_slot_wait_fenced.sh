#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a writer waiting for a journal slot is let go by a fence, not by the slot
#
# A journaled write that finds every slot in flight waits for one to come
# back, uninterruptibly. The fence was checked only after the wait, so a
# node fenced meanwhile kept the waiter asleep for as long as the writes
# in flight took -- on a stalled path, indefinitely -- although the entry
# it waited to write could never commit (audit 2026-11-22 N-114). The
# wait now ends on the fence too, and the write is refused.
#
# Staged with one slot (journal_slots_max=1): writer 1 takes it and is
# held 8 s between its entry and its target write
# (journal_target_stall_ms); writer 2 waits for a slot; a peer then bumps
# this node's fence epoch and the heartbeat self-fences it:
#   1. writer 2 comes back with an error while writer 1 is still held.
#
# DISCRIMINATION: journal_slot_wait_fence_blind=1 (the wait ends only on a
# slot, as before): writer 2 comes back only after writer 1 does.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in journal_slots_max journal_target_stall_ms journal_slot_wait_fence_blind; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
NODE_POKE="$(ct_helper node_poke)"
MNT="$(ct_mnt jswf)"
ct_track mnt "$MNT"
ct_param_set hb_interval_secs 1
ct_param_set journal_slot_wait_fence_blind 0
ct_param_set journal_target_stall_ms 0

# <blind 0|1> -> "<writer 2 result> <writer 1 still held when 2 finished 0|1> <fenced 0|1> <writer 2 waited 0|1>"
round() {
    local dev r1 r2 w1 w2 mk dl fenced=0 waited=1 before=0 i nid
    dev="$(ct_dev 560 "jswf$1")"
    r1="$(ct_tmp jswf1)"
    r2="$(ct_tmp jswf2)"
    ct_mkfs "$dev" -z 1 -b 512 -J 4 -M 4 -N 1024 -f >/dev/null
    ct_param_set journal_slots_max 1
    ct_mount "$dev" "$MNT"
    ct_param_set journal_slots_max 0
    nid="$(sed -n 's/^this_node_id: //p' "$(ct_procdir "$dev")/info")"
    mkdir "$MNT/d1" "$MNT/d2"
    sync
    ct_param_set journal_slot_wait_fence_blind "$1"
    ct_param_set journal_target_stall_ms 8000
    (: >"$MNT/d1/a" 2>/dev/null && echo ok >"$r1" || echo err >"$r1") &
    w1=$!
    sleep 0.7
    (: >"$MNT/d2/b" 2>/dev/null && echo ok >"$r2" || echo err >"$r2") &
    w2=$!
    sleep 0.7
    [ -s "$r2" ] && waited=0
    mk="$(dmesg_mark)"
    "$NODE_POKE" "$dev" "$nid" --bump-fence 1 >/dev/null
    for i in $(seq 1 60); do
        [ -s "$r2" ] && break
        sleep 0.1
    done
    [ -s "$r2" ] && [ ! -s "$r1" ] && before=1
    wait "$w1" "$w2" || true
    ct_param_set journal_target_stall_ms 0
    ct_param_set journal_slot_wait_fence_blind 0
    dl="$(dmesg_since "$mk")"
    case "$dl" in *SELF-FENCED*) fenced=1 ;; esac
    ct_umount "$MNT" >/dev/null 2>&1 || true
    RES="$(cat "$r2" 2>/dev/null || echo none) $before $fenced $waited"
}
round 0
read -r F2 FB FF FW <<<"$RES"
round 1
read -r C2 CB CF CW <<<"$RES"
log "fence-aware: writer 2 '$F2', back before writer 1: $FB, fenced $FF"
log "control (fence-blind): writer 2 '$C2', back before writer 1: $CB, fenced $CF"
[ "$FW" = 1 ] && [ "$CW" = 1 ] && [ "$FF" = 1 ] && [ "$CF" = 1 ] ||
    { fail "setup: writer 2 did not wait, or the node was not fenced (waited $FW/$CW, fenced $FF/$CF)"; ct_exit; }
[ "$FB" = 1 ] && [ "$F2" = err ] && pass "1: the fence let writer 2 go with an error while writer 1 was still held" ||
    fail "1: writer 2 ('$F2') waited for writer 1's slot after the fence"
[ "$CB" = 0 ] && pass "control: fence-blind, writer 2 came back only after writer 1 -- the suite discriminates" ||
    fail "control: writer 2 came back before writer 1 even fence-blind -- 1 cannot tell"
ct_exit
