#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a convert that fails after an earlier one in the same call keeps what the earlier one did
#
# A first write into preallocated space converts a run of blocks, and a
# convert may stop short -- a full leaf converts what it can and hands
# the rest back -- so __cetrafs_get_block() continues from where it
# stopped. What the first convert did is already in core: a leaf shrunk
# and held back, and a root grown to name a new leaf, which lives only
# in the caller's copy of the record. A continued convert that then
# failed returned without staging that copy, so the moved extents were
# named by nothing (audit 2026-11-22 N-272): the file's blocks leaked,
# and pending writes in them were lost.
#
# Now each convert's result is staged before the next one starts.
#   setup: a preallocated file whose 4-slot root is full, a block in the
#          middle of a 16-block unit written, so the convert widens to
#          the unit, converts its first block, appends it (the root grows
#          to depth 1, in the caller's copy only) and stops short; the
#          continued convert is made to fail (convert_loop_fail_once) --
#          the knob must fire;
#   1. after the failed write, the volume checks clean.
#
# DISCRIMINATION: convert_loop_drop_progress=1 (the old behaviour) --
# fsck finds what the first convert did named by nothing.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in convert_loop_fail_once convert_loop_drop_progress convert_unit_blocks; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
# The widening zeroes the unit with WRITE ZEROES and no unmap, which a
# loop device serves as FALLOC_FL_ZERO_RANGE on its backing file: tmpfs
# has none, so the images live on a filesystem that does.
export CT_IMG_DIR="${CT_IMG_DIR:-/var/tmp}"
ZR="$(mktemp "$CT_IMG_DIR/cetrafs-zr-XXXXXX")"
truncate -s 1M "$ZR"
if ! fallocate -z -o 0 -l 65536 "$ZR" 2>/dev/null; then
    rm -f "$ZR"
    skip "$CT_IMG_DIR cannot zero a range in place (FALLOC_FL_ZERO_RANGE) -- set CT_IMG_DIR to one that can"
    ct_exit
fi
rm -f "$ZR"
MNT="$(ct_mnt cvloop)"
ct_track mnt "$MNT"
ct_param_set convert_loop_fail_once 0
ct_param_set convert_loop_drop_progress 0
ct_param_set convert_unit_blocks 1
ct_param_set scrub 0
ct_param_set auto_defrag 0

# <tag> <drop 0|1> -> RES
round() {
    local dev mark log fired
    dev="$(ct_dev 560 "cvloop$1")"
    ct_mkfs_small "$dev" >/dev/null
    ct_mount "$dev" "$MNT"
    echo 1 >/sys/module/cetrafs/parameters/convert_unit_blocks
    # 256 preallocated blocks; blocks 0 and 2 written one at a time:
    # [0 w][1 u][2 w][3.. u] fills the root's four slots.
    python3 -I - "$MNT/f" <<'PY'
import os, sys, ctypes
libc = ctypes.CDLL("libc.so.6", use_errno=True)
fd = os.open(sys.argv[1], os.O_RDWR | os.O_CREAT, 0o644)
if libc.fallocate(fd, 0, ctypes.c_long(0), ctypes.c_long(256 * 4096)) != 0:
    print("fallocate failed"); sys.stdout.flush(); os._exit(3)
for b in (0, 2):
    os.pwrite(fd, b"a" * 4096, b * 4096)
    os.fsync(fd)
os.close(fd)
PY
    echo 16 >/sys/module/cetrafs/parameters/convert_unit_blocks
    echo "$2" >/sys/module/cetrafs/parameters/convert_loop_drop_progress
    echo 1 >/sys/module/cetrafs/parameters/convert_loop_fail_once
    mark="$(dmesg_mark)"
    # block 20: its unit is [16, 32), and the convert starts at 16
    python3 -I - "$MNT/f" <<'PY' || true
import os, sys
fd = os.open(sys.argv[1], os.O_RDWR)
os.pwrite(fd, b"b" * 4096, 20 * 4096)
try:
    os.fsync(fd)
except OSError as e:
    print("fsync:", e)
os.close(fd)
PY
    echo 0 >/sys/module/cetrafs/parameters/convert_loop_fail_once
    echo 0 >/sys/module/cetrafs/parameters/convert_loop_drop_progress
    echo 1 >/sys/module/cetrafs/parameters/convert_unit_blocks
    log="$(dmesg_since "$mark")"
    grep -q 'TEST convert_loop_fail_once' <<<"$log" && fired=yes || fired=no
    sync
    ct_umount "$MNT"
    RES="fired=$fired fsck_bad=$(ct_fsck "$dev" 2>&1 | grep -cE '^(ERR|WARN)' || true)"
}

round f 0
F="$RES"
log "fixed: $F"
round c 1
C="$RES"
log "control (progress dropped): $C"
field() { tr ' ' '\n' <<<"$2" | sed -n "s/^$1=//p" | head -1; }
if [ "$(field fired "$F")" != yes ] || [ "$(field fired "$C")" != yes ]; then
    fail "setup: no continued convert ran, so none failed ($F / $C)"
    ct_exit
fi
[ "$(field fsck_bad "$F")" = 0 ] && pass "1: the continued convert failed and the volume checks clean ($F)" ||
    fail "1: $F"
[ "$(field fsck_bad "$C")" -gt 0 ] && pass "control: dropping the earlier converts' record leaves damage ($C)" ||
    fail "control: dropping the progress left the volume clean -- the suite does not reach the case: $C"
ct_exit
