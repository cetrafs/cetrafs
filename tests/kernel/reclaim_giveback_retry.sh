#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# an inode-number claim this node could not give back is retried
#
# Freeing an inode number claims its dead record (ns_lock_owner = this
# node), clears the bit, then RELEASES the record; a create that fails
# after its birth claim gives it back with BIRTH_ABORT. Either give-back
# failing was logged (or not even that: `(void)`) and left. The record
# then stayed locked by a node that keeps beating: every orphan scrub
# skipped it and every peer that drew the number abandoned it, for good.
# Now the heartbeat retries it.
#
# A: an unlink's evict, its RELEASE failing once.
# B: a create whose post-claim bit check fails (birth_check_fail), its
#    BIRTH_ABORT failing once.
# Each: the record must still be claimed right after, and released a few
# heartbeats later.
#
# C: the heartbeat's retry finds the record damaged
#    (reclaim_retry_damaged_once): given up once and counted as damage.
#
# DISCRIMINATION: with the give-backs fire-and-forget, both records still
# read ns_owner=<this node> when the wait ends; reclaim_retry_no_terminal=1
# requeues C's entry, which a later retry releases.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for p in reclaim_giveback_fail birth_check_fail; do
    [ -w "/sys/module/cetrafs/parameters/$p" ] || { skip "$p is missing"; ct_exit; }
done
LOCK_POKE="$(ct_helper inode_lock_poke)"

IMG="$(ct_image 560 rcgive)"
DEV="$(ct_loop "$IMG")"
MNT="$(ct_mnt rcgive)"
ct_mkfs_small "$DEV" >/dev/null
ct_param_set hb_interval_secs 2
ct_track mnt "$MNT"
ct_mount "$DEV" "$MNT"
require_cetrafs_mount "$MNT"
NID="$(sed -n 's/^this_node_id: //p' "$(ct_procdir "$DEV")/info")"

# check <label> <mark>: the inode the failed give-back names must be
# claimed now and released within 20 s.
check() {
    local ino d
    ino="$(dmesg_since "$2" | sed -n 's/.*inode ino=\([0-9]*\): reclaim claim not given back.*/\1/p' | head -1)"
    [ -n "$ino" ] || { fail "$1: setup: no give-back failed ($(dmesg_since "$2" | tail -2))"; return; }
    d="$("$LOCK_POKE" "$IMG" "$ino")"
    grep -q "ns_owner=$NID " <<<"$d" || { fail "$1: setup: ino $ino is not claimed by this node right after ($d)"; return; }
    for _ in $(seq 1 20); do
        grep -q 'ns_owner=65535' <<<"$("$LOCK_POKE" "$IMG" "$ino")" && { pass "$1: the heartbeat gave ino $ino back"; return; }
        sleep 1
    done
    fail "$1: ino $ino is still claimed by this node 20 s later ($("$LOCK_POKE" "$IMG" "$ino"))"
}

# --- A: RELEASE, from an unlink's evict.
echo a >"$MNT/a"; sync
MARK="$(dmesg_mark)"
ct_param_set reclaim_giveback_fail 1
rm "$MNT/a"
sync
check "A (release)" "$MARK"

# --- B: BIRTH_ABORT, from a create that fails after its claim.
MARK="$(dmesg_mark)"
ct_param_set birth_check_fail 1
ct_param_set reclaim_giveback_fail 1
if ( : >"$MNT/b" ) 2>/dev/null; then
    fail "B: setup: the create succeeded -- the injected bit-check failure did not fire"
else
    check "B (birth abort)" "$MARK"
fi
ct_param_set birth_check_fail 0
ct_param_set reclaim_giveback_fail 0

# --- C: a retry that can never succeed (the record fails its checks) is
# given up and counted as damage, not requeued every heartbeat for ever
# (audit 2026-11-22 N-102). <no_terminal 0|1> -> "given_up=N released=N"
retry_damaged() {
    local mark log
    echo "$1" >/sys/module/cetrafs/parameters/reclaim_retry_no_terminal
    echo c >"$MNT/c$1"
    sync
    mark="$(dmesg_mark)"
    echo 1 >/sys/module/cetrafs/parameters/reclaim_giveback_fail
    echo 1 >/sys/module/cetrafs/parameters/reclaim_retry_damaged_once
    rm "$MNT/c$1"
    sync
    for _ in $(seq 1 15); do
        log="$(dmesg_since "$mark")"
        grep -qE 'cannot be given back|given back by the heartbeat' <<<"$log" && break
        sleep 1
    done
    sleep 5 # a few more heartbeats: a requeued entry would retry
    log="$(dmesg_since "$mark")"
    echo 0 >/sys/module/cetrafs/parameters/reclaim_retry_no_terminal
    echo 0 >/sys/module/cetrafs/parameters/reclaim_retry_damaged_once
    echo "given_up=$(grep -c 'cannot be given back' <<<"$log" || true) released=$(grep -c 'given back by the heartbeat' <<<"$log" || true)"
}
if [ -w /sys/module/cetrafs/parameters/reclaim_retry_damaged_once ]; then
    ct_param_set reclaim_retry_no_terminal 0
    ct_param_set reclaim_retry_damaged_once 0
    RC="$(retry_damaged 0)"
    RCC="$(retry_damaged 1)"
    log "C: damaged on retry: $RC; control (requeued): $RCC"
    [ "$RC" = "given_up=1 released=0" ] && pass "C: a retry the record refuses for damage is given up, once ($RC)" ||
        fail "C: $RC"
    [ "$RCC" = "given_up=0 released=1" ] &&
        pass "C control: requeued, the entry was retried and released later ($RCC)" ||
        fail "C control: $RCC -- the knob does not reach the retry"
else
    fail "C: reclaim_retry_damaged_once is missing"
fi

ct_umount "$MNT"
# C marked the volume as needing fsck, as it must; nothing else may be wrong.
OUT="$(ct_fsck "$DEV" 2>&1 || true)"
ERRS="$(grep '^ERR' <<<"$OUT" | grep -v 'is marked as needing fsck' || true)"
grep -q 'is marked as needing fsck' <<<"$OUT" && pass "fsck: C's damage left the volume marked for fsck" ||
    fail "fsck: C's damage did not mark the volume for fsck"
[ -z "$ERRS" ] && pass "fsck: nothing else is wrong" || fail "fsck: $(head -3 <<<"$ERRS")"
ct_exit
