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
#   2. after label.cetra changes the label and an event is sent, the new
#      label's link resolves to it and the old one is gone;
#   3. a label with a space is linked under udev's escaped name
#      (\x20), as udev's own blkid links one.
#
# DISCRIMINATION: the setup's no-rule pass is the control -- the same
# device and event, with the rule not installed, must give no link.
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
ct_track cmd "rm -f '$RULE'; udevadm control --reload; udevadm trigger --action=change --settle '$DEV'; true"
grep -q "$U/cetrafs_id" "$RULE" || { fail "setup: the rule copy does not point at the built helper"; ct_exit; }
udevadm control --reload
event

typ="$(udevadm info --query=property --name="$DEV" | sed -n 's/^ID_FS_TYPE=//p')"
link_to "/dev/disk/by-uuid/$uuid" && link_to "/dev/disk/by-label/$tag-a" && [ "$typ" = cetrafs ] &&
    pass "1: by-uuid/$uuid and by-label/$tag-a resolve to the volume; udev's type is cetrafs" ||
    fail "1: by-uuid $(readlink -f "/dev/disk/by-uuid/$uuid" 2>/dev/null || echo none), by-label $(readlink -f "/dev/disk/by-label/$tag-a" 2>/dev/null || echo none), ID_FS_TYPE '$typ'"

"$U/label.cetra" "$DEV" "$tag-b" >/dev/null 2>&1
event
link_to "/dev/disk/by-label/$tag-b" && [ ! -e "/dev/disk/by-label/$tag-a" ] && link_to "/dev/disk/by-uuid/$uuid" &&
    pass "2: after a relabel the new label's link resolves to it and the old one is gone" ||
    fail "2: by-label/$tag-b $(readlink -f "/dev/disk/by-label/$tag-b" 2>/dev/null || echo none); old link $([ -e "/dev/disk/by-label/$tag-a" ] && echo still there || echo gone)"

"$U/label.cetra" "$DEV" "$tag c" >/dev/null 2>&1
event
link_to "/dev/disk/by-label/$tag\\x20c" &&
    pass "3: a label with a space is linked as by-label/$tag\\x20c, udev's escaped form" ||
    fail "3: no by-label/$tag\\x20c link (by-label has: $(ls /dev/disk/by-label 2>/dev/null | grep "$tag" | tr '\n' ' '))"
ct_exit
