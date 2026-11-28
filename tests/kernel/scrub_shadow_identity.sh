#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# the scrub never lays one file's shadow over another file's record
#
# The scrub's deciding pass reads an in-core inode's record through the
# shadow overlay: a file being written owns blocks only its shadow names
# (scrub_spares_unpublished.sh). ilookup() answers by number, and the
# shadow belongs to the generation the object was read as. Laid over a
# record of ANOTHER generation -- the number freed and re-created on the
# device while this node's object lived -- it replaced that file's
# extents with the old one's, and the blocks the new record names looked
# unreferenced: the verdict that frees (audit 2026-11-22 N-146). The
# scrub now marks both when the generations differ.
#
# Staged on one node: a file is written and held unpublished
# (scrub_shadow_probe); its number is re-created on the device as a copy
# of another file Z's record (inode_lock_poke --clone), and Z's own
# record stripped, so Z's blocks are named by the re-created record alone.
# The scrub must reclaim none of them.
# DISCRIMINATION: scrub_shadow_any_identity=1 -- the overlay over any
# generation, as before: Z's blocks are reclaimed.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
[ -w /sys/module/cetrafs/parameters/scrub_shadow_any_identity ] || { skip "scrub_shadow_any_identity is missing"; ct_exit; }

PROBE="$(ct_helper scrub_shadow_probe)"
POKE="$(ct_helper inode_lock_poke)"
BLOCKS=2000
ZBLOCKS=64
HOLD=20
ct_sysctl_set vm.dirty_ratio 90
ct_sysctl_set vm.dirty_background_ratio 80
ct_sysctl_set vm.dirty_expire_centisecs 6000

OUT="$(ct_tmp shid-out)"
DEV="$(ct_dev 900 shid)"
MNT="$(ct_mnt shid)"
ct_param_set trim_quarantine_secs 1 # else every claim holds the scrub off for 600 s
ct_param_set scrub_interval_secs 2
ct_param_set scrub_gap_floor_secs 1
ct_param_set scrub_gap_secs 1

# <label> <any_identity 0|1> -> GOT: blocks the scrub reclaimed; FOREIGN
round() {
    local label="$1" any="$2" proc zino lino pid c0 r0 f0 rc=0
    ct_mkfs_small "$DEV" >/dev/null
    ct_mount "$DEV" "$MNT"
    require_cetrafs_mount "$MNT"
    proc="$(ct_procdir "$DEV")"
    dd if=/dev/urandom of="$MNT/z" bs=4096 count="$ZBLOCKS" conv=fsync status=none
    zino="$(stat -c %i "$MNT/z")"
    ct_param_set scrub_ignore_alloc_seq 1 # the write moves the group's count; isolate the overlay
    ct_param_set scrub_shadow_any_identity "$any"
    : >"$OUT"
    "$PROBE" "$MNT/live" "$BLOCKS" "$HOLD" >"$OUT" 2>&1 &
    pid=$!
    wait_for 60 'grep -q "^written:" "'"$OUT"'"' || { fail "$label: setup: the probe never finished writing"; ct_exit; }
    lino="$(stat -c %i "$MNT/live")"
    "$POKE" "$DEV" --clone "$lino" "$zino" >/dev/null
    "$POKE" "$DEV" --peer-strip "$zino" 7 >/dev/null
    r0="$(sed -n 's/^scrub_reclaimed: //p' "$proc/info")"
    c0="$(sed -n 's/^scrub_cycles: //p' "$proc/info")"
    f0="$(sed -n 's/^scrub_shadow_foreign: //p' "$proc/info")"
    ct_param_set scrub 1
    wait_for 40 '[ "$(( $(sed -n "s/^scrub_cycles: //p" "'"$proc"'/info") - '"$c0"' ))" -ge 2 ]' ||
        { fail "$label: setup: the scrub ran fewer than two cycles while the file was held"; ct_exit; }
    ct_param_set scrub 0
    GOT=$(($(sed -n 's/^scrub_reclaimed: //p' "$proc/info") - r0))
    FOREIGN=$(($(sed -n 's/^scrub_shadow_foreign: //p' "$proc/info") - f0))
    kill -0 "$pid" 2>/dev/null || { fail "$label: setup: the probe was no longer holding the file when the scrub finished"; ct_exit; }
    wait "$pid" || rc=$?
    ct_param_set scrub_shadow_any_identity 0
    ct_param_set scrub_ignore_alloc_seq 0
    log "$label: reclaimed $GOT block(s), $FOREIGN record(s) of another generation (probe rc=$rc)"
    ct_umount "$MNT" || true
}

round fix 0
[ "$FOREIGN" -gt 0 ] && pass "fix: the scrub saw the in-core object was another generation's" ||
    fail "fix: the generation mismatch was never seen"
[ "$GOT" = 0 ] && pass "fix: no block of the re-created record was reclaimed" ||
    fail "fix: the scrub reclaimed $GOT block(s) the re-created record names"

round control 1
[ "$GOT" -ge "$ZBLOCKS" ] &&
    pass "control: with the shadow laid over any generation the scrub reclaimed $GOT block(s) the record names" ||
    fail "control: only $GOT block(s) reclaimed even with the old overlay -- the round cannot see the fix"
ct_exit
