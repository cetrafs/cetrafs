#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a directory recount counts subdirectories by their records' mode, not the entry's type byte
#
# A peer breaking a dead holder's namespace lock on a directory recounts
# its size and nlink (cetrafs_ns_reconcile()). The subdirectories were
# tallied by each entry's file_type byte, which nothing verifies, while
# removals already go by the child's record (N-50): a damaged byte made
# the recount call a subdirectory a file and publish an nlink one short
# (audit N-270). Staged: t holds s1 and s2, its nlink poked to 2 (behind),
# s1's entry poked to say "regular file", t's namespace lock handed to a
# dead peer; a create in t breaks it and recounts.
#   setup: the recount ran (it is logged);
#   1. t's nlink is 4 (2 + two subdirectories), and the byte is reported.
#
# DISCRIMINATION: nlink_trust_dirent_type=1 counts by the byte -> 3.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
P=/sys/module/cetrafs/parameters
[ -w "$P/nlink_trust_dirent_type" ] || { skip "nlink_trust_dirent_type is missing"; ct_exit; }
IPOKE="$(ct_helper inode_block_poke)"
DPOKE="$(ct_helper dirent_field_poke)"
LOCK_POKE="$(ct_helper inode_lock_poke)"
DIRENT=266 # sizeof(cetrafs_dirent_t)
ct_param_set nlink_trust_dirent_type 0
ct_param_set auto_defrag 0
ct_param_set hb_interval_secs 1
ct_param_set stale_secs "$TEST_STALE_SECS"
MNT="$(ct_mnt drbm)"
ct_track mnt "$MNT"

# round <tag> <trust> -> RES
round() {
    local img dev t blk s name mark found=0
    img="$(ct_image 560 "drbm$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs_small "$dev" >/dev/null
    ct_mount "$dev" "$MNT"
    require_cetrafs_mount "$MNT"
    mkdir -p "$MNT/t/s1" "$MNT/t/s2"
    t="$(stat -c %i "$MNT/t")"
    ct_umount "$MNT"
    blk="$("$IPOKE" "$img" extents "$t" | sed -n 's/^ext 0 .*phys=\([0-9]*\).*/\1/p' | head -1)"
    for s in $(seq 0 14); do
        name="$(dd if="$img" bs=1 skip=$((blk * 4096 + s * DIRENT + 11)) count=2 status=none)"
        if [ "$name" = s1 ]; then
            "$DPOKE" "$img" "$blk" "$s" file_type 1 >/dev/null && found=1
            break
        fi
    done
    [ "$found" = 1 ] || { fail "$1 setup: s1's entry could not be found to poke"; ct_exit; }
    "$IPOKE" "$img" nlink "$t" 2 >/dev/null
    "$LOCK_POKE" "$img" "$t" --ns 1 >/dev/null
    poke_dead_peer "$img" 1 bb
    blockdev --flushbufs "$dev"
    echo "$2" >$P/nlink_trust_dirent_type
    mark="$(dmesg_mark)"
    ct_mount "$dev" "$MNT"
    wait_out_stale_window
    touch "$MNT/t/x"
    echo 0 >$P/nlink_trust_dirent_type
    RES="nlink=$(stat -c %h "$MNT/t")"
    RES="$RES recounted=$(dmesg_since "$mark" | grep -c "dir ino=$t: recounted" || true)"
    RES="$RES logged=$(dmesg_since "$mark" | grep -c 'going by the record' || true)"
    ct_umount "$MNT"
    log "$1: $RES"
}
get() { grep -o "$1=[^ ]*" <<<"$2" | cut -d= -f2; }

round ctl 1
[ "$(get recounted "$RES")" -ge 1 ] || { fail "control setup: no recount ran ($RES)"; ct_exit; }
[ "$(get nlink "$RES")" = 3 ] &&
    pass "control: by the byte the recount published nlink 3 for two subdirectories ($RES)" ||
    fail "control: the hazard did not reproduce -- the check cannot tell: $RES"
round fixed 0
[ "$(get recounted "$RES")" -ge 1 ] || { fail "setup: no recount ran ($RES)"; ct_exit; }
[ "$(get nlink "$RES")" = 4 ] && [ "$(get logged "$RES")" -ge 1 ] &&
    pass "1: the recount went by the records -- nlink 4, the byte reported ($RES)" ||
    fail "1: $RES"
ct_exit
