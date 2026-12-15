#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# udev links a cetrafs volume as /dev/disk/by-uuid and by-label through 61-cetrafs.rules
#
# libblkid knows no cetrafs, so without the rule udev names nothing. The
# shipped rule is installed for the run in /run/udev/rules.d (pointing at
# the built cetrafs_id), a change event is sent for one loop device, and:
#   setup: without the rule, no by-uuid or by-label link names it (so the
#          links below come from the rule and nothing else);
#   1. with it, /dev/disk/by-uuid/<uuid> and /dev/disk/by-label/<label>
#      resolve to the device, and udev's database says ID_FS_TYPE=cetrafs;
#   2. label.cetra relinks the device itself: with no event sent by the
#      test, the new label's link resolves to it and the old one is gone;
#   3. a label with a space is linked under udev's escaped name
#      (\x20), as udev's own blkid links one;
#   4. the package's postinst, run as `configure`, relinks a volume
#      whose label changed with no event, and exits 0.
#
# udev's inotify watch (60-block.rules sets it on loop and sd devices,
# not on device-mapper ones, which is what a multipath LUN is) would
# send its own event when label.cetra closes the device, and hide
# whether the tool sent one; a rule of this test's turns it off for the
# test device, as a multipath device has it.
#
# DISCRIMINATION: the setup's no-rule pass is the control for the rule
# -- the same device and event, with the rule not installed, must give
# no link. CETRAFS_TEST_NO_UDEV_TRIGGER=1 is the control for 2 and 4: a
# relabel without the tool's event must leave the old link in place.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
U="$ROOT/userspace"
export CETRAFS_PEER_PROBE_SECS=3
if ! command -v udevadm >/dev/null 2>&1 || ! udevadm control --ping >/dev/null 2>&1; then
    skip "no running udev to link anything"
    ct_exit
fi
for t in mkfs.cetra label.cetra cetrafs_id 61-cetrafs.rules; do
    [ -e "$U/$t" ] || { fail "setup: $U/$t is missing (not built?)"; ct_exit; }
done

RULE=/run/udev/rules.d/61-cetrafs-ctest-$$.rules
NOWATCH=/run/udev/rules.d/99-cetrafs-ctest-nowatch-$$.rules
DEV="$(ct_dev 600 udevlinks)"
tag="ct$$"

event() { udevadm trigger --action=change --settle "$DEV" >/dev/null 2>&1 || udevadm settle; }
link_to() { # <link> -> 0 when it exists and resolves to $DEV
    [ -L "$1" ] && [ "$(readlink -f "$1")" = "$(readlink -f "$DEV")" ]
}

ct_mkfs "$DEV" -z 1 -b 512 -J 0 -N 1024 -f -L "$tag-a" >/dev/null 2>&1
uuid="$("$U/cetrafs_id" "$DEV" | sed -n 's/^ID_FS_UUID=//p')"
if [ -z "$uuid" ]; then
    fail "setup: cetrafs_id does not name the new volume"
    ct_exit
fi

event
if link_to "/dev/disk/by-uuid/$uuid" || link_to "/dev/disk/by-label/$tag-a"; then
    fail "setup: a link to the volume exists without the rule -- something else names cetrafs; nothing here is measured"
    ct_exit
fi
pass "control: without the rule, udev names nothing"

mkdir -p /run/udev/rules.d
sed "s|IMPORT{program}=\"cetrafs_id |IMPORT{program}=\"$U/cetrafs_id |" "$U/61-cetrafs.rules" >"$RULE"
printf 'KERNEL=="%s", OPTIONS+="nowatch"\n' "$(basename "$(readlink -f "$DEV")")" >"$NOWATCH"
ct_track cmd "rm -f '$RULE' '$NOWATCH'; udevadm control --reload; udevadm trigger --action=change --settle '$DEV'; true"
grep -q "$U/cetrafs_id" "$RULE" || { fail "setup: the rule copy does not point at the built helper"; ct_exit; }
udevadm control --reload
event

typ="$(udevadm info --query=property --name="$DEV" | sed -n 's/^ID_FS_TYPE=//p')"
link_to "/dev/disk/by-uuid/$uuid" && link_to "/dev/disk/by-label/$tag-a" && [ "$typ" = cetrafs ] &&
    pass "1: by-uuid/$uuid and by-label/$tag-a resolve to the volume; udev's type is cetrafs" ||
    fail "1: by-uuid $(readlink -f "/dev/disk/by-uuid/$uuid" 2>/dev/null || echo none), by-label $(readlink -f "/dev/disk/by-label/$tag-a" 2>/dev/null || echo none), ID_FS_TYPE '$typ'"

CETRAFS_TEST_NO_UDEV_TRIGGER=1 "$U/label.cetra" "$DEV" "$tag-b" >/dev/null 2>&1
udevadm settle
if link_to "/dev/disk/by-label/$tag-b" || ! link_to "/dev/disk/by-label/$tag-a"; then
    fail "setup: a relabel without the tool's event relinked anyway -- something else sends one; 2 and 4 measure nothing"
    ct_exit
fi
pass "control: a relabel without the tool's event leaves the old link"

"$U/label.cetra" "$DEV" "$tag-c" >/dev/null 2>&1
link_to "/dev/disk/by-label/$tag-c" && [ ! -e "/dev/disk/by-label/$tag-a" ] && link_to "/dev/disk/by-uuid/$uuid" &&
    pass "2: label.cetra relinks by itself: the new label resolves to it and the old one is gone" ||
    fail "2: by-label/$tag-c $(readlink -f "/dev/disk/by-label/$tag-c" 2>/dev/null || echo none); old link $([ -e "/dev/disk/by-label/$tag-a" ] && echo still there || echo gone)"

"$U/label.cetra" "$DEV" "$tag d" >/dev/null 2>&1
link_to "/dev/disk/by-label/$tag\\x20d" &&
    pass "3: a label with a space is linked as by-label/$tag\\x20d, udev's escaped form" ||
    fail "3: no by-label/$tag\\x20d link (by-label has: $(ls /dev/disk/by-label 2>/dev/null | grep "$tag" | tr '\n' ' '))"

CETRAFS_TEST_NO_UDEV_TRIGGER=1 "$U/label.cetra" "$DEV" "$tag-e" >/dev/null 2>&1
udevadm settle
link_to "/dev/disk/by-label/$tag-e" && { fail "4 setup: relinked before the postinst ran"; ct_exit; }
rc=0
CETRAFS_TEST_CETRAFS_ID="$U/cetrafs_id" sh "$ROOT/debian/cetrafs-tools.postinst" configure >/dev/null 2>&1 || rc=$?
[ "$rc" = 0 ] && link_to "/dev/disk/by-label/$tag-e" &&
    pass "4: the postinst relinked the volume and exited 0" ||
    fail "4: postinst exit $rc, by-label/$tag-e $(readlink -f "/dev/disk/by-label/$tag-e" 2>/dev/null || echo none)"
ct_exit
