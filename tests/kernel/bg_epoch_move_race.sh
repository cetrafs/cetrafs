#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# an allocation landing during a count-epoch move keeps its flush mark
#
# A Zone Group that comes back to this node re-seeds each member Block
# Group's count epoch (cetrafs_bg_seed_count_epochs() ->
# cetrafs_sb_set_bg_epoch()). The move takes the delta, then clears the
# group's flush mark. The heartbeat tick caches the ownership before it
# seeds, so a writer can allocate in the group meanwhile, and the seed
# ran outside alloc_mutex (audit N-82): an allocation between the two
# steps accrued its delta and set the mark, and the move then cleared
# the mark. The delta stayed in memory with nothing marking it, so a
# sync did not write it, and the descriptor on the device went on
# counting those blocks free until some later allocation in the same
# group happened to mark it again.
#
# Reached as bg_delta_vs_reattach.sh reaches the seam: the descriptor's
# epoch is advanced (a peer's recount) and this node forgets owning the
# Zone Group, so the next tick re-attaches and re-seeds. The move of
# Block Group 0 is held open (bg_epoch_move_stall_ms) while a write
# allocates through a descriptor held open -- a close would accrue again
# and hide the lost mark -- then, the move over and the file still
# open, sync must have written the count.
#   setup: the write started while the move was held, and landed in
#          Block Group 0;
#   1. after sync, Block Group 0's count on the device counts the
#      write's blocks;
#   2. fsck finds the count matching the bitmap after unmount.
#
# DISCRIMINATION: the seed's epoch move without alloc_mutex (as before)
# -- the count on the device after sync is the one from before the
# write.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for p in bg_epoch_move_stall_ms test_uncache_zg; do
    [ -w "/sys/module/cetrafs/parameters/$p" ] || { skip "$p is missing"; ct_exit; }
done
BG_POKE="$(ct_helper bg_poke)"
DEV="$(ct_dev 560 epochmove)"
MNT="$(ct_mnt epochmove)"
ct_mkfs_small "$DEV" >/dev/null
ct_param_set scrub 0
ct_param_set auto_defrag 0
set_stale_window "$TEST_STALE_SECS"

bg0_free() { "$BG_POKE" "$DEV" 0 --dump | grep -oP 'free_data_blocks=\K[0-9]+'; }

ct_track mnt "$MNT"
ct_mount "$DEV" "$MNT"
require_cetrafs_mount "$MNT"

# A settled count, nothing accrued: the move has no old delta of its own.
dd if=/dev/zero of="$MNT/f" bs=4096 count=256 conv=fsync status=none
sync
BEFORE="$(bg0_free)"

MARK="$(dmesg_mark)"
"$BG_POKE" "$DEV" 0 --bumpseq >/dev/null
ct_param_set bg_epoch_move_stall_ms 8000
ct_param_set test_uncache_zg 0
wait_for 30 'grep -q "BG 0: epoch move .* pausing" <<<"$(dmesg_since "$MARK")"' ||
    { fail "setup: the re-attach never moved Block Group 0's epoch"; ct_umount "$MNT"; ct_exit; }
SEEN="$(dmesg_since "$MARK")"
if grep -q "BG 0: epoch move resumed" <<<"$SEEN"; then
    fail "setup: the move was over before the write started -- nothing was raced"
    ct_umount "$MNT"
    ct_exit
fi
exec 3>"$MNT/g"
rc=0
dd if=/dev/zero bs=4096 count=64 status=none >&3 || rc=$?
[ "$rc" = 0 ] || { fail "setup: the write failed ($rc)"; exec 3>&-; ct_umount "$MNT"; ct_exit; }
wait_for 30 'grep -q "BG 0: epoch move resumed" <<<"$(dmesg_since "$MARK")"' ||
    { fail "setup: the move never resumed"; exec 3>&-; ct_umount "$MNT"; ct_exit; }
sync
DURING="$(bg0_free)"
exec 3>&-
sync
ct_umount "$MNT"

OUT="$(ct_fsck "$DEV" 2>&1 || true)"
AFTER="$(bg0_free)"
log "Block Group 0 count: $BEFORE before, $DURING after sync with the file open, $AFTER after unmount"
if [ "$AFTER" -gt $((BEFORE - 64)) ]; then
    fail "setup: the write did not land in Block Group 0 ($BEFORE -> $AFTER) -- nothing was raced"
    ct_exit
fi
if [ "$DURING" -le $((BEFORE - 64)) ]; then
    pass "1: sync wrote Block Group 0's count with the write in it ($BEFORE -> $DURING)"
else
    fail "1: after sync Block Group 0 still counts the write's blocks free ($BEFORE -> $DURING)"
fi
FSCKLINE="$(grep -E 'BG0 cached free_data_blocks' <<<"$OUT" || true)"
if [ -z "$FSCKLINE" ]; then
    pass "2: Block Group 0's count matches its bitmap"
else
    fail "2: the count on the device does not match the bitmap: $FSCKLINE"
fi
ct_exit
