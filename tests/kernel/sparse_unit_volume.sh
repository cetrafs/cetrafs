#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# the volume stores its sparse unit: mkfs -U, a mount or remount with sparse_unit= while no other node is live
#
# The unit a first write into a hole allocates (64 or 512 KiB) lives in
# the superblock (cetrafs_superblock_t.sparse_unit_blocks, 0 = auto: each
# node chooses from its device). A mount takes sparse_unit= first, else
# the volume's, else the device's; a mount or remount that states one
# applies it here and stores it on the volume when no other node is live
# (cetrafs_sb_unit_settle()). procfs info says the unit in force, where it
# came from, and what the volume holds.
#
# The loop device says it is not rotational throughout: auto is 512 KiB.
#   1. mkfs -U 64: a bare mount takes 16 blocks from the volume, and a
#      first write allocates 16. CONTROL: a default mkfs gives 128, from
#      the device.
#   2. mount -o sparse_unit=64 on a default volume, alone: stored; the
#      next bare mount takes it from the volume.
#   3. remount -o sparse_unit=512 on the live mount: in force at once (a
#      first write allocates 128), stored, shown in /proc/mounts.
#   4. remount -o sparse_unit=auto: the volume reads 0, the device's unit
#      is in force.
#   5. a live peer (a planted row that beats): remount -o sparse_unit=64
#      applies here (16 blocks) and is NOT stored. CONTROL:
#      unit_store_with_peers (TEST ONLY) stores it with the same peer.
#   6. a value no build knows (7): the mount takes auto and says so, fsck
#      warns and does not fail.
#   7. fsck clean after every change.
# ct-timeout: 400
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
P=/sys/module/cetrafs/parameters
for k in convert_unit_blocks unit_store_with_peers prezero_units; do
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
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set prezero_units 0
ct_param_set convert_unit_blocks 0
MNT="$(ct_mnt spuv)"
ct_track mnt "$MNT"
IMG="$(ct_image 1200 spuv)"
DEV="$(ct_loop "$IMG")"
ROT="/sys/block/$(basename "$(readlink -f "$DEV")")/queue/rotational"
[ -w "$ROT" ] || { skip "$ROT is not writable"; ct_exit; }
ROT0="$(cat "$ROT")"
ct_track cmd "echo $ROT0 >$ROT"
echo 0 >"$ROT"
SBP="$(ct_helper sb_poke)"
PROC="$(ct_procdir "$DEV")"
info() { sed -n "s/^$1: //p" "$PROC/info"; }
state() { echo "blocks=$(info sparse_unit_blocks) src=$(info sparse_unit_source) vol=$(info sparse_unit_volume_blocks)"; }
ondisk() { "$SBP" "$DEV" | sed -n 's/^sparse_unit_blocks=//p'; }
mounts_opt() { awk -v m="$MNT" '$2 == m { print $4 }' /proc/mounts | grep -o 'sparse_unit=[0-9]*' || echo none; }
# <file>: one 4 KiB first write at block 133 of a 64 MiB sparse file; the
# length of the extent it lands in
firstwrite() {
    truncate -s 64M "$1"
    dd if=/dev/urandom of="$1" bs=4096 seek=133 count=1 oflag=direct conv=notrunc status=none
    sync
    filefrag -v -b4096 "$1" | awk -F: '$1 ~ /^ *[0-9]+$/ { split($2, l, "[.]+"); if (l[1] + 0 <= 133 && l[2] + 0 >= 133) print l[2] - l[1] + 1 }'
}
mnt() { CT_MOUNT_OPTS="${1:-}" ct_mount "$DEV" "$MNT"; }
fsck_ok() { ct_fsck "$DEV" >/dev/null 2>&1; }
FSCK_OK=1
umnt() { ct_umount "$MNT"; fsck_ok || { FSCK_OK=0; log "fsck failed after: $1"; }; }
get() { sed -n "s/.* $1=\([^ ]*\).*/\1/p" <<<" $2"; }

# 1: mkfs -U 64, and the control
ct_mkfs_small "$DEV" >/dev/null
mnt
C="$(state) ext=$(firstwrite "$MNT/c")"
umnt "control mkfs"
ct_mkfs_small "$DEV" -U 64 >/dev/null
mnt
R="$(state) ext=$(firstwrite "$MNT/a")"
umnt "mkfs -U 64"
log "1: default mkfs: $C; mkfs -U 64: $R"
[ "$C" = "blocks=128 src=nonrotational vol=0 ext=128" ] &&
    pass "1 control: a default volume takes the device's 512 KiB" || fail "1 control: $C"
[ "$R" = "blocks=16 src=volume vol=16 ext=16" ] &&
    pass "1: mkfs -U 64 -- a bare mount takes 64 KiB from the volume, a first write allocates 16 blocks" ||
    fail "1: $R"

# 2: stored by a mount, alone
ct_mkfs_small "$DEV" >/dev/null
mnt sparse_unit=64
A="$(state)"
umnt "mount sparse_unit=64"
D="$(ondisk)"
mnt
B="$(state)"
log "2: mounted with sparse_unit=64: $A; on disk $D; bare mount after: $B"
[ "$A" = "blocks=16 src=option vol=16" ] && [ "$D" = 16 ] && [ "$B" = "blocks=16 src=volume vol=16" ] &&
    pass "2: sparse_unit=64 on a mount alone is stored, and the next bare mount takes it" || fail "2: $A / $D / $B"

# 3: remount to 512 on the live mount
mount -o remount,sparse_unit=512 "$MNT"
R="$(state) ext=$(firstwrite "$MNT/b") disk=$(ondisk) mounts=$(mounts_opt)"
log "3: remount sparse_unit=512: $R"
[ "$R" = "blocks=128 src=option vol=128 ext=128 disk=128 mounts=sparse_unit=512" ] &&
    pass "3: a remount to 512 KiB is in force at once, stored, and in /proc/mounts" || fail "3: $R"

# 4: back to auto
mount -o remount,sparse_unit=auto "$MNT"
R="$(state) disk=$(ondisk) mounts=$(mounts_opt)"
log "4: remount sparse_unit=auto: $R"
[ "$R" = "blocks=128 src=nonrotational vol=0 disk=0 mounts=none" ] &&
    pass "4: a remount to auto clears the volume's unit; the device's is in force" || fail "4: $R"
umnt "remounts"

# 5: a live peer, planted after the mount (a loop device has no CAW, and
# its mount gate refuses to mount beside one)
mnt
poke_dead_peer "$DEV" 1 aa
ct_beat_row "$DEV" 1
sleep 3
grep -q "^node 1: .*stale=no" "$PROC/cluster" || { fail "setup: row 1 does not look live: $(grep '^node 1:' "$PROC/cluster")"; }
M0="$(dmesg_mark)"
mount -o remount,sparse_unit=64 "$MNT"
R="$(state) disk=$(ondisk)"
WARNED="$(dmesg_since "$M0" | grep -c 'applies to this node only' || true)"
ct_param_set unit_store_with_peers 1
mount -o remount,sparse_unit=512 "$MNT"
C="$(state) disk=$(ondisk)"
ct_param_set unit_store_with_peers 0
ct_umount "$MNT"
ct_unbeat
"$(ct_helper node_poke)" "$DEV" 1 0 00 0 >/dev/null # the planted row, FREE again
fsck_ok || { FSCK_OK=0; log "fsck failed after: live peer"; }
log "5: with a live peer: $R (warned $WARNED); control (stored anyway): $C"
[ "$R" = "blocks=16 src=option vol=0 disk=0" ] && [ "$WARNED" -ge 1 ] &&
    pass "5: with another node live, sparse_unit=64 applies here and is not stored" || fail "5: $R warned=$WARNED"
[ "$C" = "blocks=128 src=option vol=128 disk=128" ] &&
    pass "5 control: unit_store_with_peers stores it past the same peer" || fail "5 control: $C"

# 6: a value no build knows
"$SBP" "$DEV" sparse_unit_blocks 7 >/dev/null
FO="$(ct_fsck "$DEV" 2>&1)" && FRC=0 || FRC=$?
M0="$(dmesg_mark)"
mnt
R="$(state)"
SAID="$(dmesg_since "$M0" | grep -c 'which this build does not know' || true)"
ct_umount "$MNT"
log "6: unknown unit 7: $R, said $SAID; fsck rc $FRC"
[ "$R" = "blocks=128 src=nonrotational vol=0" ] && [ "$SAID" -ge 1 ] &&
    pass "6: a unit no build knows is taken as auto, and the mount says so" || fail "6: $R said=$SAID"
[ "$FRC" = 0 ] && grep -q "WARN: the volume's sparse unit reads 7" <<<"$FO" &&
    pass "6: fsck warns about it and does not fail" || fail "6: fsck rc $FRC: $(grep -i 'unit' <<<"$FO" | head -2)"

[ "$FSCK_OK" = 1 ] && pass "7: fsck clean after every change" || fail "7: fsck failed after a change"
ct_exit
