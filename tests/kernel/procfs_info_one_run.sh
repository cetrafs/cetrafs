#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a read of procfs info runs its sweep once, not once per buffer size
#
# info is several KiB -- ~9 KiB on a 64-Zone-Group volume -- and seq_file
# starts with one page, running ->show again with a doubled buffer each
# time it overflows: every ZG record read and counter of a read was done
# two or three times over (on a SAN LUN 289 device reads and 73 ms a
# read; 161 and 44 ms with the buffer sized up front). info is now
# opened with room for the whole file (cetrafs_proc_info_open()).
#
# The measure: device reads of the loop device per read of info, the
# best of three (a read that sweeps the foreign descriptors is excluded
# by the sweep gap being left at its default).
# DISCRIMINATION: proc_info_unsized=1 -- the default buffer, as before:
# the read does the work at least twice.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
[ -w /sys/module/cetrafs/parameters/proc_info_unsized ] || { skip "proc_info_unsized is missing"; ct_exit; }
ct_param_set proc_info_unsized 0
DEV="$(ct_loop "$(ct_image 2048 procone)")"
MNT="$(ct_mnt procone)"
ct_track mnt "$MNT"
ct_mkfs "$DEV" -z 16 -f >/dev/null
ct_mount "$DEV" "$MNT"
require_cetrafs_mount "$MNT"
INFO="$(ct_procdir "$DEV")/info"
LD="$(basename "$DEV")"
reads() { awk -v d="$LD" '$3 == d { print $4 }' /proc/diskstats; }
cat "$INFO" >/dev/null # the first read may sweep the foreign descriptors

# <unsized> -> R: the fewest device reads one read of info cost, of three
per_read() {
    local i a b n
    ct_param_set proc_info_unsized "$1"
    R=""
    for i in 1 2 3; do
        a="$(reads)"
        cat "$INFO" >/dev/null
        b="$(reads)"
        n=$((b - a))
        [ -z "$R" ] || [ "$n" -lt "$R" ] && R="$n"
    done
    ct_param_set proc_info_unsized 0
}
SIZE="$(wc -c <"$INFO")"
[ "$SIZE" -gt 4096 ] && pass "setup: info is $SIZE bytes, more than seq_file's first page" ||
    fail "setup: info is $SIZE bytes -- one page holds it, the suite measures nothing"
per_read 0
FIX="$R"
per_read 1
CTL="$R"
[ "$FIX" -gt 0 ] && pass "setup: a read of info reads the device ($FIX)" ||
    fail "setup: a read of info read nothing from the device -- the measure is blind"
[ "$CTL" -ge $((2 * FIX)) ] &&
    pass "a read of info does its device reads once: $FIX, where the default buffer's re-runs cost $CTL (control)" ||
    fail "a read of info costs $FIX device reads and the default buffer $CTL -- not one run against two or more"
ct_umount "$MNT"
ct_exit
