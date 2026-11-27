#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a truncate whose tail zeroing fails after the shrink published still applies the rest of the change
#
# A shrinking truncate publishes the new size, then zeroes the tail of
# the block at the new end. A failure there came back as the error of a
# truncate that was durable, and setattr returned before applying and
# publishing the rest of the same change -- truncate(2)'s mtime and
# ctime (audit 2026-11-22 N-275). The failure is logged now, and the
# call succeeds.
#
#   setup: the tail zeroing is made to fail (truncate_tail_zero_fail),
#          and the kernel says so;
#   1. truncate(2) succeeds, the size is the new one;
#   2. mtime moved, and is still moved after a remount.
#
# DISCRIMINATION: truncate_tail_err_returned=1 (the old answer) -- the
# call fails and mtime stays.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in truncate_tail_zero_fail truncate_tail_err_returned; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
DEV="$(ct_dev 560 trtail)"
MNT="$(ct_mnt trtail)"
ct_track mnt "$MNT"
ct_mkfs_small "$DEV" >/dev/null
ct_param_set truncate_tail_zero_fail 0
ct_param_set truncate_tail_err_returned 0

# <tag> <err_returned 0|1> -> RES
round() {
    local mark m0 rc=ok
    ct_mount "$DEV" "$MNT"
    rm -f "$MNT/f"
    dd if=/dev/urandom of="$MNT/f" bs=4096 count=8 conv=fsync status=none
    touch -d '2001-01-01' "$MNT/f"
    m0="$(stat -c %Y "$MNT/f")"
    echo "$2" >/sys/module/cetrafs/parameters/truncate_tail_err_returned
    echo 1 >/sys/module/cetrafs/parameters/truncate_tail_zero_fail
    mark="$(dmesg_mark)"
    truncate -s 1000 "$MNT/f" 2>/dev/null || rc=failed
    echo 0 >/sys/module/cetrafs/parameters/truncate_tail_zero_fail
    echo 0 >/sys/module/cetrafs/parameters/truncate_tail_err_returned
    grep -q 'truncated to 1000 but its tail was not zeroed' <<<"$(dmesg_since "$mark")" && RES="fired=yes" ||
        RES="fired=no"
    RES="$RES rc=$rc size=$(stat -c %s "$MNT/f") mtime_moved=$([ "$(stat -c %Y "$MNT/f")" != "$m0" ] && echo yes || echo no)"
    ct_umount "$MNT"
    ct_mount "$DEV" "$MNT"
    RES="$RES durable_mtime_moved=$([ "$(stat -c %Y "$MNT/f")" != "$m0" ] && echo yes || echo no)"
    ct_umount "$MNT"
}

round f 0
F="$RES"
log "fixed: $F"
round c 1
C="$RES"
log "control (error returned): $C"
field() { tr ' ' '\n' <<<"$2" | sed -n "s/^$1=//p" | head -1; }
[ "$(field fired "$F")" = yes ] && [ "$(field fired "$C")" = yes ] ||
    { fail "setup: the tail zeroing did not fail ($F / $C)"; ct_exit; }
pass "setup: the tail zeroing failed after the shrink published"
[ "$(field rc "$F")" = ok ] && [ "$(field size "$F")" = 1000 ] && pass "1: truncate succeeded, size 1000 ($F)" ||
    fail "1: $F"
[ "$(field mtime_moved "$F")" = yes ] && [ "$(field durable_mtime_moved "$F")" = yes ] &&
    pass "2: mtime moved, and durably ($F)" || fail "2: $F"
[ "$(field rc "$C")" = failed ] && [ "$(field mtime_moved "$C")" = no ] &&
    pass "control: the old answer failed the call and dropped the times ($C)" ||
    fail "control: $C -- the knob does not reach the old answer"
ct_exit
