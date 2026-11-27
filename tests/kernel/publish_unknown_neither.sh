#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a publish of unknown outcome is undone only when the record still names the old tree
#
# Truncate, punch and fallocate build a new extent tree and publish it
# with a compare-and-swap. A swap that timed out and could not be
# settled returns an error with its outcome unknown, and the caller then
# asks the record which tree it names. It used to undo -- free the new
# tree -- whenever the record did not name the NEW root. But a later
# publish built on ours (a peer's under nofilelock) leaves a root that is
# neither, and still names our new leaves: undoing frees blocks the
# record references. Only a record that provably names the OLD tree may
# be undone (rule 21; audit 2026-11-22 N-215).
#
# Staged by a swap that lands and reports an error (fd_cas_lost_ack),
# followed by a second publish of the same tree with an unused inline
# slot changed (fd_cas_lost_ack_moved): a third root over the same
# children. For each operation, on a file with a tree leaf:
#   setup: the file has a tree leaf, the operation failed, the third
#          root was published;
#   no block the record names is marked free, and fsck reports no ERR
#   (a leak is the accepted cost of an unknown outcome).
# DISCRIMINATION: publish_undo_on_neither=1 -- a record naming neither
# tree is taken as the old one, as before: blocks the record names are
# freed.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in fd_cas_lost_ack fd_cas_lost_ack_moved publish_undo_on_neither; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
MNT="$(ct_mnt pubneither)"
ct_track mnt "$MNT"
ct_param_set fd_cas_lost_ack 0
ct_param_set fd_cas_lost_ack_moved 0
ct_param_set publish_undo_on_neither 0
IPOKE="$(ct_helper inode_block_poke)"

# <undo_on_neither 0|1> <truncate|punch|falloc> -> "leaf= rc= moved= free= err="
round() {
    local img dev ino leaf=0 rc=0 moved=0 free=0 err=0 o i mark
    img="$(ct_image 560 "pubn$2$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs_small "$dev" >/dev/null
    ct_mount "$dev" "$MNT"
    dd if=/dev/urandom of="$MNT/f" bs=1M count=2 conv=fsync status=none
    for i in $(seq 1 2 63); do fallocate -p -o $((i * 4096)) -l 4096 "$MNT/f"; done
    sync
    ino="$(stat -c %i "$MNT/f")"
    ct_umount "$MNT"
    o="$("$IPOKE" "$dev" extents "$ino" 2>/dev/null || true)"
    [ "$(awk '/depth=/{sub(/.*depth=/,""); print $1+0; exit}' <<<"$o")" -gt 0 ] 2>/dev/null && leaf=1
    ct_mount "$dev" "$MNT"
    echo "$1" >/sys/module/cetrafs/parameters/publish_undo_on_neither
    echo 1 >/sys/module/cetrafs/parameters/fd_cas_lost_ack_moved
    echo 1 >/sys/module/cetrafs/parameters/fd_cas_lost_ack
    mark="$(dmesg_mark)"
    case "$2" in
    truncate) truncate -s $((40 * 4096)) "$MNT/f" 2>/dev/null || rc=$? ;;
    punch) fallocate -p -o $((70 * 4096)) -l $((8 * 4096)) "$MNT/f" 2>/dev/null || rc=$? ;;
    falloc) fallocate -o $((1 * 4096)) -l $((20 * 4096)) "$MNT/f" 2>/dev/null || rc=$? ;;
    esac
    echo 0 >/sys/module/cetrafs/parameters/fd_cas_lost_ack
    echo 0 >/sys/module/cetrafs/parameters/fd_cas_lost_ack_moved
    o="$(dmesg_since "$mark")"
    grep -q "fd_cas_lost_ack_moved: ino=$ino a later publish names a third root (0)" <<<"$o" && moved=1
    umount "$MNT" || umount -l "$MNT"
    echo 0 >/sys/module/cetrafs/parameters/publish_undo_on_neither
    o="$(ct_fsck "$dev" 2>&1 || true)"
    grep -q "in use but marked free" <<<"$o" && free=1
    grep -q "^ERR" <<<"$o" && err=1
    grep -m3 "^ERR" <<<"$o" >&2 || true
    echo "leaf=$leaf rc=$rc moved=$moved free=$free err=$err"
}
get() { sed -n "s/.*\b$1=\([0-9]*\).*/\1/p" <<<"$2"; }

for op in truncate punch falloc; do
    R="$(round 0 "$op")"
    log "$op, record naming neither tree: $R"
    C="$(round 1 "$op")"
    log "$op, control (neither taken as old): $C"
    for v in "$R" "$C"; do
        [ "$(get leaf "$v")" = 1 ] && [ "$(get rc "$v")" != 0 ] && [ "$(get moved "$v")" = 1 ] ||
            { fail "setup $op: no tree leaf, the $op did not fail, or no third root was published ($v)"; ct_exit; }
    done
    pass "setup $op: failed with its swap on the device and a third root over it"
    [ "$(get free "$R")" = 0 ] && [ "$(get err "$R")" = 0 ] &&
        pass "$op: nothing the record names was freed, and fsck reports no error" ||
        fail "$op: the record names blocks marked free, or fsck reports an error ($R)"
    [ "$(get free "$C")" = 1 ] && pass "$op: control: undone on 'not the new root', blocks the record names were freed" ||
        fail "$op: control: nothing was freed anyway -- the suite does not reach the undo ($C)"
done
ct_exit
