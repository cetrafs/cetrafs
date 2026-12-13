#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# sparse_unit=64|512|auto: the unit a first write takes is the mount's, from the device by default
#
# A first write into a hole allocates a unit and zeroes it in place; one
# into preallocated space marks the unit around it written and zeroes the
# rest. 512 KiB is right where zeroing costs the same at any size (a FC
# array) and wrong where it grows with the size (spinning disks: 118 IOPS
# against 529 for a fill into preallocated images). The mount now takes
# the unit from sparse_unit=, or from the device (cetrafs_unit_auto()):
# 64 KiB on one that says it is rotational, 512 KiB otherwise.
#
# The harness pins convert_unit_blocks (the TEST ONLY override) for every
# other suite; here it is 0, so the mount's unit is the one in force.
# A mount alone that states sparse_unit= also stores it on the volume
# (tests/kernel/sparse_unit_volume.sh); 3 and 4 clear it first, so auto
# is what they see.
#   1. sparse_unit=64: info says 16 blocks from the option, /proc/mounts
#      says sparse_unit=64, and a first write into a hole allocates 16
#      blocks;
#   2. sparse_unit=512: 128 blocks, and a first write allocates 128;
#   3. auto on a device that says it is rotational: 16 blocks, and the
#      source says so; a first write takes 16;
#   4. auto on one that says it is not: 128 blocks;
#   5. a 64 KiB write into preallocated space with a 64 KiB unit widens
#      nothing (no zeroing beside it); with a 512 KiB unit it widens once;
#   6. every mount's fsck is clean.
#
# DISCRIMINATION: 3 and 4 are each other's control -- the same mount,
# opposite answers, driven by the one input the decision reads (the loop
# device's own rotational flag, set before each mount).
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
P=/sys/module/cetrafs/parameters
for k in convert_unit_blocks sparse_unit_off prezero_units; do
    [ -w "$P/$k" ] || { skip "$k is missing"; ct_exit; }
done
export CT_IMG_DIR="${CT_IMG_DIR:-/var/tmp}"
ZR="$(mktemp "$CT_IMG_DIR/cetrafs-zr-XXXXXX")"
truncate -s 1M "$ZR"
if ! fallocate -z -o 0 -l 65536 "$ZR" 2>/dev/null; then
    rm -f "$ZR"
    skip "$CT_IMG_DIR cannot zero a range in place (FALLOC_FL_ZERO_RANGE) -- set CT_IMG_DIR to one that can"
    ct_exit
fi
rm -f "$ZR"
MNT="$(ct_mnt spua)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set prezero_units 0
ct_param_set sparse_unit_off 0
ct_param_set convert_unit_blocks 0
IMG="$(ct_image 1200 spua)"
DEV="$(ct_loop "$IMG")"
ct_mkfs_small "$DEV" >/dev/null
PROC="$(ct_procdir "$DEV")"
ROT="/sys/block/$(basename "$(readlink -f "$DEV")")/queue/rotational"
[ -w "$ROT" ] || { skip "$ROT is not writable"; ct_exit; }
ROT0="$(cat "$ROT")"
setrot() { echo "$1" >"$ROT"; }
info() { sed -n "s/^$1: //p" "$PROC/info"; }
# <file>: blocks of the extent holding block 133 (a first write there)
ext_len() { filefrag -v -b4096 "$1" | awk -F: '$1 ~ /^ *[0-9]+$/ { split($2, l, "[.]+"); if (l[1] + 0 <= 133 && l[2] + 0 >= 133) print l[2] - l[1] + 1 }'; }
firstwrite() { # <file>: one O_DIRECT 4 KiB first write at block 133 of a 64 MiB sparse file
    truncate -s 64M "$1"
    dd if=/dev/urandom of="$1" bs=4096 seek=133 count=1 oflag=direct conv=notrunc status=none
    sync
}
fsck_ok() { ct_fsck "$DEV" >/dev/null 2>&1; }
ct_mount_opts() { # <dev> <mnt> <opts, may be empty>: ct_mount with these added to CT_MOUNT_OPTS
    local o="${CT_MOUNT_OPTS:-}"
    [ -n "$3" ] && o="${o:+$o,}$3"
    CT_MOUNT_OPTS="$o" ct_mount "$1" "$2"
}

# <opts> <tag> -> R: unit, source, times, the first write's extent, mounts line
mnt_round() {
    ct_mount_opts "$DEV" "$MNT" "$1"
    firstwrite "$MNT/f$2"
    R="blocks=$(info sparse_unit_blocks) src=$(info sparse_unit_source) ext=$(ext_len "$MNT/f$2")"
    R="$R mounts=$(awk -v m="$MNT" '$2 == m { print $4 }' /proc/mounts | grep -o 'sparse_unit=[0-9]*' || echo none)"
    rm -f "$MNT/f$2"
    ct_umount "$MNT"
    fsck_ok && R="$R fsck=0" || R="$R fsck=1"
}
get() { sed -n "s/.*$1=\([^ ]*\).*/\1/p" <<<"$2"; }

mnt_round sparse_unit=64 a
log "sparse_unit=64: $R"
[ "$(get blocks "$R")" = 16 ] && [ "$(get src "$R")" = option ] && [ "$(get mounts "$R")" = sparse_unit=64 ] &&
    [ "$(get ext "$R")" = 16 ] && [ "$(get fsck "$R")" = 0 ] &&
    pass "1: sparse_unit=64 -- 16 blocks, from the option, in /proc/mounts, a first write takes 16" ||
    fail "1: $R"

mnt_round sparse_unit=512 b
log "sparse_unit=512: $R"
[ "$(get blocks "$R")" = 128 ] && [ "$(get src "$R")" = option ] && [ "$(get mounts "$R")" = sparse_unit=512 ] &&
    [ "$(get ext "$R")" = 128 ] && [ "$(get fsck "$R")" = 0 ] &&
    pass "2: sparse_unit=512 -- 128 blocks, a first write takes 128" ||
    fail "2: $R"

SBP="$(ct_helper sb_poke)"
"$SBP" "$DEV" sparse_unit_blocks 0 >/dev/null # 1 and 2 stored theirs
setrot 1
mnt_round "" c
log "auto, rotational: $R"
[ "$(get blocks "$R")" = 16 ] && [ "$(get src "$R")" = rotational ] && [ "$(get mounts "$R")" = none ] &&
    [ "$(get ext "$R")" = 16 ] && [ "$(get fsck "$R")" = 0 ] &&
    pass "3: auto on a rotational device -- 64 KiB, and a first write takes 16 blocks" ||
    fail "3: $R"

setrot 0
mnt_round "" d
setrot "$ROT0"
log "auto, non-rotational: $R"
[ "$(get blocks "$R")" = 128 ] && [ "$(get src "$R")" = nonrotational ] && [ "$(get ext "$R")" = 128 ] &&
    [ "$(get fsck "$R")" = 0 ] &&
    pass "4: auto on a non-rotational device -- 512 KiB" ||
    fail "4: $R"

# 5: preallocated space, a 64 KiB write at block 128
w0=0
for u in 64 512; do
    ct_mount_opts "$DEV" "$MNT" "sparse_unit=$u"
    fallocate -l 64M "$MNT/p$u"
    sync
    w0="$(info convert_units_widened)"
    dd if=/dev/urandom of="$MNT/p$u" bs=64k seek=2 count=1 oflag=direct conv=notrunc status=none
    sync
    eval "W$u=$(($(info convert_units_widened) - w0))"
    rm -f "$MNT/p$u"
    ct_umount "$MNT"
done
[ "$W64" = 0 ] && [ "$W512" = 1 ] &&
    pass "5: a 64 KiB write into preallocated space widens nothing with 64 KiB units, once with 512 KiB" ||
    fail "5: widened $W64 with 64 KiB units, $W512 with 512 KiB"

fsck_ok && pass "6: fsck clean after every mount" || fail "6: fsck after the rounds"
ct_exit
