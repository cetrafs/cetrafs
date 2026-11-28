#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a writer out of space while this node's own Zone Group claim finishes waits for it
#
# A claim's swap lands under the claim mutex, and the group is marked
# CLAIMING; its recount then runs with the mutex dropped, and only then
# is the group cached as ours. Between the two the device names this
# node and the cache does not. A writer whose owned groups are full
# meanwhile skips that group as "already ours" when it looks for one to
# claim -- correct only because it first waits for any claim in flight
# and then scans again (cetrafs_zg_claim_one_more()).
#
# Two Zone Groups; the mount owns one. Writer A fills it and claims the
# other, whose recount is held 4 s (zg_reconcile_stall_ms). Writer B
# starts inside the hold and needs space too:
#   fixed:   B waits for A's claim and writes;
# DISCRIMINATION: zg_claim_wait_off=1 -- B does not wait: no space.
# Setup: B started inside the hold (the pause logged before it, A still
# running when it began).
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for p in zg_reconcile_stall_ms zg_claim_wait_off; do
    [ -w "/sys/module/cetrafs/parameters/$p" ] || { skip "$p is missing"; ct_exit; }
done

# <tag> <wait_off> -> RB (B's dd status), INSIDE (1: B began in the hold)
round() {
    local tag="$1" off="$2" dev mnt p mark a rc free_mb
    dev="$(ct_loop "$(ct_image 1300 "zgci$tag")")"
    mnt="$(ct_mnt "zgci$tag")"
    ct_track mnt "$mnt"
    ct_mkfs "$dev" -z 2 -b 512 -J 0 -N 1024 -f >/dev/null
    ct_mount "$dev" "$mnt"
    require_cetrafs_mount "$mnt"
    p="$(ct_procdir "$dev")"
    free_mb="$(df -m --output=avail "$mnt" | tail -1 | tr -d ' ')"
    ct_param_set zg_claim_wait_off "$off"
    ct_param_set zg_reconcile_stall_ms 4000
    mark="$(dmesg_mark)"
    # A: more than one Zone Group holds -- it fills ours and claims the other.
    (dd if=/dev/zero of="$mnt/a" bs=1M count=$((free_mb / 2 + 16)) oflag=direct status=none 2>/dev/null) &
    a=$!
    INSIDE=0
    if wait_for 30 "[ -n \"\$(dmesg_since '$mark' | grep 'reconcile: delta dropped, pausing' || true)\" ]"; then
        kill -0 "$a" 2>/dev/null && INSIDE=1
    fi
    rc=0
    BERR="$(dd if=/dev/zero of="$mnt/b" bs=1M count=4 oflag=direct status=none 2>&1)" || rc=$?
    RB="$rc"
    wait "$a" || true
    ct_param_set zg_reconcile_stall_ms 0
    ct_param_set zg_claim_wait_off 0
    ct_umount "$mnt"
    OUT="$(ct_fsck "$dev" 2>&1)" && FSCK=0 || FSCK=1
    losetup -d "$dev" 2>/dev/null || true
}

round ctl 1
[ "$INSIDE" = 1 ] || { fail "control setup: writer B did not start inside A's held claim"; ct_exit; }
case "$RB:$BERR" in
0:*) fail "control: B wrote without the wait -- the round cannot see what the wait does" ;;
*"No space left"*) pass "control: without the wait, B gets ENOSPC beside A's claim in flight" ;;
*) fail "control: B failed for another reason: $BERR" ;;
esac
round fix 0
[ "$INSIDE" = 1 ] || { fail "setup: writer B did not start inside A's held claim"; ct_exit; }
[ "$RB" = 0 ] && pass "fixed: B waits for the claim in flight and writes" ||
    fail "fixed: B failed (rc=$RB: $BERR) beside a claim of ours in flight"
[ "$FSCK" = 0 ] && pass "fsck clean" || fail "fsck: $(grep -m3 -E '^ERR' <<<"$OUT")"
ct_exit
