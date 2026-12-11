#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# routine Block Group hand-backs stay out of dmesg by default, and log_events=1 brings them back
#
# A busy volume claims and hands back Block Groups every few seconds,
# and each one used to be a pr_info line: ~180 lines in half an hour on
# a user's node. These routine space-management events now go through
# cetrafs_event() (kmod.h): pr_debug by default, info with the module
# parameter log_events=1. The harness turns on the module's dynamic
# debug, so the suites that wait for these lines see them either way;
# this suite turns it off for the hand-back line to see the default.
#
# One node, two 512 MiB Block Groups, the first padded full so data
# lands in the second; 96 MiB written and removed, so the second goes
# empty and is handed back:
#   setup: the hand-back happened (bg_map: Block Group 1 owned by
#          nobody), not merely its line missing;
#   1. log_events=0: no "handed back from ZG" line;
#   2. log_events=1, the same again: the line is there.
#
# DISCRIMINATION: 2 is the control for 1 -- the same staging with the
# parameter on must print the line, so 1's silence is the parameter's.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
[ -w /sys/module/cetrafs/parameters/log_events ] || { skip "log_events is missing"; ct_exit; }
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set log_events 1
compress_timing
DDC=/sys/kernel/debug/dynamic_debug/control
[ -w "$DDC" ] || { skip "no dynamic debug control here"; ct_exit; }

FREE_MARK=65535
BGPOKE="$(ct_helper bg_poke)"
MAP="$(ct_helper bg_map)"
MNT="$(ct_mnt lev)"
ct_track mnt "$MNT"

owner1() { "$MAP" "$IMG" | awk '/^bg 1 /{ split($3, a, "="); print a[2] }'; }

# <tag> <log_events 0|1> -> "lines=<n> owner=<owner of BG 1 after the delete>"
round() {
    local mark i lines owner bg0
    IMG="$(ct_big_image 1200 "lev$1")"
    DEV="$(ct_loop "$IMG")"
    ct_mkfs "$DEV" -z 1 -b 512 -J 0 -N 1024 -f >/dev/null
    bg0="$("$BGPOKE" "$IMG" 0 --dump | sed -n 's/.*free_data_blocks=\([0-9]*\).*/\1/p')"
    ct_mount "$DEV" "$MNT"
    fallocate -l $(((bg0 - 256) * 4096)) "$MNT/pad"
    mkdir "$MNT/bulk"
    for i in 1 2 3; do dd if=/dev/urandom of="$MNT/bulk/f$i" bs=1M count=32 conv=fsync status=none; done
    sync
    echo "$2" >/sys/module/cetrafs/parameters/log_events
    echo 'module cetrafs format "handed back from ZG" -p' >"$DDC"
    mark="$(dmesg_mark)"
    rm -rf "$MNT/bulk"
    sync
    owner=""
    for i in $(seq 1 60); do
        owner="$(owner1)"
        [ "$owner" = "$FREE_MARK" ] && break
        sleep 0.5
    done
    sleep 1
    lines="$(dmesg_since "$mark" | grep -c "handed back from ZG" || true)"
    echo 1 >/sys/module/cetrafs/parameters/log_events
    echo 'module cetrafs format "handed back from ZG" +p' >"$DDC"
    ct_umount "$MNT"
    echo "lines=$lines owner=$owner"
}
get() { sed -n "s/.*\b$1=\([0-9]*\).*/\1/p" <<<"$2"; }

Q="$(round q 0)"
log "log_events=0: $Q"
[ "$(get owner "$Q")" = "$FREE_MARK" ] || { fail "setup: Block Group 1 was not handed back ($Q)"; ct_exit; }
pass "setup: the emptied Block Group was handed back"
[ "$(get lines "$Q")" = 0 ] && pass "1: with log_events off the hand-back left no line in dmesg" || fail "1: $Q"

L="$(round l 1)"
log "log_events=1: $L"
[ "$(get owner "$L")" = "$FREE_MARK" ] && [ "$(get lines "$L")" -ge 1 ] &&
    pass "2: with log_events on the same hand-back is logged" ||
    fail "2: the line did not appear with the parameter on -- 1 proves nothing ($L)"
ct_exit
