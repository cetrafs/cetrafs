#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a dm node whose /sys cannot be read is refused, never taken for "no CAW"
#
# The dm path walk finds the SCSI path under a multipath map by reading
# /sys/block/<dm>/slaves. Any failure there read as "nothing stacked
# under it", so the volume mounted on the no-CAW fallback -- one node
# only, beside peers that may be using real COMPARE AND WRITE. Linux 7.3
# made every such lookup fail (the walk started at init_task's root,
# which is no longer the real root; dmpath.c cetrafs_init_root()), and
# every multipath LUN mounted that way in silence.
#
# Rig: one LIO LUN under a 1:1 dm-linear map.
#  - control: the map mounts and CAW goes through the LUN.
#  - dmpath_sysfs_hidden=1 (every /sys lookup of the walk fails ENOENT,
#    as on 7.3): the mount is refused, and says why; it does not mount
#    with class=none.
#  - restored: the map mounts with CAW again.
#
# DISCRIMINATION: without the refusal (caw.c's prc check, or dmpath.c's
# depth-0 visibility check) case 2 mounts on the no-CAW fallback.
# The root fix itself is covered on 7.3 by every dmpath_*/caw_* suite
# that maps a LIO disk: all of them found no CAW path before it.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
modprobe dm_linear 2>/dev/null || true
[ -w /sys/module/cetrafs/parameters/dmpath_sysfs_hidden ] || { skip "dmpath_sysfs_hidden is missing"; ct_exit; }

IMG="$(ct_image 600 dmsu)"
DA="$(ct_lio_disks "$IMG" 1)" || { skip "no LIO loopback target here"; ct_exit; }
SECTORS="$(blockdev --getsz "$DA")"
MNT="$(ct_mnt dmsu)"
ct_track mnt "$MNT"

M="ctdmsu$$"
printf '0 %s linear %s 0\n' "$SECTORS" "$DA" | dmsetup create "$M" ||
    { skip "device-mapper linear is not available"; ct_exit; }
ct_track dm "$M"
udevadm settle 2>/dev/null || true
DEV="/dev/mapper/$M"
ct_mkfs "$DEV" -z 1 -b 512 -J 0 -M 4 -N 1024 -f >/dev/null

# ------------------------------------------------------------------ control
MARK="$(dmesg_mark)"
ct_mount "$DEV" "$MNT"
ct_umount "$MNT"
LOG="$(dmesg_since "$MARK")"
grep -q 'sending COMPARE AND WRITE via' <<<"$LOG" ||
    { fail "setup: the 1:1 map found no CAW path even with /sys readable"; ct_exit; }
pass "control: the 1:1 map mounts and CAW goes through the LUN"

# --------------------------------------------------------- /sys unreachable
ct_param_set dmpath_sysfs_hidden 1
MARK="$(dmesg_mark)"
rc=0
mount -t cetrafs "$DEV" "$MNT" 2>/dev/null || rc=$?
LOG="$(dmesg_since "$MARK")"
if [ "$rc" -eq 0 ]; then
    ct_umount "$MNT"
    fail "2: the mount succeeded with the walk unable to read /sys"
else
    pass "2: the mount is refused (rc=$rc)"
fi
grep -q 'cannot be read' <<<"$LOG" &&
    pass "2: and says /sys could not be read" ||
    fail "2: the refusal does not say why"
if grep -q 'class=none' <<<"$LOG"; then
    fail "2: the walk's failure was taken for a device with no CAW"
else
    pass "2: it was not taken for a device with no CAW"
fi
ct_param_set dmpath_sysfs_hidden 0

# ----------------------------------------------------------------- restored
MARK="$(dmesg_mark)"
ct_mount "$DEV" "$MNT"
ct_umount "$MNT"
LOG="$(dmesg_since "$MARK")"
grep -q 'sending COMPARE AND WRITE via' <<<"$LOG" &&
    pass "3: with /sys readable again the map mounts with CAW" ||
    fail "3: the map found no CAW path after /sys came back"

# --------------------------------------- a transient failure is not absence
# Only a slaves directory that is NOT THERE means "nothing under it"; a
# failure to open it (-ENOMEM, dmpath_slaves_fail_dm) learned nothing,
# at the map itself or one level down (audit 2026-11-22 N-284). It now
# says it cannot tell, and the mount is refused. Without the fix both
# cases mounted class=none: at the map the visibility probe answered
# "nothing stacked"; one level down the lower map was not descended into
# and its failure was dropped, so the LUN under it was never seen.
# (A failure that lasts one open is retried by the resolution and finds
# the path either way, so these hold it for the whole mount.)
# <minor of the map whose slaves fail> <dev> -> "<mount rc> <class=none 0|1> <cannot be read 0|1>"
unreadable() {
    local rc=0 mk lg none=0 said=0
    ct_param_set dmpath_slaves_fail_dm "$(($1 + 1))"
    mk="$(dmesg_mark)"
    mount -t cetrafs "$2" "$MNT" 2>/dev/null || rc=$?
    [ "$rc" -eq 0 ] && ct_umount "$MNT"
    ct_param_set dmpath_slaves_fail_dm 0
    lg="$(dmesg_since "$mk")"
    case "$lg" in *"class=none"*) none=1 ;; esac
    case "$lg" in *"cannot be read"*) said=1 ;; esac
    echo "$rc $none $said"
}
if [ -w /sys/module/cetrafs/parameters/dmpath_slaves_fail_dm ]; then
    MIN="$(dmsetup info -c --noheadings -o minor "$M" | tr -d ' ')"
    read -r RC NONE SAID <<<"$(unreadable "$MIN" "$DEV")"
    [ "$RC" != 0 ] && [ "$NONE" = 0 ] && [ "$SAID" = 1 ] &&
        pass "4: the map's slaves unreadable (-ENOMEM): refused, and says why" ||
        fail "4: a failure at the map was taken for nothing stacked (rc $RC, class=none $NONE, said $SAID)"
    M2="ctdmsu2$$"
    printf '0 %s linear %s 0\n' "$SECTORS" "$DEV" | dmsetup create "$M2" ||
        { fail "setup: a second dm level could not be stacked"; ct_exit; }
    ct_track dm "$M2"
    udevadm settle 2>/dev/null || true
    DEV2="/dev/mapper/$M2"
    MARK="$(dmesg_mark)"
    rc=0
    mount -t cetrafs "$DEV2" "$MNT" 2>/dev/null || rc=$?
    [ "$rc" -eq 0 ] && ct_umount "$MNT"
    LOG="$(dmesg_since "$MARK")"
    case "$LOG" in *"sending COMPARE AND WRITE via"*) ;; *) fail "setup: the two-level stack found no CAW path (rc $rc)"; ct_exit ;; esac
    pass "setup: two dm levels over the LUN mount with CAW"
    read -r RC NONE SAID <<<"$(unreadable "$MIN" "$DEV2")"
    [ "$RC" != 0 ] && [ "$NONE" = 0 ] && [ "$SAID" = 1 ] &&
        pass "5: the lower map's slaves unreadable: refused, and says why" ||
        fail "5: a failure one level down was dropped (rc $RC, class=none $NONE, said $SAID)"
    dmsetup remove "$M2" 2>/dev/null || true
else
    skip "dmpath_slaves_fail_dm is missing"
fi

ct_fsck "$DEV" >/dev/null && pass "fsck clean" || fail "fsck not clean"
ct_exit
