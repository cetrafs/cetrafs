#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a compare-and-swap that only loses races keeps trying for a time, not a count, and still ends
#
# A swap that miscompared -- somebody else's swap landed first -- reads
# the record again and retries. It gave up after 16 rounds and returned
# -EBUSY, and a lock claim or a count publish failed with it: one swap in
# 1,600 under eight threads racing on one record, on a real FC array. A
# lost race is another swap's progress, not a fault, so the budget for
# lost races is now time (CETRAFS_CAS_CONTEND_MS, 1 s) with the same
# backoff between rounds. The inode bitmap keeps the count: its allocator
# moves to another region instead (ibmap_spread.sh).
#
# On a real CAW target (the LIO loopback fabric), one node. cas_stress
# with one thread and one increment runs at mount; the test-only
# cas_lose_rounds makes that increment's next N attempts lose their race
# without being issued:
#   setup: the rounds are all consumed by the increment;
#   1. an increment that loses 40 races (well past 16) succeeds, and the
#      counter reads it;
#   2. one that never wins still ENDS: an error after about the 1 s
#      bound, not a hang;
#   3. control: with cas_retry_count_only=1 (give up after the count, as
#      before), the 40-race increment errors -- the setup reaches the
#      limit the fix moved.
#
# DISCRIMINATION: on the code before the fix, 1 fails exactly as the
# control shows on the fixed code.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in cas_lose_rounds cas_retry_count_only cas_stress cas_stress_iters; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
IMG="$(ct_image 560 casbudget)"
MNT="$(ct_mnt casbudget)"
WHY="$(ct_tmp casbudget-why)"
DISK="$(ct_lio_disks "$IMG" 1 2>"$WHY")" || { skip "$(cat "$WHY")"; ct_exit; }
ct_track mnt "$MNT"
ct_param_set cas_lose_rounds 0
ct_param_set cas_retry_count_only 0
ct_param_set cas_stress 0
ct_param_set cas_stress_iters 1
ct_mkfs_small "$DISK" >/dev/null
P=/sys/module/cetrafs/parameters

# <rounds> -> "ok=<n> err=<n> counter=<n> left=<rounds unconsumed> ms=<mount time>"
stress_mount() {
    local mark t0 t1 line
    echo "$1" >"$P/cas_lose_rounds"
    echo 1 >"$P/cas_stress"
    mark="$(dmesg_mark)"
    t0="$(date +%s%N)"
    ct_mount "$DISK" "$MNT"
    t1="$(date +%s%N)"
    echo 0 >"$P/cas_stress"
    line="$(dmesg_since "$mark" | grep -o 'CAS stress: [0-9]* threads, .*' | head -1)"
    printf 'ok=%s err=%s counter=%s left=%s ms=%s\n' \
        "$(sed -n 's/.* \([0-9]*\) successful.*/\1/p' <<<"$line")" \
        "$(sed -n 's/.* \([0-9]*\) errors.*/\1/p' <<<"$line")" \
        "$(sed -n 's/.*counter reads \([0-9]*\).*/\1/p' <<<"$line")" \
        "$(cat "$P/cas_lose_rounds")" "$(((t1 - t0) / 1000000))"
    echo 0 >"$P/cas_lose_rounds"
    grep -q 'available=yes' "$(ct_procdir "$DISK")/properties" || echo "nocaw"
    ct_umount "$MNT"
}
field() { sed -n "s/.*$1=\([^ ]*\).*/\1/p" <<<"$2"; }

# --- 1. 40 lost races, well past the old count of 16 ---
R="$(stress_mount 40)"
log "40 lost races: $R"
case "$R" in *nocaw*) fail "setup: the LIO disk is not driven with CAW"; ct_exit ;; esac
[ -n "$(field ok "$R")" ] && [ "$(field left "$R")" = 0 ] ||
    { fail "setup: the stress did not run, or did not take all 40 rounds ($R)"; ct_exit; }
pass "setup: the stress's increment lost all 40 races"
[ "$(field ok "$R")" = 1 ] && [ "$(field err "$R")" = 0 ] && [ "$(field counter "$R")" = 1 ] &&
    pass "1: an increment that lost 40 races succeeded, and the counter reads it" ||
    fail "1: after 40 lost races: $R"

# --- 2. a swap that never wins still ends, after about the bound ---
R="$(stress_mount 1000000)"
log "never winning: $R"
ms="$(field ms "$R")"
[ "$(field ok "$R")" = 0 ] && [ "$(field err "$R")" = 1 ] && [ "$ms" -ge 900 ] && [ "$ms" -lt 10000 ] &&
    pass "2: an increment that never wins gives up (an error, mount in ${ms} ms against a 1 s bound)" ||
    fail "2: never winning: $R"

# --- 3. control: the count-only budget ---
ct_param_set cas_retry_count_only 1
R="$(stress_mount 40)"
log "control, count only: $R"
echo 0 >"$P/cas_retry_count_only"
[ "$(field ok "$R")" = 0 ] && [ "$(field err "$R")" = 1 ] &&
    pass "control: given up after its count, the same 40-race increment errors" ||
    fail "control: the count-only increment did not error ($R) -- the setup does not reach the old limit"

ct_fsck "$DISK" >/dev/null 2>&1 && pass "fsck clean" || fail "fsck: $(ct_fsck "$DISK" 2>&1 | grep -i err | head -2)"

ct_exit
