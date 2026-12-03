#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a first write into preallocated space zeroes its unit without a device read of the fence
#
# A convert widens to its 64 KiB unit and zeroes the unit's other blocks
# (convert_unit.sh). The zeroing went through the ZERO_RANGE issuer, which
# reads this node's registry row before every call (B-18) -- so every
# converting write paid a device round trip, under the witness mutex, in
# the O_DIRECT completion: on an array the largest cost of a write into a
# preallocated VM image after the flushes. The zeros land in the file's
# own blocks next to the write, which goes out unwitnessed itself, so the
# convert now asks only the clock (cetrafs_zeroout_issue(), !witness).
#
#   One O_DIRECT 4 KiB write into each of 64 units of a preallocated file,
#   no sync: 64 converts, each zeroing, and no witness read among them.
#   SETUP: the 64 converts and widenings happened.
#
# DISCRIMINATION: convert_zero_witness=1 (the witnessed issuer, as before):
# a witness read per zeroed side of every converting write.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in convert_unit_blocks convert_zero_witness; do
    [ -w /sys/module/cetrafs/parameters/$k ] || { skip "$k is missing"; ct_exit; }
done
# The unit is zeroed with WRITE ZEROES (convert_unit.sh: tmpfs cannot).
export CT_IMG_DIR="${CT_IMG_DIR:-/var/tmp}"
ZR="$(mktemp "$CT_IMG_DIR/cetrafs-zr-XXXXXX")"
truncate -s 1M "$ZR"
if ! fallocate -z -o 0 -l 65536 "$ZR" 2>/dev/null; then
    rm -f "$ZR"
    skip "$CT_IMG_DIR cannot zero a range in place (FALLOC_FL_ZERO_RANGE) -- set CT_IMG_DIR to one that can"
    ct_exit
fi
rm -f "$ZR"
MNT="$(ct_mnt czu)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set convert_unit_blocks 16
ct_param_set convert_zero_witness 0
P=/sys/module/cetrafs/parameters
UNITS=64

# <witness 0|1> -> "converts=<n> widened=<n> witness=<n>"
round() {
    local dev proc out
    dev="$(ct_loop "$(ct_image 560 "czu$1")")"
    ct_mkfs_small "$dev" >/dev/null
    ct_mount "$dev" "$MNT"
    proc="$(ct_procdir "$dev")"
    echo "$1" >$P/convert_zero_witness
    out="$(python3 -I - "$MNT/f" "$proc/info" "$UNITS" <<'PY'
import os, sys, mmap
f, info, units = sys.argv[1], sys.argv[2], int(sys.argv[3])
def counters():
    c = {}
    for line in open(info):
        k, _, v = line.partition(": ")
        if v.strip().isdigit():
            c[k] = int(v)
    return c
fd = os.open(f, os.O_CREAT | os.O_RDWR | os.O_DIRECT, 0o644)
os.posix_fallocate(fd, 0, units * 65536)
os.fsync(fd)
b = mmap.mmap(-1, 4096); b.write(b"\x5a" * 4096)
c0 = counters()
for u in range(units):
    os.pwrite(fd, b, u * 65536 + 4096 * (u % 16))
c1 = counters()
os.close(fd)
d = lambda k: c1.get(k, 0) - c0.get(k, 0)
print("converts=%d widened=%d witness=%d" % (d("dio_converts"), d("convert_units_widened"), d("fence_witness_reads")))
sys.stdout.flush()
PY
)" || out="python-failed"
    echo 0 >$P/convert_zero_witness
    umount "$MNT"
    echo "$out"
}
get() { sed -n "s/.*$1=\([0-9]*\).*/\1/p" <<<"$2"; }

R="$(round 0)"
log "fixed: $R"
C="$(round 1)"
log "control (witnessed): $C"
for x in "$R" "$C"; do
    [ "$(get converts "$x")" -ge $UNITS ] 2>/dev/null && [ "$(get widened "$x")" -ge $UNITS ] || {
        fail "setup: $UNITS converting, widening writes did not happen ($x)"
        ct_exit
    }
done
[ "$(get witness "$R")" -eq 0 ] && pass "$UNITS converting writes zeroed their units with no witness read" ||
    fail "converting writes read the fence from the device: $R"
[ "$(get witness "$C")" -ge $UNITS ] &&
    pass "control: the witnessed issuer reads at least once per converting write ($(get witness "$C") for $UNITS) -- the suite discriminates" ||
    fail "control: the witnessed issuer read only $(get witness "$C") times for $UNITS converts ($C)"
ct_exit
