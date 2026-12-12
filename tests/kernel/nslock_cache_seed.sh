#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a namespace lock is taken and released against the cached record, and a stale one still works
#
# Every namespace operation takes its locks with one swap of each locked
# record and releases them with another. Each swap was preceded by a
# forced-fresh device read of the record. On release that read fed
# nothing but the swap; on take, when the cached copy shows the lock
# free, it decides nothing the swap does not check again. Both now
# compare against this node's clean cached copy first: a peer's write
# since only makes the CAW miscompare, and the next attempt reads the
# device as before. A take whose cached copy shows another holder still
# reads fresh before judging that holder. On a NAS LUN a device round
# trip is ~0.25 ms; a mail delivery made nine such reads.
#
# On a real CAW target (the LIO loopback fabric), one node:
#   setup: each create took at least four cache seeds -- the directory's
#          lock taken, both releases, the open's publish -- none with the
#          seed off;
#   1. 200 creates read the device at least 600 times less than with
#      the cache seed off (cas_cache_seed_off=1, the control);
#   2. a peer's swap between the seed and the CAW
#      (cas_cache_seed_stale_once: the next create's first seeded swap,
#      the directory's lock take) makes that CAW miscompare; the create
#      still succeeds, no "no longer ours" is reported, and the next
#      create in that directory takes the lock at once;
#   3. every name is there after a remount, and fsck is clean.
#
# NOT OBSERVABLE HERE: a cached image whose verdict is "not ours" is
# re-asked of the device, and the release resets that verdict per
# attempt; one node cannot make its own cache say a peer holds a lock it
# holds itself.
#
# DISCRIMINATION: with cas_cache_seed_off=1 in both rounds, the setup
# fails (no seeds) and 1 fails (equal reads); without the take's fast
# path a create takes three seeds and the setup fails; 2 fails if the
# stale knob reaches no cache-seeded swap.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in cas_cache_seed_off cas_cache_seed_stale_once; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
IMG="$(ct_image 560 nsrcs)"
MNT="$(ct_mnt nsrcs)"
WHY="$(ct_tmp nsrcs-why)"
DISK="$(ct_lio_disks "$IMG" 1 2>"$WHY")" || { skip "$(cat "$WHY")"; ct_exit; }
ct_track mnt "$MNT"
ct_param_set cas_cache_seed_off 0
ct_param_set cas_cache_seed_stale_once 0
ct_mkfs_small "$DISK" >/dev/null
ct_mount "$DISK" "$MNT"
require_cetrafs_mount "$MNT"
PROC="$(ct_procdir "$DISK")"
grep -q 'available=yes' "$PROC/properties" || { fail "setup: the LIO disk is not driven with CAW"; ct_exit; }
STAT="/sys/class/block/$(basename "$(readlink -f "$DISK")")/stat"
[ -r "$STAT" ] || { fail "setup: no block stat for $DISK"; ct_exit; }

ctr() { sed -n "s/^$1: //p" "$PROC/info"; }
reads() { awk '{print $1}' "$STAT"; }

# <dir> <count>: empty files created one by one, as a mail delivery does
creates() {
    python3 -I - "$1" "$2" <<'PY'
import os, sys
d, n = sys.argv[1], int(sys.argv[2])
os.makedirs(d, exist_ok=True)
for i in range(n):
    os.close(os.open(os.path.join(d, "f%d" % i), os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600))
print("done", flush=True)
PY
}

# <seed_off 0|1> <dir> -> "reads= seeds="
round() {
    local r0 s0 r1 s1
    echo "$1" >/sys/module/cetrafs/parameters/cas_cache_seed_off
    mkdir -p "$MNT/$2"
    sync
    r0="$(reads)"
    s0="$(ctr cas_cache_seeds)"
    creates "$MNT/$2" 200 >/dev/null
    r1="$(reads)"
    s1="$(ctr cas_cache_seeds)"
    echo 0 >/sys/module/cetrafs/parameters/cas_cache_seed_off
    echo "reads=$((r1 - r0)) seeds=$((s1 - s0))"
}
field() { sed -n "s/.*\b$1=\([0-9]*\).*/\1/p" <<<"$2"; }

# Interleaved, twice each, so a background beat lands on both sides.
A1="$(round 0 a1)"
C1="$(round 1 c1)"
A2="$(round 0 a2)"
C2="$(round 1 c2)"
log "seeded: $A1 / $A2; control (seed off): $C1 / $C2"
[ "$(field seeds "$A1")" -ge 800 ] && [ "$(field seeds "$A2")" -ge 800 ] ||
    { fail "setup: 200 creates took too few cache seeds, four each expected ($A1 / $A2)"; ct_exit; }
[ "$(field seeds "$C1")" = 0 ] && [ "$(field seeds "$C2")" = 0 ] ||
    { fail "setup: the control took cache seeds anyway ($C1 / $C2)"; ct_exit; }
pass "setup: every create's lock take and releases took cache seeds, none with the seed off"
SA=$(($(field reads "$A1") + $(field reads "$A2")))
SC=$(($(field reads "$C1") + $(field reads "$C2")))
# Both rounds summed: at least three reads saved per create.
[ $((SC - SA)) -ge 1200 ] && pass "1: the seeded rounds read the device $SA times against $SC" ||
    fail "1: the cache seed saved too few device reads ($SA against $SC)"

mkdir -p "$MNT/st"
m0="$(ctr cas_miscompares)"
echo 1 >/sys/module/cetrafs/parameters/cas_cache_seed_stale_once
MARK="$(dmesg_mark)"
OUT="$(creates "$MNT/st" 1 2>&1)" || true
left="$(cat /sys/module/cetrafs/parameters/cas_cache_seed_stale_once)"
echo 0 >/sys/module/cetrafs/parameters/cas_cache_seed_stale_once
m1="$(ctr cas_miscompares)"
D="$(dmesg_since "$MARK")"
log "stale: miscompares +$((m1 - m0)), knob left $left, out: $OUT"
case "$left" in N | 0) ;; *) fail "setup: no cache-seeded swap took the stale knob"; ct_exit ;; esac
grep -q "TEST cas_fresh_timeout_once -- a peer's swap" <<<"$D" ||
    { fail "setup: the fake peer swap did not run: $(grep 'CAS' <<<"$D" | head -2)"; ct_exit; }
NOTOURS="$(grep -c 'no longer ours\|found CLEARED' <<<"$D" || true)"
t0="$(date +%s%N)"
OUT2="$(python3 -I -c 'import os,sys; os.close(os.open(sys.argv[1], os.O_WRONLY|os.O_CREAT|os.O_EXCL, 0o600)); print("done")' "$MNT/st/next" 2>&1)" || true
ms=$((($(date +%s%N) - t0) / 1000000))
[ "$OUT" = done ] && [ $((m1 - m0)) -ge 1 ] && [ "$NOTOURS" = 0 ] && [ "$OUT2" = done ] && [ "$ms" -lt 2000 ] &&
    pass "2: a stale cache seed miscompared, the create succeeded, the lock was released (next create ${ms} ms)" ||
    fail "2: stale seed: miscompares +$((m1 - m0)), create '$OUT', 'not ours' lines $NOTOURS, next create '$OUT2' in ${ms} ms"

ct_umount "$MNT"
ct_mount "$DISK" "$MNT"
n=0
for d in a1 a2 c1 c2; do n=$((n + $(find "$MNT/$d" -type f | wc -l))); done
[ -e "$MNT/st/f0" ] && [ -e "$MNT/st/next" ] && n=$((n + 2))
ct_umount "$MNT"
ct_fsck "$DISK" >/dev/null 2>&1 && fsck=1 || fsck=0
[ "$n" = 802 ] && [ "$fsck" = 1 ] && pass "3: all 802 names are there after a remount and fsck is clean" ||
    fail "3: $n of 802 names after a remount, fsck=$fsck"
ct_exit
