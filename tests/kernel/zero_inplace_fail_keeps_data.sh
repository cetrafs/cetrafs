#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a ZERO_RANGE zeroed in place that fails partway leaves each block as written or zeroed, never older
#
# fallocate(ZERO_RANGE) on a device with WRITE ZEROES zeroes the written
# blocks in place. It dropped the range's cached folios first, dirty
# ones included, and then zeroed extent by extent; a zeroing that failed
# partway left the rest of the range reading its OLDER on-disk contents:
# neither what the caller last wrote nor zeros (audit 2026-11-22 N-75).
# Now the range is written back before the folios go, as a punch does.
#
#   setup: a file of several extents holding "O" on the device, "N"
#          written over it and still dirty, the zeroing made to fail
#          after its first extent (zero_inplace_fail_after_one), and the
#          device must zero in place;
#   1. every block of the range reads "N" or zeros, none "O".
#
# DISCRIMINATION: zero_inplace_drop_first=1 (the old order) -- blocks
# past the first extent read "O".
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in zero_inplace_fail_after_one zero_inplace_drop_first alloc_run_blocks; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
DEV="$(ct_dev 560 zinplace)"
MNT="$(ct_mnt zinplace)"
ct_track mnt "$MNT"
WZ="$(cat "/sys/block/$(basename "$DEV")/queue/write_zeroes_max_bytes" 2>/dev/null || echo 0)"
[ "$WZ" -gt 0 ] || { skip "this loop device cannot zero in place"; ct_exit; }
ct_mkfs_small "$DEV" >/dev/null
ct_param_set alloc_run_blocks 1
ct_param_set zero_inplace_fail_after_one 0
ct_param_set zero_inplace_drop_first 0
ct_param_set scrub 0
ct_param_set auto_defrag 0

# <tag> <drop_first 0|1> -> RES
round() {
    local mark out
    ct_mount "$DEV" "$MNT"
    rm -f "$MNT/f" "$MNT/spacer"
    # 32 blocks of "O", interleaved with a spacer so each is its own extent
    python3 -I - "$MNT/f" <<'PY'
import os, sys
fd = os.open(sys.argv[1], os.O_RDWR | os.O_CREAT, 0o644)
sp = os.open(os.path.dirname(sys.argv[1]) + "/spacer", os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o644)
for i in range(32):
    os.pwrite(fd, b"O" * 4096, i * 4096)
    os.fsync(fd)
    os.write(sp, b"s" * 4096)
    os.fsync(sp)
os.close(fd); os.close(sp)
PY
    echo "$2" >/sys/module/cetrafs/parameters/zero_inplace_drop_first
    echo 1 >/sys/module/cetrafs/parameters/zero_inplace_fail_after_one
    mark="$(dmesg_mark)"
    out="$(python3 -I - "$MNT/f" <<'PY'
import ctypes, os, sys
libc = ctypes.CDLL("libc.so.6", use_errno=True)
fd = os.open(sys.argv[1], os.O_RDWR)
os.pwrite(fd, b"N" * (32 * 4096), 0)   # dirty, not written back
r = libc.fallocate(fd, 0x10 | 0x01, ctypes.c_long(0), ctypes.c_long(32 * 4096))
print("rc=%d errno=%d" % (r, ctypes.get_errno()))
os.close(fd)
PY
)"
    echo 0 >/sys/module/cetrafs/parameters/zero_inplace_fail_after_one
    echo 0 >/sys/module/cetrafs/parameters/zero_inplace_drop_first
    grep -q 'TEST zero_inplace_fail_after_one' <<<"$(dmesg_since "$mark")" && RES="fired=yes" || RES="fired=no"
    ct_umount "$MNT"
    ct_mount "$DEV" "$MNT"
    RES="$RES $out $(python3 -I - "$MNT/f" <<'PY'
import os, sys
fd = os.open(sys.argv[1], os.O_RDONLY)
n = z = o = x = 0
for i in range(32):
    b = os.pread(fd, 4096, i * 4096)
    if b == b"N" * 4096: n += 1
    elif b == bytes(4096): z += 1
    elif b == b"O" * 4096: o += 1
    else: x += 1
print("new=%d zero=%d old=%d other=%d" % (n, z, o, x))
PY
)"
    ct_umount "$MNT"
}

round f 0
F="$RES"
log "fixed: $F"
round c 1
C="$RES"
log "control (dropped before writeback): $C"
field() { tr ' ' '\n' <<<"$2" | sed -n "s/^$1=//p" | head -1; }
[ "$(field fired "$F")" = yes ] && [ "$(field fired "$C")" = yes ] ||
    { fail "setup: the zeroing never failed partway ($F / $C)"; ct_exit; }
pass "setup: the in-place zeroing failed after its first extent"
[ "$(field old "$F")" = 0 ] && [ "$(field other "$F")" = 0 ] &&
    pass "1: every block reads the new data or zeros ($F)" || fail "1: $F"
[ "$(field old "$C")" -gt 0 ] && pass "control: dropped first, blocks read their older contents ($C)" ||
    fail "control: $C -- the suite does not reach the older contents"
ct_exit
