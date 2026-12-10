#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# writeback never writes a held-back extent leaf, so no leaf names a block the device reads as free
#
# Rule 8, through background writeback. The allocation bitmap bit for
# the block a new extent names is set with sync=false, only in cache. A
# regular file's extent-tree edits were once left DIRTY in the block
# device's cache too, and its own flusher (30 s expiry, memory pressure,
# a sync of the bdev) could write the leaf first: a crash then left a
# leaf naming a block every node reads as FREE. They are now held back
# instead -- never dirty, written only in the boundary's journal batch,
# whose first step flushes the bits -- and an edit no longer flushes the
# bits itself (file.c cetrafs_tree_bits_before_edit()). This suite is the
# proof that premise rests on.
#
# Each round appends to an open spilled file (no close, no fsync), then
# forces the block device's writeback (an fsync of the device node,
# which writes its dirty buffers). The device as that leaves it -- the backing file -- must still
# hold the leaf's old image, and fsck of a copy of it must be clean.
#
# DISCRIMINATION: held_leaf_dirty=1 (a held-back edit left dirty too):
# writeback writes the leaf.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
# The file spills by interleaving its blocks with filler files'; with
# data aligned to a minimum I/O size (CT_ALIGN) they pack back together
# and the file never spills.
ct_param_set alloc_align_blocks 1
[ -w /sys/module/cetrafs/parameters/held_leaf_dirty ] || { skip "held_leaf_dirty is missing"; ct_exit; }
LEAF_POKE="$(ct_helper leaf_poke)"
NODE_POKE="$(ct_helper node_poke)"

DEV="$(ct_dev 560 leafbm)"
BACK="$(losetup -l -n -O BACK-FILE "$DEV")"
MNT="$(ct_mnt leafbm)"
SNAP="$(ct_tmp leafbm-snap)"
ct_mkfs_small "$DEV" >/dev/null
ct_param_set alloc_run_blocks 0
ct_param_set auto_defrag 0
ct_mount "$DEV" "$MNT"
require_cetrafs_mount "$MNT"
NID="$(sed -n 's/^this_node_id: *//p' "$(ct_procdir "$DEV")/info")"
[ -n "$NID" ] || { fail "setup: no this_node_id in procfs"; ct_exit; }

# The block device's own writeback, and nothing of the filesystem's: an
# fsync of the device node writes its dirty buffers, as the flusher
# does. (sync(1) is no model of it -- it runs sync_fs, a boundary that
# writes held-back blocks properly, bits first.) Then the device as it
# stands: the backing file. Our own row is marked departed in the copy
# only so fsck does not spend 35 s watching it for a heartbeat.
writeback() { python3 -I -c 'import os,sys; fd = os.open(sys.argv[1], os.O_RDONLY); os.fsync(fd); os.close(fd)' "$DEV"; }
snapshot_verdict() { # <label> -> sets bad
    cp --sparse=always "$BACK" "$SNAP"
    "$NODE_POKE" "$SNAP" "$NID" 0 bb 0 >/dev/null
    local sl frc=0 out
    sl="$(ct_loop "$SNAP")"
    out="$(ct_fsck "$sl" 2>&1)" || frc=$?
    losetup -d "$sl"
    rm -f "$SNAP"
    [ "$frc" -le 1 ] || { fail "setup $1: fsck of the snapshot gave no verdict (rc=$frc): $(tail -1 <<<"$out")"; return; }
    if grep -q 'marked FREE' <<<"$out"; then
        bad=$((bad + 1))
        log "$1: $(grep 'marked FREE' <<<"$out" | head -1)"
    fi
}
# The cached leaf differs from the device's: the edit is in core only.
leaf_unwritten() { ! cmp -s <(dd if="$DEV" bs=4096 skip="$LEAF" count=1 status=none) \
    <(dd if="$BACK" bs=4096 skip="$LEAF" count=1 status=none); }

# A spilled (depth-1) file: one extent per block, fillers in between.
for i in $(seq 0 7); do
    dd if=/dev/urandom of="$MNT/f" bs=4096 seek="$i" count=1 conv=notrunc status=none
    printf x >"$MNT/filler$i"
done
sync
INO="$(stat -c %i "$MNT/f")"
LEAF="$("$LEAF_POKE" "$BACK" leaf "$INO" 2>/dev/null || true)"
[ -n "$LEAF" ] && [ "$LEAF" -gt 0 ] 2>/dev/null && pass "setup: the file is spilled, leaf at block $LEAF" ||
    { fail "setup: the file did not spill to an external leaf ('$LEAF')"; ct_exit; }

# The window exists only while the file is OPEN: close and fsync flush
# the bitmaps, then the tree. A VM image is open for its whole life.
exec 7<>"$MNT/f"
bad=0 early=0
for round in 1 2 3; do
    # A filler first, so the append is a new extent; no close, no fsync:
    # the leaf edit and the bitmap bit are both only in core.
    printf y >"$MNT/gap$round"
    python3 -c 'import os,sys; os.pwrite(int(sys.argv[1]), os.urandom(4096), int(sys.argv[2]) * 4096)' 7 $((7 + round))
    leaf_unwritten || { fail "setup round $round: the append did not edit the cached leaf"; continue; }
    writeback
    leaf_unwritten || early=$((early + 1))
    snapshot_verdict "round $round (new extent)"
done
# The VM-image shape: speculative runs on (the default), contiguous
# appends merging into the leaf's last extent. The run's bits are set
# all at once when it is reserved.
python3 -c 'import os,sys; os.fsync(int(sys.argv[1]))' 7 # start this round from a clean device
ct_param_set alloc_run_blocks 256
for blk in 12 13 14 15; do
    python3 -c 'import os,sys; os.pwrite(int(sys.argv[1]), os.urandom(4096), int(sys.argv[2]) * 4096)' 7 "$blk"
done
if leaf_unwritten; then
    writeback
    leaf_unwritten || early=$((early + 1))
    snapshot_verdict "merge round"
else
    fail "setup merge round: the appends did not edit the cached leaf"
fi
[ "$early" = 0 ] && pass "writeback wrote no held-back leaf (4 rounds)" ||
    fail "$early of 4 rounds: writeback wrote the held-back leaf before its boundary"
[ "$bad" = 0 ] && pass "the device writeback leaves names no block it reads as free (4 rounds)" ||
    fail "$bad of 4 rounds: a leaf on the device names a block whose bitmap bit never reached it"

exec 7>&-
ct_umount "$MNT"
rc=0
fo="$(ct_fsck "$DEV" 2>&1)" || rc=$?
[ "$rc" = 0 ] && pass "fsck clean" || fail "fsck rc=$rc: $(grep '^ERR' <<<"$fo" | head -2)"

# The control, on a volume of its own: a held-back edit left dirty, as a
# regression would leave it. Writeback must now write the leaf, or the
# first check above could not fail. (Whether that leaf then names a FREE
# block depends on the flusher's order -- a device fsync writes the
# bitmap with it -- which is why that check, not fsck, is the proof.)
# The boundary afterwards rightly refuses the file -- the device's leaf
# is not the image its batch was built against -- so the volume is not
# checked.
DEV="$(ct_dev 560 leafbmc)"
BACK="$(losetup -l -n -O BACK-FILE "$DEV")"
ct_mkfs_small "$DEV" >/dev/null
ct_mount "$DEV" "$MNT"
for i in $(seq 0 7); do
    dd if=/dev/urandom of="$MNT/f" bs=4096 seek="$i" count=1 conv=notrunc status=none
    printf x >"$MNT/filler$i"
done
sync
LEAF="$("$LEAF_POKE" "$BACK" leaf "$(stat -c %i "$MNT/f")" 2>/dev/null || true)"
[ -n "$LEAF" ] && [ "$LEAF" -gt 0 ] 2>/dev/null || { fail "control setup: the file did not spill ('$LEAF')"; ct_exit; }
ct_param_set held_leaf_dirty 1
exec 7<>"$MNT/f"
printf y >"$MNT/gapc"
python3 -c 'import os,sys; os.pwrite(int(sys.argv[1]), os.urandom(4096), int(sys.argv[2]) * 4096)' 7 9
early=0
leaf_unwritten || { fail "control setup: the append did not edit the cached leaf"; }
writeback
leaf_unwritten || early=1
ct_param_set held_leaf_dirty 0
[ "$early" = 1 ] &&
    pass "control: a held-back leaf left dirty IS written by writeback -- the suite discriminates" ||
    fail "control: with held_leaf_dirty=1 writeback still did not write the leaf -- the check is blind"
exec 7>&- || true
ct_umount "$MNT" 2>/dev/null || umount -l "$MNT" 2>/dev/null || true
ct_exit
