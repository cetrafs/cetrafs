#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a mount with no free registry row takes over a row recorded dead and recovers what it left
#
# The registry recycled only rows whose machine left cleanly. A machine
# that died for good kept its row DEAD forever, so on a registry sized to
# the cluster (mkfs -M) its replacement could never mount -- and an
# array copy resignatured for disaster recovery (every row DEAD) admitted
# none of the hosts that would run it.
#
# Setup: a one-row volume, mounted, a file held open for write (a file
# lock claim stamped with row 0) when the image is copied: the copy is
# what a crash of that host leaves. Row 0 of the copy is then made
# another machine's (its node UUID rewritten) and recorded DEAD.
#   1. the copy mounts: this host takes over row 0 (the log says so) --
#      there was no free row and none left cleanly;
#   2. the data is there, and the file the dead machine held open for
#      write opens for write here: the dead incarnation's claim does not
#      hold it (the takeover sweeps such claims as an unclean re-attach
#      does; the claim also names the old incarnation, so this alone does
#      not prove the sweep ran);
#   3. unmounted, the copy fscks clean.
#
# DISCRIMINATION: with the takeover off (takeover_dead_off=1) the same
# copy does not mount and the log says no row was free (4).
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
POKE="$(ct_helper node_poke)"

IMG="$(ct_image 560 tkorig)"
DEV="$(ct_loop "$IMG")"
MNT="$(ct_mnt tkorig)"
MNT2="$(ct_mnt tkcopy)"
ct_mkfs_small "$DEV" -M 1 >/dev/null 2>&1

ct_mount "$DEV" "$MNT"
echo takeover-data >"$MNT/f"
: >"$MNT/held"
exec 3>>"$MNT/held"
sync
copy_img() {
    local img
    img="$(ct_image 560 "$1")"
    cp --sparse=always "$IMG" "$img"
    "$POKE" "$img" 0 --uuid cccccccccccccccccccccccccccccccc >/dev/null
    "$POKE" "$img" 0 --depart 2 >/dev/null
    ct_loop "$img"
}
COPY="$(copy_img tkcopy)"
CTRL="$(copy_img tkctrl)"
exec 3>&-
ct_umount "$MNT"
grep -qE "state=1 .*departure=2 " <<<"$("$POKE" "$COPY" 0) " ||
    { fail "setup: row 0 of the copy is not registered and recorded dead: $("$POKE" "$COPY" 0)"; ct_exit; }

# 4 first: the control, before the copy under test is touched.
ct_param_set takeover_dead_off 1
mark="$(dmesg_mark)"
rc=0
timeout 120 mount -t cetrafs "$CTRL" "$MNT2" 2>/dev/null || rc=$?
log4="$(dmesg_since "$mark")"
ct_is_mounted "$MNT2" && ct_umount "$MNT2"
ct_param_set takeover_dead_off 0
[ "$rc" != 0 ] && [[ "$log4" == *"found none free"* ]] &&
    pass "control: with the takeover off the copy does not mount (no free row)" ||
    fail "control: with the takeover off the mount exited $rc -- assertion 1 cannot fail: $(grep cetrafs <<<"$log4" | tail -2)"

# 1
mark="$(dmesg_mark)"
rc=0
timeout 120 mount -t cetrafs "$COPY" "$MNT2" 2>/dev/null || rc=$?
log1="$(dmesg_since "$mark")"
[ "$rc" = 0 ] && [[ "$log1" == *"took over row 0, recorded dead"* ]] &&
    pass "1: with no free row the mount takes over the row recorded dead" ||
    fail "1: mount exited $rc: $(grep cetrafs <<<"$log1" | tail -3)"
if [ "$rc" = 0 ]; then
    # 2
    got="$(cat "$MNT2/f")"
    wrc=0
    { echo more >>"$MNT2/held"; } 2>/dev/null || wrc=$?
    [ "$got" = takeover-data ] && [ "$wrc" = 0 ] &&
        pass "2: the data is there and the dead machine's write-open file opens for write" ||
        fail "2: data '$got', write-open of the held file exited $wrc"
    ct_umount "$MNT2"
    # 3
    frc=0
    ct_fsck "$COPY" >/dev/null 2>&1 || frc=$?
    [ "$frc" = 0 ] && pass "3: the copy fscks clean after the takeover" || fail "3: fsck exited $frc"
fi
ct_exit
