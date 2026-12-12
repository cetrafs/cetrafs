#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# the mount says whether the device's write cache is volatile, and how to declare it safe
#
# On a device that declares a volatile write cache every fsync and
# metadata commit waits for a device cache flush, which on some arrays
# costs hundreds of milliseconds (an iSCSI NAS on spinning disks: ~25
# flushes per delivered mail message, 0.5 messages a second). On one that
# declares it safe the block layer turns every flush into a no-op. Only
# the operator knows whether a write-back cache is battery or flash
# backed, so the mount says which the device declared, and the
# block-layer setting that changes it (/sys/block/<disk>/queue/write_cache).
# procfs info carries the mode as it is now.
#
# A loop device declares a write-back cache; its queue/write_cache can be
# set to "write through".
#   1. write back: the mount logs it with the sysfs path of THIS device,
#      and info says "write back";
#   2. set to write through while mounted: info follows at once; a
#      remount logs "write through" and not the write-back advice.
#
# DISCRIMINATION: each step requires its own mode's line and the absence
# of the other's, so a message that ignored the device fails one of them.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
DEV="$(ct_dev 700 mwcl)"
MNT="$(ct_mnt mwcl)"
ct_track mnt "$MNT"
DISK="$(basename "$(readlink -f "$DEV")")"
WC=/sys/block/$DISK/queue/write_cache
[ -w "$WC" ] || { skip "$WC is not writable"; ct_exit; }
ORIG="$(cat "$WC")"
# Set back at the end; every exit before that leaves it at write back,
# which is what a loop device declares on its own.
restore() { echo "$ORIG" >"$WC" 2>/dev/null || true; }
ct_mkfs "$DEV" -z 1 -b 512 -J 0 -N 1024 -f >/dev/null

echo "write back" >"$WC" 2>/dev/null || true
[ "$(cat "$WC")" = "write back" ] || { fail "setup: $DISK cannot declare a write-back cache (it says '$(cat "$WC")')"; ct_exit; }

infoval() { local f; for f in /proc/fs/cetrafs/*/info; do sed -n 's/^write_cache: //p' "$f"; done | head -1; }

MARK="$(dmesg_mark)"
ct_mount "$DEV" "$MNT"
LOG="$(dmesg_since "$MARK")"
WB="$(grep -c "write cache: write back (volatile).*/sys/block/$DISK/queue/write_cache" <<<"$LOG" || true)"
WT="$(grep -c "write cache: write through" <<<"$LOG" || true)"
[ "$WB" = 1 ] && [ "$WT" = 0 ] && [ "$(infoval)" = "write back" ] &&
    pass "1: write back: the mount names it and /sys/block/$DISK/queue/write_cache; info says so" ||
    fail "1: write back: $WB advice line(s), $WT write-through line(s), info '$(infoval)'"

echo "write through" >"$WC"
[ "$(infoval)" = "write through" ] &&
    pass "2: info follows a change made while mounted" ||
    fail "2: info says '$(infoval)' after the device was set to write through"
ct_umount "$MNT"
MARK="$(dmesg_mark)"
ct_mount "$DEV" "$MNT"
LOG="$(dmesg_since "$MARK")"
WB="$(grep -c "write cache: write back" <<<"$LOG" || true)"
WT="$(grep -c "write cache: write through" <<<"$LOG" || true)"
[ "$WT" = 1 ] && [ "$WB" = 0 ] &&
    pass "2: write through: the remount says flushes cost nothing, and no write-back advice" ||
    fail "2: write through: $WT write-through line(s), $WB write-back line(s)"
ct_umount "$MNT"
restore
ct_exit
