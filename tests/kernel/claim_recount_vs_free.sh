#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a free landing while a claim recounts a group keeps its delta
#
# A claim recounts each member Block Group of the Zone Group it takes
# (cetrafs_bg_reconcile_free_count_uncached()) and, in the same flight,
# drops the delta accrued for it: the truth already holds it. That
# holds only if nothing accrues between the bitmap count and the take,
# and the recount of a group this node has not cached yet ran outside
# alloc_mutex, on the argument that nothing touches such a group. On a
# device without CAW a free goes straight to the bitmap whatever the
# cache says (__cetrafs_free_data_extent()), so a file deleted in that
# window cleared its bits after the count and had its delta dropped: the
# group's count stayed below its bitmap by the file's blocks until fsck.
#
# Staged on a loop device (no CAW): two Zone Groups of one Block Group
# each. A file is written in the group the first mount claims; a
# read-only mount hands that group back; the read-write mount after it
# claims the other, empty one. A fallocate larger than that group makes
# the allocator claim the first one again, its recount held
# (reconcile_pause_ms) while the file is deleted.
#   setup: the recount held is the file's group, and the free ran while
#          it was held;
#   1. fsck finds every count matching its bitmap.
#
# DISCRIMINATION: the uncached recount without alloc_mutex (as before)
# -- fsck finds the file's group counting fewer free blocks than its
# bitmap.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
[ -w /sys/module/cetrafs/parameters/reconcile_pause_ms ] || { skip "reconcile_pause_ms is missing"; ct_exit; }
BG_POKE="$(ct_helper bg_poke)"
DEV="$(ct_dev 1400 claimfree)"
MNT="$(ct_mnt claimfree)"
ct_mkfs "$DEV" -z 2 -b 512 -J 0 -N 1024 -f >/dev/null
ct_param_set scrub 0
ct_param_set auto_defrag 0

bg_free() { "$BG_POKE" "$DEV" "$1" --dump | grep -oP 'free_data_blocks=\K[0-9]+'; }

ct_track mnt "$MNT"
ct_mount "$DEV" "$MNT"
require_cetrafs_mount "$MNT"
# The file goes to the second group the mount comes to own: a filler
# runs the first one out and the file follows. Then the filler gives
# back a little of the first: a claim picks the fullest group that still
# has room (cetrafs_zg_claim_one_more_locked()), so every later mount
# takes the filler's group and leaves the file's unclaimed.
dd if=/dev/zero of="$MNT/x" bs=1M count=1 conv=fsync status=none
sync
F0="$(bg_free 0)"
F1="$(bg_free 1)"
if [ "$F0" -lt "$F1" ]; then FIRST=0 A_BG=1; else FIRST=1 A_BG=0; fi
FA0="$(bg_free "$A_BG")"
XSIZE=$(($(bg_free "$FIRST") + 1024))
fallocate -l $((XSIZE * 4096)) "$MNT/x"
dd if=/dev/zero of="$MNT/a" bs=1M count=16 conv=fsync status=none
truncate -s $(((XSIZE - 5120) * 4096)) "$MNT/x"
sync
ct_umount "$MNT"
FA="$(bg_free "$A_BG")"
FF="$(bg_free "$FIRST")"
log "after the first mount: BG $FIRST free $FF, BG $A_BG free $FA -- the file is in BG $A_BG"
[ "$FA" -lt "$FA0" ] || { fail "setup: the file did not land in BG $A_BG"; ct_exit; }
[ "$FF" -gt 0 ] && [ "$FF" -lt "$FA" ] ||
    { fail "setup: BG $FIRST ($FF free) is not the fuller group with room"; ct_exit; }
B_BG=$FIRST

mount -t cetrafs -o ro "$DEV" "$MNT"
ct_umount "$MNT"

ct_mount "$DEV" "$MNT"
require_cetrafs_mount "$MNT"
# The other group's free space, and then some: the allocator must claim
# the file's group to finish.
BFREE="$(bg_free "$B_BG")"
MARK="$(dmesg_mark)"
ct_param_set reconcile_pause_ms 6000
fallocate -l $(((BFREE + 2048) * 4096)) "$MNT/c" &
FPID=$!
wait_for 30 'grep -q "reconcile: BG .* recounted, pausing" <<<"$(dmesg_since "$MARK")"' ||
    { fail "setup: no recount was held"; wait "$FPID" || true; ct_umount "$MNT"; ct_exit; }
HELD="$(dmesg_since "$MARK" | sed -n 's/.*reconcile: BG \([0-9]*\) recounted, pausing.*/\1/p' | head -1)"
if [ "$HELD" != "$A_BG" ]; then
    fail "setup: the recount held was BG $HELD, not the file's BG $A_BG"
    wait "$FPID" || true
    ct_umount "$MNT"
    ct_exit
fi
rm "$MNT/a"
sync -f "$MNT/." &
SPID=$!
# The free must have run inside the pause, not after it.
T0=$SECONDS
wait "$FPID" || { fail "setup: the fallocate failed"; ct_umount "$MNT"; ct_exit; }
wait "$SPID" || true
log "the fallocate finished $((SECONDS - T0)) s after the delete"
sync
ct_umount "$MNT"

OUT="$(ct_fsck "$DEV" 2>&1 || true)"
log "BG $A_BG free after: $(bg_free "$A_BG")"
FSCKLINE="$(grep -E 'cached free_data_blocks' <<<"$OUT" || true)"
if [ -z "$FSCKLINE" ]; then
    pass "1: every Block Group's count matches its bitmap"
else
    fail "1: a count on the device does not match its bitmap: $FSCKLINE"
fi
ct_exit
