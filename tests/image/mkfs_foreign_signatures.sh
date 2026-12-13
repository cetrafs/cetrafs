#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# mkfs leaves no other filesystem's or RAID's signature for blkid to find
#
# cetrafs writes block 0 and its copy at block 2048 and leaves the blocks
# between them empty, and its data regions run to the end of the device.
# Another format's signature in either place outlived mkfs: a cetrafs LUN
# that had held OCFS2 was reported by blkid as "ocfs2", and an MD RAID
# superblock at the end would make it a "linux_raid_member" that mdadm
# and udev may try to assemble. mkfs now zeroes the gap, and the last MiB
# of the device when the volume reaches it.
#
# A device with an OCFS2 superblock magic at 8 KiB (2 blocks in) and an
# MD 0.90 superblock at the end, formatted with mkfs -f:
#   1. wipefs finds no signature on it;
#   2. the volume is clean (fsck);
#   3. a volume formatted smaller than its device (-s) leaves the space
#      past its end as it was: the MD superblock there is still found.
#
# DISCRIMINATION: CETRAFS_TEST_MKFS_KEEP_SIGNATURES=1 (no wipe, as
# before): wipefs still finds both.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
command -v wipefs >/dev/null || { skip "no wipefs"; ct_exit; }
MKFS="$ROOT/userspace/mkfs.cetra"
FSCK="$ROOT/userspace/fsck.cetra"
export CETRAFS_PEER_PROBE_SECS=3

# <dev>: an OCFS2 magic at 8 KiB and an MD 0.90 superblock in the last 64 KiB-aligned slot
plant() {
    local sz off
    sz="$(blockdev --getsize64 "$1")"
    off=$(((sz / 65536 - 1) * 65536))
    printf 'OCFSV2' | dd of="$1" bs=1 seek=8192 conv=notrunc status=none
    printf '\xfc\x4e\x2b\xa9\x00\x00\x00\x00\x5a\x00\x00\x00' | dd of="$1" bs=1 seek="$off" conv=notrunc status=none
    sync
}
# <dev> -> the signature types wipefs lists, sorted, space-separated
sigs() { wipefs "$1" 2>/dev/null | awk 'NR > 1 { print $3 }' | sort -u | tr '\n' ' ' | sed 's/ $//'; }

# setup: the planted signatures are what wipefs reports
img="$(ct_image 560 mfsg-s)"
dev="$(ct_loop "$img")"
plant "$dev"
S="$(sigs "$dev")"
log "planted: [$S]"
case "$S" in *ocfs2*linux_raid_member*|*linux_raid_member*ocfs2*) ;;
    *) fail "setup: wipefs does not see both planted signatures: [$S]"; ct_exit ;;
esac

# control: no wipe
img="$(ct_image 560 mfsg-c)"
dev="$(ct_loop "$img")"
plant "$dev"
CETRAFS_TEST_MKFS_KEEP_SIGNATURES=1 "$MKFS" "$dev" -z 1 -b 512 -J 0 -N 1024 -f >/dev/null 2>&1
C="$(sigs "$dev")"
log "control (no wipe): [$C]"

# fixed
img="$(ct_image 560 mfsg-f)"
dev="$(ct_loop "$img")"
plant "$dev"
"$MKFS" "$dev" -z 1 -b 512 -J 0 -N 1024 -f >/dev/null 2>&1
R="$(sigs "$dev")"
rc=0
"$FSCK" "$dev" >/dev/null 2>&1 || rc=$?
log "fixed: [$R], fsck $rc"
[ -z "$R" ] && pass "1: wipefs finds no signature on the new volume" || fail "1: still found: [$R]"
[ "$rc" = 0 ] && pass "2: the volume is clean" || fail "2: fsck exit $rc"

# -s: the space past the volume's end is not touched
img="$(ct_image 800 mfsg-p)"
dev="$(ct_loop "$img")"
plant "$dev"
"$MKFS" "$dev" -z 1 -b 512 -J 0 -N 1024 -s 560 -f >/dev/null 2>&1
P="$(sigs "$dev")"
log "-s 560 MiB: [$P]"
[ "$P" = linux_raid_member ] && pass "3: -s left the space past the volume as it was, and the gap was cleared" ||
    fail "3: -s 560 MiB: [$P] (expected only the MD superblock past the end)"

case "$C" in *ocfs2*) pass "control: without the wipe, the old signatures survive mkfs: [$C]" ;;
    *) fail "control: [$C] -- the suite does not show the hazard" ;;
esac
ct_exit
