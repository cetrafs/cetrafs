#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# the CAW probe on a multipath map with no volume yet reports its paths' CAW, not class=none
#
# Discovery sends COMPARE AND WRITE down a path of a dm map only once the
# path is proven to map it 1:1, by the volume's superblock read both
# ways. Before mkfs there is no superblock, every path was refused, and
# `caw_probe=` on a blank multipath LUN said class=none max_caw_blocks=0
# on an array that has CAW -- the check an admin runs before mkfs, and
# the one the documentation tells them to run. Probing the path itself
# said class=scsi, but only with the map flushed.
#
# Staged on two LIO loopback paths (a real CAW target) under a dm
# multipath map. The probe runs through the test-only caw_probe_now,
# the same code caw_probe= runs at load.
#   1. a blank map: class=scsi, max_caw_blocks >= 1, both paths named;
#   2. a blank linear map at an offset into one path: not the map's
#      size, so not a path of it -- class=none;
#   3. the probe holds nothing: the map's open count is 0 after it;
#   4. after mkfs on the map: class=scsi through the identity-checked
#      path, and a mount drives CAW.
#
# DISCRIMINATION: caw_probe_blank_off=1 (the probe as before) must say
# class=none on the blank map of 1.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
modprobe dm_multipath 2>/dev/null || true
P=/sys/module/cetrafs/parameters
for p in caw_probe_now caw_probe_blank_off; do
    [ -e "$P/$p" ] || { skip "$p is missing"; ct_exit; }
done
ct_param_set caw_probe_blank_off 0

# probe <dev> -> the probe's lines for <dev>
probe() {
    local mark
    mark="$(dmesg_mark)"
    echo "$1" >$P/caw_probe_now
    dmesg_since "$mark" | grep "caw probe: $1" || true
}
verdict() { grep -E "caw probe: [^ ]+ -> " <<<"$1" | tail -1; }

IMG="$(ct_image 600 cawpb)"
DISKS="$(ct_lio_disks "$IMG" 2)" || { skip "no LIO loopback target here"; ct_exit; }
set -- $DISKS
[ $# -eq 2 ] || { fail "setup: expected two paths, got '$DISKS'"; ct_exit; }
D1="${1#/dev/}" D2="${2#/dev/}"
SECTORS="$(blockdev --getsz "/dev/$D1")"
M1="$(lsblk -dno MAJ:MIN "/dev/$D1" | tr -d ' ')"
M2="$(lsblk -dno MAJ:MIN "/dev/$D2" | tr -d ' ')"
# Blank: nothing at block 0 nor at the superblock's copy (block 2048).
dd if=/dev/zero of="/dev/$D1" bs=1M count=16 oflag=direct status=none

OFF="ctcawpo$$"
dmsetup create "$OFF" --table "0 $((SECTORS - 2048)) linear /dev/$D2 2048" 2>/dev/null ||
    { fail "setup: an offset map over $D2 could not be made"; }
if [ -b "/dev/mapper/$OFF" ]; then
    ct_track dm "$OFF"
    OUT="$(probe "/dev/mapper/$OFF")"
    grep -q "class=none" <<<"$(verdict "$OUT")" && grep -q "not the map's size" <<<"$OUT" &&
        pass "2: a blank map at an offset is not reported as a path ($(verdict "$OUT"))" || fail "2: $OUT"
    dmsetup remove "$OFF"
fi

MP="ctcawpb$$"
dmsetup create "$MP" --table "0 $SECTORS multipath 0 0 1 1 round-robin 0 2 1 $M1 1000 $M2 1000" ||
    { skip "dm-multipath is not available"; ct_exit; }
ct_track dm "$MP"
udevadm settle 2>/dev/null || true
DEV="/dev/mapper/$MP"

# The paths themselves must offer CAW, or 1 proves nothing.
OUT="$(probe "/dev/$D1")"
grep -q "class=scsi .*max_caw_blocks=[1-9]" <<<"$OUT" ||
    { fail "setup: the LIO path does not offer CAW ($(verdict "$OUT"))"; ct_exit; }

echo 1 >$P/caw_probe_blank_off
OUT="$(probe "$DEV")"
echo 0 >$P/caw_probe_blank_off
grep -q "class=none" <<<"$(verdict "$OUT")" ||
    { fail "control: the probe as before did not say class=none on a blank map ($(verdict "$OUT")) -- 1 proves nothing"; ct_exit; }
pass "control: the probe as before says class=none on a blank map"

OUT="$(probe "$DEV")"
V="$(verdict "$OUT")"
grep -qE "class=scsi .*max_caw_blocks=[1-9].*atomic CAW available" <<<"$V" &&
    pass "1: a blank multipath map reports its paths' CAW ($V)" || fail "1: $V"
grep -q "path $D1 -> class=scsi" <<<"$OUT" && grep -q "path $D2 -> class=scsi" <<<"$OUT" &&
    pass "1: and names both paths" || fail "1: the paths are not both named: $OUT"
[ "$(dmsetup info -c --noheadings -o open "$MP" | tr -d ' ')" = 0 ] &&
    pass "3: the probe holds nothing open on the map" || fail "3: the map is still open after the probe"

ct_mkfs "$DEV" -z 1 -b 512 -J 0 -N 1024 -f >/dev/null
OUT="$(probe "$DEV")"
V="$(verdict "$OUT")"
grep -qE "class=scsi .*max_caw_blocks=[1-9] \(atomic CAW available\)$" <<<"$V" &&
    pass "4: with a volume, the identity-checked path answers ($V)" || fail "4: $V"
MNT="$(ct_mnt cawpb)"
ct_mount "$DEV" "$MNT"
require_cetrafs_mount "$MNT"
C="$(grep '^caw:' "$(ct_procdir "$DEV")/properties")"
grep -q 'available=yes' <<<"$C" && pass "4: the mount drives CAW ($C)" || fail "4: the mount has no CAW ($C)"
ct_umount "$MNT"
ct_exit
