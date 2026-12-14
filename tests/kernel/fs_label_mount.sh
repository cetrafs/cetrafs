#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# the volume label against a mounted volume: refused while mounted, kept by a live grow, consistent for the mount
#
# label.cetra writes block 0 and its copy blind, which is safe only with
# no node mounted: a mounted node swaps block 0 (the needs-fsck mark, a
# live grow's publish).
#   1. a labelled volume mounts, and the mount finds block 0 and its copy
#      agreeing (no "copy of block 0" warning);
#   2. label.cetra refuses while it is mounted (exit 3) and the label
#      on the device is unchanged;
#   3. a live grow (growfs.cetra on the mounted volume, published by the
#      kernel's swap of block 0) keeps the label in block 0 and the copy;
#   4. unmounted, label.cetra changes it; the next mount finds the two
#      copies agreeing again, and fsck is clean.
#
# DISCRIMINATION: the copy put back with the old label after a relabel
# (block 0 new, copy old -- what a stop between label.cetra's two writes
# leaves) must make the mount warn (5): the warning assertions 1 and 4
# rely on is real.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
U="$ROOT/userspace"
export CETRAFS_PEER_PROBE_SECS=3
[ -x "$U/label.cetra" ] || { fail "setup: label.cetra is not built"; ct_exit; }

DEV="$(ct_dev 1700 lblmnt)" # -s 600 leaves room for two more 512 MiB Block Groups
MNT="$(ct_mnt lblmnt)"
label_hex() { dd if="$DEV" bs=4096 skip="$1" count=1 iflag=direct status=none | od -v -An -tx1 -j344 -N32 | tr -d ' \n'; }
padded() { # <label> -> its 32 bytes zero-padded, as hex
    local h
    h="$(printf '%s' "$1" | od -v -An -tx1 | tr -d ' \n')"
    while [ ${#h} -lt 64 ]; do h="${h}00"; done
    printf '%s' "$h"
}
both_hold() { [ "$(label_hex 0)" = "$(padded "$1")" ] && [ "$(label_hex 2048)" = "$(padded "$1")" ]; }
copy_warns() { # <dmesg mark> -> 0 when the mount warned about block 0's copy
    local m
    m="$(dmesg_since "$1")"
    [[ "$m" == *"copy of block 0"* ]]
}

ct_mkfs "$DEV" -z 1 -b 512 -J 0 -N 1024 -f -s 600 -L before >/dev/null
mark="$(dmesg_mark)"
ct_mount "$DEV" "$MNT"
echo data >"$MNT/f"
! copy_warns "$mark" && both_hold before && pass "1: a labelled volume mounts with block 0 and its copy agreeing" ||
    fail "1: the mount warned about the copy, or the label is not in both ($(label_hex 0) / $(label_hex 2048))"

rc=0
"$U/label.cetra" "$DEV" during >/dev/null 2>&1 || rc=$?
[ "$rc" = 3 ] && both_hold before && pass "2: label.cetra refuses a mounted volume (exit 3) and writes nothing" ||
    fail "2: label.cetra on the mounted volume exited $rc; label now $(label_hex 0) / $(label_hex 2048)"

rc=0
"$U/growfs.cetra" "$DEV" >/dev/null 2>&1 || rc=$?
size="$(stat -f -c '%b * %S' "$MNT")"
[ "$rc" = 0 ] && [ $((size)) -gt $((600 * 1048576)) ] && both_hold before &&
    pass "3: a live grow kept the label in block 0 and its copy" ||
    fail "3: live grow exit $rc, statfs size $((size)), label $(label_hex 0) / $(label_hex 2048)"

ct_umount "$MNT"
rc=0
"$U/label.cetra" "$DEV" after >/dev/null 2>&1 || rc=$?
mark="$(dmesg_mark)"
ct_mount "$DEV" "$MNT"
got="$(cat "$MNT/f")"
ct_umount "$MNT"
frc=0
ct_fsck "$DEV" >/dev/null 2>&1 || frc=$?
[ "$rc" = 0 ] && both_hold after && ! copy_warns "$mark" && [ "$got" = data ] && [ "$frc" = 0 ] &&
    pass "4: relabelled unmounted, the mount finds the copies agreeing, data intact, fsck clean" ||
    fail "4: label.cetra exit $rc, label $(label_hex 0) / $(label_hex 2048), file '$got', fsck $frc"

# 5 (discrimination)
old="$(ct_tmp lblcopy)"
dd if="$DEV" of="$old" bs=4096 skip=2048 count=1 status=none
"$U/label.cetra" "$DEV" newer >/dev/null 2>&1
dd if="$old" of="$DEV" bs=4096 seek=2048 count=1 conv=notrunc,fsync status=none
mark="$(dmesg_mark)"
ct_mount "$DEV" "$MNT"
ct_umount "$MNT"
copy_warns "$mark" && pass "control: a copy left with the old label makes the mount warn" ||
    fail "control: the mount said nothing about a copy with the old label -- assertions 1 and 4 cannot fail"
ct_exit
