#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a close leaves the free counts to the next heartbeat, and the heartbeat writes them
#
# The last writer's close used to flush the Block Group and Zone Group
# free counts its allocations accrued: a read and two compare-and-writes
# on every close after an allocating write. The counts are caches,
# recounted from the bitmaps whenever a Zone Group changes owner, and
# this node's statfs adds the accrued delta itself; only a peer reads
# the device's copy. So the next heartbeat flushes them instead: a peer's
# statfs lags by one beat at most.
#
# One node, beats of a second:
#   1. with the heartbeat's flush off (hb_free_counts_off=1), allocating
#      writes and their closes leave deltas pending, still pending three
#      beats later -- the close no longer flushes them -- while this
#      node's statfs already shows the space used;
#   2. with the heartbeat's flush back on, they are on the device within
#      three beats;
#   3. 20 closes cost fewer compare-and-swaps than with the old close
#      (close_flushes_free_counts=1, the control) -- at least 5 fewer:
#      allocations come out of a per-file reservation, so not every
#      close of a small file has a count to flush (a mail delivery's
#      did: one read and two swaps).
#
# DISCRIMINATION: with close_flushes_free_counts=1, 1 fails (nothing is
# left pending) and 3 fails (equal swaps); with hb_free_counts_off=1
# throughout, 2 fails.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
P=/sys/module/cetrafs/parameters
for k in hb_free_counts_off close_flushes_free_counts; do
    [ -w "$P/$k" ] || { skip "$k is missing"; ct_exit; }
done
ct_param_set hb_free_counts_off 0
ct_param_set close_flushes_free_counts 0
compress_timing
DEV="$(ct_dev 700 cfcb)"
MNT="$(ct_mnt cfcb)"
ct_track mnt "$MNT"
ct_mkfs "$DEV" -z 1 -b 512 -J 0 -N 1024 -f >/dev/null
ct_mount "$DEV" "$MNT"
PROC="$(ct_procdir "$DEV")"
ctr() { awk -v k="$1:" '$1 == k { print $2 }' "$PROC/info"; }
freeblk() { stat -f -c %f "$MNT"; }

# <prefix> <count>: allocating 64 KiB writes, each file closed at once
writes() {
    local i
    for i in $(seq 1 "$2"); do
        head -c 65536 /dev/urandom >"$MNT/$1$i"
    done
}

sleep 2
ct_param_set hb_free_counts_off 1
F0="$(freeblk)"
writes a 20
P1="$(ctr zg_pending_deltas)"
F1="$(freeblk)"
sleep 3
P2="$(ctr zg_pending_deltas)"
log "beat flush off: pending after the closes $P1, three beats later $P2; free blocks $F0 -> $F1"
[ "$P1" -ge 1 ] && [ "$P2" -ge 1 ] && [ "$F1" -lt "$F0" ] &&
    pass "1: the closes left their free counts pending ($P2 group(s)), and this node's statfs counts them" ||
    fail "1: pending after the closes $P1, three beats later $P2; free blocks $F0 -> $F1"

ct_param_set hb_free_counts_off 0
ok=0
for t in 1 2 3 4 5 6; do
    sleep 0.5
    [ "$(ctr zg_pending_deltas)" = 0 ] && { ok=1; break; }
done
[ "$ok" = 1 ] && pass "2: the heartbeat wrote them to the device within three beats" ||
    fail "2: still $(ctr zg_pending_deltas) group(s) pending with the heartbeat's flush on"

# 3: swaps per close, new against old, the beat's flush off for both
ct_param_set hb_free_counts_off 1
c0="$(ctr cas_ops)"
writes n 20
c1="$(ctr cas_ops)"
ct_param_set close_flushes_free_counts 1
writes o 20
c2="$(ctr cas_ops)"
ct_param_set close_flushes_free_counts 0
ct_param_set hb_free_counts_off 0
NEW=$((c1 - c0))
OLD=$((c2 - c1))
log "20 closes: $NEW swaps now, $OLD with the old close"
[ $((OLD - NEW)) -ge 5 ] && pass "3: 20 closes cost $NEW compare-and-swaps against $OLD with the old close" ||
    fail "3: 20 closes cost $NEW compare-and-swaps against $OLD with the old close"

sleep 3
ct_umount "$MNT"
ct_fsck "$DEV" >/dev/null 2>&1 && pass "fsck is clean" || fail "fsck after the run: $(ct_fsck "$DEV" 2>&1 | grep -m2 -E 'ERR|WARN')"
ct_exit
