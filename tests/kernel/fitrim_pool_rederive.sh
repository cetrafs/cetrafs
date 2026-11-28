#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a Zone Group re-cached during a release leaves the drained group out
#
# A Block Group's release drains it out of owned_bgs, proves it empty,
# discards it and swaps its descriptor to FREE. Every deriver of
# owned_bgs set the bit of every group of an owned Zone Group, drained
# or not, so a Zone Group re-cached in that window -- a re-attach of a
# Zone Group this node owns -- made the drained group allocatable again.
# A write landing there was zeroed by the discard and its blocks were
# published FREE with the file still naming them.
#
# Staged on FITRIM's pool pass, which claims a pool group and releases
# it under release_rwsem while the heartbeat runs: the hand-back discard
# is held (discard_issue_stall_ms), the heartbeat is made to forget and
# re-attach Zone Group 0 (test_uncache_zg -- the trigger is test-only; in
# production a re-cache during a drain needs a second claim of the same
# Zone Group to land between a claimer's cache test and its claim), and
# an O_DIRECT write is sent while the group is held.
#
# DISCRIMINATION: drain_rederive_ignored=1, the old derivers: the write
# lands in the drained group during the hold, and fsck finds the group
# holding blocks it was releasing. Fixed: the write waits for the release, and
# fsck is clean.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
command -v fstrim >/dev/null || { skip "no fstrim(8)"; ct_exit; }
for k in discard_issue_stall_ms test_uncache_zg drain_rederive_ignored fitrim_pool_stall_ms; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
BGPOKE="$(ct_helper bg_poke)"
ct_param_set scrub 0
compress_timing

# <control 0|1> -> sets LANDED_EARLY (the write finished inside the hold)
# and FSCK_ERR; fails the setup when the interleaving was not arranged.
round() {
    local ctl="$1" img dev mnt proc bg0 mark ft dd log pb t0 rc out i
    img="$(ct_big_image 1200 fprd$ctl)"
    dev="$(ct_loop "$img")"
    mnt="$(ct_mnt fprd$ctl)"
    [ "$(cat "/sys/block/$(basename "$dev")/queue/discard_max_bytes")" != 0 ] ||
        { skip "this loop device takes no discards (backing fs?)"; ct_exit; }
    ct_mkfs "$dev" -z 1 -b 512 -J 0 -N 1024 -f >/dev/null
    bg0="$("$BGPOKE" "$img" 0 --dump | sed -n 's/.*free_data_blocks=\([0-9]*\).*/\1/p')"
    [ -n "$bg0" ] && [ "$bg0" -gt 1024 ] || { fail "setup $ctl: cannot read Block Group 0's free count"; ct_exit; }
    ct_mount "$dev" "$mnt"
    require_cetrafs_mount "$mnt"
    proc="$(ct_procdir "$dev")"
    # Block Group 0 full; the bulk lands in a second group, which the
    # delete empties and the heartbeat hands back undiscarded.
    fallocate -l $(((bg0 - 256) * 4096)) "$mnt/pad"
    echo "discard=off" >"$proc/controls"
    mkdir "$mnt/bulk"
    for i in 1 2; do dd if=/dev/urandom of="$mnt/bulk/f$i" bs=1M count=32 conv=fsync status=none; done
    sync
    mark="$(dmesg_mark)"
    rm -rf "$mnt/bulk"
    sync
    wait_for 30 "dmesg_since '$mark' | grep -q 'handed back from ZG'" ||
        { fail "setup $ctl: the emptied Block Group was never handed back to the pool"; ct_exit; }
    sleep 2
    echo "discard=on" >"$proc/controls"

    ct_param_set drain_rederive_ignored "$ctl"
    ct_param_set fitrim_pool_stall_ms 1 # only for its "claimed" line
    ct_param_set discard_issue_stall_ms 12000
    mark="$(dmesg_mark)"
    fstrim "$mnt" >/dev/null 2>&1 &
    ft=$!
    # The pool group's hand-back discard, held.
    wait_for 40 "dmesg_since '$mark' | grep -q 'fitrim pool: BG [0-9]* claimed'" ||
        { fail "setup $ctl: the pool pass never claimed a group"; wait "$ft" || true; ct_exit; }
    pb="$(dmesg_since "$mark" | sed -n 's/.*fitrim pool: BG \([0-9]*\) claimed.*/\1/p' | head -1)"
    wait_for 30 "dmesg_since '$mark' | grep -q 'of BG $pb: pausing'" ||
        { fail "setup $ctl: the hand-back discard of BG $pb was never held"; wait "$ft" || true; ct_exit; }
    t0="$(date +%s)"
    ct_param_set test_uncache_zg 0
    wait_for 5 "dmesg_since '$mark' | grep -q 'forgetting ownership of ZG 0'" ||
        { fail "setup $ctl: the heartbeat never forgot Zone Group 0"; wait "$ft" || true; ct_exit; }
    # The same tick's claim pass re-attaches it. Waited for, not slept
    # for: a tick slowed by the rest of its work left the write to find
    # no owned Zone Group, and its ENOSPC said nothing about the derive.
    wait_for 15 "dmesg_since '$mark' | sed -n '/forgetting ownership of ZG 0/,\$p' | grep -q 'ZG claim: own 1 of'" ||
        { fail "setup $ctl: Zone Group 0 was never re-attached after it was forgotten"; wait "$ft" || true; ct_exit; }
    dd if=/dev/urandom of="$mnt/victim" bs=1M count=8 oflag=direct status=none &
    dd=$!
    LANDED_EARLY=0
    wait_for 4 "! kill -0 $dd 2>/dev/null" && LANDED_EARLY=1
    wait "$ft" || true
    DD_OK=1
    wait "$dd" || DD_OK=0
    [ "$DD_OK" = 1 ] || LANDED_EARLY=0 # an error inside the hold is not a write that landed
    ct_param_set discard_issue_stall_ms 0
    ct_param_set fitrim_pool_stall_ms 0
    log="$(dmesg_since "$mark")"
    # The re-attach ran while the group was held: the hold ended after it.
    [ $(($(date +%s) - t0)) -ge 2 ] && grep -q "of BG $pb: pausing" <<<"$log" ||
        { fail "setup $ctl: the hold of BG $pb did not span the re-attach"; ct_exit; }
    ct_param_set drain_rederive_ignored 0
    sync
    # Where the write landed: the control's verdict means something only
    # if it went into the group being released (on a slow run it can go
    # elsewhere, and fsck is then clean for a reason that is not the fix).
    VICTIM_PHYS="$(filefrag -v "$mnt/victim" 2>/dev/null | awk -F: '$1 ~ /^ *[0-9]+$/ { split($3, a, "[.][.]"); print a[1] + 0 }' | tr '\n' ' ')"
    ct_umount "$mnt"
    PB_IN=0 PB_ID="$pb"
    if [ "$DD_OK" = 1 ]; then
        local pbs pbl p
        pbs="$("$BGPOKE" "$img" "$pb" --dump | sed -n 's/.*start_block=\([0-9]*\).*/\1/p')"
        pbl="$("$BGPOKE" "$img" "$pb" --dump | sed -n 's/.*length_blocks=\([0-9]*\).*/\1/p')"
        for p in $VICTIM_PHYS; do
            [ -n "$pbs" ] && [ "$p" -ge "$pbs" ] && [ "$p" -lt $((pbs + pbl)) ] && PB_IN=1
        done
    fi
    out="$(ct_fsck "$dev" 2>&1)" && rc=0 || rc=$?
    FSCK_ERR="$(grep -m3 '^ERR' <<<"$out" | tr '\n' ' ' || true)"
    [ "$rc" = 0 ] && FSCK_ERR=""
    [ "$rc" = 0 ] || [ -n "$FSCK_ERR" ] || FSCK_ERR="exit $rc"
    losetup -d "$dev" 2>/dev/null || true
    rm -f "$img"
}

log "control: derivers ignore the drain (the old code)"
round 1
[ "$LANDED_EARLY" = 1 ] && pass "control setup: the write completed while the drained group was held" ||
    { fail "control setup: the write did not complete inside the hold -- the round cannot see the race"; ct_exit; }
[ "$PB_IN" = 1 ] && pass "control setup: the write's blocks are in the group being released (BG $PB_ID)" ||
    { fail "control setup: the write landed outside the group being released (blocks: $VICTIM_PHYS) -- the round cannot see the race"; ct_exit; }
[ -n "$FSCK_ERR" ] && pass "control: the write landed in the group being released, and fsck finds it ($FSCK_ERR)" ||
    fail "control: fsck is clean with the old derivers -- the round does not reach the race"

log "fixed: a drained group stays drained"
round 0
[ "$LANDED_EARLY" = 0 ] && pass "fixed: the write waited for the release" ||
    fail "fixed: the write completed inside the hold -- it allocated somewhere it may not"
[ "$DD_OK" = 1 ] && pass "fixed: and then completed" || fail "fixed: the write failed after the release"
[ -z "$FSCK_ERR" ] && pass "fixed: fsck clean" || fail "fixed: fsck: $FSCK_ERR"
ct_exit
