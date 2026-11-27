#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a regular file's append that fails after its leaf was journaled does not free the new block
#
# A regular file's extent-tree edit is normally held back for the next
# durability boundary (leafdefer.c). When the hold-back declines -- no
# deferral registry (a mount going down), or leaf_defer_off -- the leaf is
# journaled at once, exactly as a directory's is. If its target write then
# fails, the entry stays LIVE for replay, and get_block freed the block
# anyway for a regular file (it kept it only for a directory,
# dir_grow_fail_keeps_block.sh): the replay put a leaf naming a FREE block
# back on the device, which the allocator hands to the next file (rule 8:
# no free after a publish whose outcome is unknown; audit N-184).
#
# leaf_defer_off makes the hold-back decline; journal_fail_target_write
# refuses the leaf's target write and keeps the entry live; the remount
# replays it; fsck then judges the device.
#
# DISCRIMINATION: file_append_fail_frees=1 (the old free): fsck reports
# the new block referenced by an inode but marked FREE.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for p in leaf_defer_off journal_fail_target_write file_append_fail_frees; do
    [ -w "/sys/module/cetrafs/parameters/$p" ] || { skip "$p is missing"; ct_exit; }
done

LEAF_CHECK="$(ct_helper blk_tail_poke)"
MNT="$(ct_mnt fafk)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set alloc_run_blocks 0
ct_param_set scrub 0
ct_param_set file_append_fail_frees 0

# <tag> <frees 0|1> -> RES: setup-* | free | clean
round() {
    local dev i ino failed out
    dev="$(ct_dev 560 "fafk$1")"
    # A real journal: the leaf goes through it only when there is one.
    ct_mkfs "$dev" -z 1 -b 512 -J 4 -M 4 -N 1024 -f >/dev/null
    ct_mount "$dev" "$MNT"
    # A depth-1 file: eight single blocks with holes between them are
    # eight extents, more than the four the record holds inline.
    for i in $(seq 0 7); do
        dd if=/dev/urandom of="$MNT/f" bs=4096 count=1 seek=$((i * 2)) oflag=direct conv=notrunc status=none
    done
    ino="$(stat -c %i "$MNT/f")"
    sync
    umount "$MNT"
    "$LEAF_CHECK" "$dev" leaf "$ino" check >/dev/null 2>&1 || { RES="setup-depth"; return; }
    ct_mount "$dev" "$MNT"
    MARK="$(dmesg_mark)"
    echo "$2" >/sys/module/cetrafs/parameters/file_append_fail_frees
    ct_param_set leaf_defer_off 1
    ct_param_set journal_fail_target_write 1
    failed=0
    dd if=/dev/urandom of="$MNT/f" bs=4096 count=1 seek=40 oflag=direct conv=notrunc status=none 2>/dev/null ||
        failed=1
    ct_param_set journal_fail_target_write 0
    ct_param_set leaf_defer_off 0
    echo 0 >/sys/module/cetrafs/parameters/file_append_fail_frees
    [ "$failed" = 1 ] && grep -q 'journal_fail_target_write set' <<<"$(dmesg_since "$MARK")" ||
        { RES="setup-nofail"; ct_umount "$MNT"; return; }
    # The entry is still live: a remount replays it.
    umount "$MNT"
    ct_mount "$dev" "$MNT"
    umount "$MNT"
    out="$("$ROOT/userspace/fsck.cetra" "$dev" 2>&1 || true)"
    grep -q '^cetrafs fsck:' <<<"$out" || { RES="setup-fsck"; return; }
    if grep -q 'referenced by an inode but marked FREE' <<<"$out"; then RES=free; else RES=clean; fi
}

round c 1
log "control (the old free): $RES"
[ "$RES" = free ] && pass "control: the replayed leaf names a block the failed append freed" ||
    fail "control: $RES -- the hazard did not reproduce, the check cannot tell"
round f 0
log "fixed: $RES"
[ "$RES" = clean ] && pass "a failed append whose leaf was journaled kept its block: no FREE block named" ||
    fail "fixed: $RES"

ct_exit
