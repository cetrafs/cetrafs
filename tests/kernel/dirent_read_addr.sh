#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# the dirent reader refuses a block outside the data area by itself
#
# Every other block kind is address-checked where it is read
# (cetrafs_blk_tail_bread()); the dirent reader was a separate copy that
# relied on its callers' extent checks and, after a corrupt verdict, left
# the failed block cached (audit N-250). It now checks the address and
# drops a block that did not verify.
#
# Staged as hostile_dir_extent_addr.sh (a valid dirent block copied into
# an unused inode-table slot, the directory's extent pointed at it), with
# dir_addr_unchecked=1 so the walk's own check is not what refuses it:
#   1. nothing is listed through the inode-table address, no create
#      rewrites it, and the reader names the address.
#
# DISCRIMINATION: dirent_read_addr_unchecked=1 (the reader as before)
# lists the planted name.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
P=/sys/module/cetrafs/parameters
for k in dir_addr_unchecked dirent_read_addr_unchecked; do
    [ -w "$P/$k" ] || { skip "$k is missing"; ct_exit; }
done
EXTENT="$(ct_helper pending_poke)"
PHYS_POKE="$(ct_helper extent_phys_poke)"
BG_POKE="$(ct_helper bg_poke)"
ct_param_set dir_addr_unchecked 0
ct_param_set dirent_read_addr_unchecked 0
MNT="$(ct_mnt dra)"
ct_track mnt "$MNT"

# round <tag> <reader unchecked 0|1> -> LIST, SAME (yes|no), LOG
round() {
    local img dev dino dblk its target before mark
    img="$(ct_image 560 "dra$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs_small "$dev" >/dev/null
    ct_mount "$dev" "$MNT"
    require_cetrafs_mount "$MNT"
    mkdir "$MNT/d"
    : >"$MNT/d/planted"
    sync
    dino="$(stat -c %i "$MNT/d")"
    ct_umount "$MNT"
    dblk="$("$EXTENT" "$img" extent "$dino" | cut -d' ' -f1)"
    its="$("$BG_POKE" "$img" 0 --dump | grep -oP 'inode_table_start=\K[0-9]+')"
    target=$((its + 1000))
    [ -n "$dblk" ] && [ "$dblk" -gt 0 ] && [ -n "$its" ] || { fail "$1 setup: block=$dblk inode_table_start=$its"; ct_exit; }
    dd if="$img" of="$img" bs=4096 skip="$dblk" seek="$target" count=1 conv=notrunc status=none
    "$PHYS_POKE" "$img" "$dino" "$target" >/dev/null || { fail "$1 setup: could not redirect the extent"; ct_exit; }
    before="$(dd if="$img" bs=4096 skip="$target" count=1 status=none | sha256sum | cut -d' ' -f1)"
    echo 1 >$P/dir_addr_unchecked
    echo "$2" >$P/dirent_read_addr_unchecked
    ct_mount "$dev" "$MNT"
    mark="$(dmesg_mark)"
    LIST="$(ls "$MNT/d" 2>/dev/null || true)"
    touch "$MNT/d/new" 2>/dev/null || true
    sync
    echo 0 >$P/dir_addr_unchecked
    echo 0 >$P/dirent_read_addr_unchecked
    LOG="$(dmesg_since "$mark")"
    ct_umount "$MNT"
    SAME=no
    [ "$(dd if="$img" bs=4096 skip="$target" count=1 status=none | sha256sum | cut -d' ' -f1)" = "$before" ] && SAME=yes
    TARGET=$target
}

round ctl 1
grep -qx planted <<<"$LIST" &&
    pass "control: with only the old reader in the way, the directory was read through the inode table" ||
    fail "control: the hazard did not reproduce -- the check cannot tell (listed: $LIST)"
round fixed 0
! grep -qx planted <<<"$LIST" && [ "$SAME" = yes ] &&
    grep -q "dirent block $TARGET is not a data address" <<<"$LOG" &&
    pass "1: the reader refused the inode-table block by its address; nothing listed, nothing rewritten" ||
    fail "1: listed '$LIST', block unchanged=$SAME, log: $(grep cetrafs <<<"$LOG" | tail -2)"
ct_exit
