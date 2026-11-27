#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# the suites' short re-attach watch is in force, and ct_real_watch restores the real window
#
# A mount re-attaching a registry row with this machine's identity that
# was not left cleanly watches it for the stale window first -- up to
# 240 s. Most suites leave rows like that behind as a side effect and
# are not about the watch, so the harness loads the module with
# row_watch_secs=5; a suite whose subject IS the watch (or that depends
# on its length) calls ct_real_watch, which sets it back to 0.
#
# Both halves are asserted here, because each fails silently in its own
# way: without the short watch the suites are only slower, and with a
# ct_real_watch that does not work the suites about the watch measure
# 5 s and some still pass.
#   1. harness default: the module says it watches 5 s, and does;
#   2. ct_real_watch: it watches the real window (stale_secs=12 here).
#
# DISCRIMINATION: row_watch_secs dropped from CT_INSMOD_TEST_ARGS -- 1
# fails (12 s); cetrafs_row_watch_secs ignored in cetrafs_node_row_quiet()
# -- 1 fails; ct_real_watch a no-op -- 2 fails (5 s).
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
NPOKE="$(ct_helper node_poke)"
[ -w /sys/module/cetrafs/parameters/row_watch_secs ] || { skip "row_watch_secs is missing"; ct_exit; }

DEV="$(ct_dev 560 rowwatch)"
MNT="$(ct_mnt rowwatch)"
ct_mkfs_small "$DEV" >/dev/null
ct_param_set stale_secs 12
ct_param_set hb_interval_secs 2

# <expected watch seconds> <tag>: leave our row uncleanly, mount, and
# report what the mount said it watched and how long it took.
round() {
    local me mark t0 secs said
    ct_mount "$DEV" "$MNT"
    me="$(sed -n 's/^this_node_id: //p' "$(ct_procdir "$DEV")/info")"
    ct_umount "$MNT"
    "$NPOKE" "$DEV" "$me" --depart 0 >/dev/null # left uncleanly
    "$NPOKE" "$DEV" "$me" --stale 12 >/dev/null
    blockdev --flushbufs "$DEV"
    mark="$(dmesg_mark)"
    t0=$SECONDS
    ct_mount "$DEV" "$MNT"
    secs=$((SECONDS - t0))
    said="$(sed -n 's/.*watching it \([0-9]*\)s to be sure.*/\1/p' <<<"$(dmesg_since "$mark")" | head -1)"
    ct_umount "$MNT"
    if [ -z "$said" ]; then
        fail "$2: setup -- the mount did not watch the row at all (took ${secs}s)"
    elif [ "$said" = "$1" ] && [ "$secs" -ge "$1" ]; then
        pass "$2: watched ${said}s, mount took ${secs}s"
    else
        fail "$2: watched ${said}s, mount took ${secs}s -- expected a ${1}s watch"
    fi
}

[ "$(cat /sys/module/cetrafs/parameters/row_watch_secs)" = 5 ] &&
    pass "the harness loaded the module with row_watch_secs=5" ||
    fail "row_watch_secs=$(cat /sys/module/cetrafs/parameters/row_watch_secs) -- the harness default is not in force"
round 5 "1 (harness default)"
ct_real_watch
round 12 "2 (ct_real_watch)"
ct_exit
