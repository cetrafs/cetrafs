#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a sparse unit the allocator's current group cannot hold goes to another group
#
# The allocator keeps filling one Block Group (its cursor) while it has a
# free block. Near its end that group has blocks but no run a unit long,
# and a unit refused there went in as a single block -- its unit partly
# mapped for good, every later first write into it a single block too,
# each chopping the cursor group further. A random 4k fill of an 8 GiB
# sparse file left 3,328 such units and 20,120 single-block allocations,
# half its extents. Now the unit is placed in another group this node
# owns (cetrafs_sparse_unit_other_bg()).
#
# Setup, on three 512 MiB groups: F1 fills group 0; one block in every
# 64 of its first 64 MiB is punched (free blocks, no unit-long run); F2
# fills group 1, so the cursor is a group with no unit-long run while
# group 2 is empty. Then 20 first writes into 20 units of a sparse file
# over free space poisoned with 0xAA:
#   1. 20 units allocated, all but what the cursor group still held in
#      another group; no single block;
#   2. each unit one extent; written blocks read back, the rest zeros;
#      fsck clean.
#
# DISCRIMINATION: sparse_unit_one_bg=1 (the cursor group only): single
# blocks, no unit -- which is also the proof the setup put the cursor on
# a group with no unit-long run.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
[ -w /sys/module/cetrafs/parameters/sparse_unit_one_bg ] || { skip "sparse_unit_one_bg is missing"; ct_exit; }
# A unit is zeroed with WRITE ZEROES, which a loop device serves as
# FALLOC_FL_ZERO_RANGE on its backing file.
export CT_IMG_DIR="${CT_IMG_DIR:-/var/tmp}"
ZR="$(mktemp "$CT_IMG_DIR/cetrafs-zr-XXXXXX")"
truncate -s 1M "$ZR"
if ! fallocate -z -o 0 -l 65536 "$ZR" 2>/dev/null; then
    rm -f "$ZR"
    skip "$CT_IMG_DIR cannot zero a range in place (FALLOC_FL_ZERO_RANGE) -- set CT_IMG_DIR to one that can"
    ct_exit
fi
rm -f "$ZR"
MNT="$(ct_mnt spue)"
ct_track mnt "$MNT"
P=/sys/module/cetrafs/parameters
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set alloc_run_blocks 0
ct_param_set convert_unit_blocks 128
ct_param_set sparse_unit_off 0
ct_param_set sparse_unit_one_bg 0
ct_param_set prezero_units 0 # the inline path's placement: a stock unit comes from wherever the stock was cut
# The setup empties group 2 (the poison file's rm) and relies on it
# still being ours at the scatter: an empty group or Zone Group can be
# handed back by the heartbeat meanwhile, and then no other group is
# ours to place a unit in. Both hand-backs held for the whole suite.
ct_param_set bg_release_off 1
ct_param_set zg_release_hold 1
# The fallback under test is reached only while the cursor sits on a
# group with no unit-long run; the allocator now moves the cursor off
# such a group first (alloc_skip_crumbs.sh). The old pick, to isolate it.
ct_param_set alloc_crumbs_first 1
UNIT=128

DRV="$(ct_tmp spue-drv)"
cat >"$DRV" <<'PY'
import mmap, os, sys
def stamp(i): return (b"BLK%08d" % i) * 372 + b"\0" * 4
op, path = sys.argv[1], sys.argv[2]
def free(info):
    for l in open(info):
        if l.startswith("free_data_blocks: "):
            return int(l.split()[1])
if op == "fill":  # fill PATH INFO STOP_AT_FREE: O_DIRECT appends until free <= STOP_AT_FREE
    info, stop = sys.argv[3], int(sys.argv[4])
    fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_DIRECT, 0o644)
    big, small = mmap.mmap(-1, 1 << 20), mmap.mmap(-1, 4096)
    big.write(b"F" * (1 << 20)); small.write(b"f" * 4096)
    off = os.lseek(fd, 0, os.SEEK_END)
    while free(info) > stop + 512:
        os.pwritev(fd, [big], off); off += 1 << 20
    while free(info) > stop:
        os.pwritev(fd, [small], off); off += 4096
    os.fsync(fd); os.close(fd)
    print(off // 4096)
elif op == "punch":  # punch PATH BLOCKS: one block in every 64 of the first BLOCKS
    import ctypes
    libc = ctypes.CDLL("libc.so.6", use_errno=True)
    libc.fallocate.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_long, ctypes.c_long]
    fd = os.open(path, os.O_RDWR)
    n = 0
    for b in range(32, int(sys.argv[3]), 64):
        assert libc.fallocate(fd, 0x03, b * 4096, 4096) == 0  # PUNCH_HOLE | KEEP_SIZE
        n += 1
    os.fsync(fd); os.close(fd)
    print(n)
elif op == "scatter":  # scatter PATH: one first write into each of units 1..20, O_DIRECT
    fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_DIRECT, 0o644)
    os.ftruncate(fd, 64 * 128 * 4096)
    buf = mmap.mmap(-1, 4096)
    for u in range(1, 21):
        b = u * 128 + 5
        buf.seek(0); buf.write(stamp(b))
        os.pwritev(fd, [buf], b * 4096)
    os.fsync(fd); os.close(fd)
elif op == "check":
    want = {u * 128 + 5 for u in range(1, 21)}
    d = open(path, "rb").read()
    bad = [i for i in range(len(d) // 4096) if d[i * 4096:(i + 1) * 4096] != (stamp(i) if i in want else bytes(4096))]
    print("ok" if not bad else "BAD_%d" % len(bad))
PY
info() { sed -n "s/^$1: //p" "$PROC/info"; }
get() { sed -n "s/.*$1=\([^ ]*\).*/\1/p" <<<"$2"; }
# FIEMAP records inside each of units 1..20, summed: 20 when every unit is one extent.
unit_extents() {
    python3 -I - "$1" <<'PY2'
import fcntl, struct, sys
n = 0
with open(sys.argv[1], "rb") as f:
    for u in range(1, 21):
        req = bytearray(struct.pack("=QQIIII", u * 128 * 4096, 128 * 4096, 0, 0, 64, 0) + bytes(56 * 64))
        fcntl.ioctl(f, 0xC020660B, req)
        n += struct.unpack_from("=I", req, 20)[0]
print(n)
PY2
}

# <tag> <one_bg 0|1> -> RES
round() {
    local img dev f0 per k u0 c0 e0
    img="$(ct_image 1600 "spue$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs_small "$dev" >/dev/null
    ct_mount "$dev" "$MNT"
    PROC="$(ct_procdir "$dev")"
    f0="$(info free_data_blocks)"
    per=$((f0 / 3))
    # Poison what will stay free (group 2): a block named unzeroed reads 0xAA.
    python3 -I -c '
import os, sys
fd = os.open(sys.argv[1], os.O_WRONLY | os.O_CREAT, 0o644)
chunk = b"\xaa" * (1 << 20)
for i in range(1300):
    os.write(fd, chunk)
os.fsync(fd); os.close(fd)' "$MNT/poison"
    rm -f "$MNT/poison"
    sync
    python3 -I "$DRV" fill "$MNT/f1" "$PROC/info" $((f0 - per)) >/dev/null
    k="$(python3 -I "$DRV" punch "$MNT/f1" 16384)"
    python3 -I "$DRV" fill "$MNT/f2" "$PROC/info" $((per + k)) >/dev/null
    echo "$2" >$P/sparse_unit_one_bg
    u0="$(info sparse_units)"
    c0="$(info dio_converts)"
    e0="$(info sparse_unit_elsewhere)"
    UNOWNED="$(info free_data_blocks_unowned_bgs)"
    python3 -I "$DRV" scatter "$MNT/s"
    echo 0 >$P/sparse_unit_one_bg
    RES="punched=$k unowned=$UNOWNED units=$(($(info sparse_units) - u0)) elsewhere=$(($(info sparse_unit_elsewhere) - e0))"
    RES="$RES single=$(($(info dio_converts) - c0)) unit_ext=$(unit_extents "$MNT/s") data=$(python3 -I "$DRV" check "$MNT/s")"
    ct_umount "$MNT"
    RES="$RES fsck_err=$(ct_fsck "$dev" 2>&1 | grep -cE '^ERR|leaked|FREE' || true)"
}

round c 1
C="$RES"
log "control (the cursor group only): $C"
round f 0
R="$RES"
log "fixed: $R"
[ "$(get unowned "$C")" = 0 ] && [ "$(get unowned "$R")" = 0 ] ||
    { fail "setup: a group was not ours at the scatter (control $C / fixed $R) -- nothing to place a unit in"; ct_exit; }
[ "$(get single "$C")" -ge 10 ] && [ "$(get units "$C")" -le 10 ] ||
    { fail "setup: the cursor group could hold the units anyway ($C) -- nothing here tests the fallback"; ct_exit; }
pass "control: on the cursor group alone, $(get single "$C") of 20 first writes went in as single blocks"
# The cursor group may still hold a unit or two (the control's units):
# every other one must have gone elsewhere.
[ "$(get units "$R")" = 20 ] && [ "$(get single "$R")" = 0 ] &&
    [ "$(get elsewhere "$R")" -ge $((20 - $(get units "$C"))) ] &&
    pass "1: 20 units, $(get elsewhere "$R") placed in another group; no single block" || fail "1: $R"
[ "$(get unit_ext "$R")" = 20 ] && [ "$(get data "$R")" = ok ] && [ "$(get fsck_err "$R")" = 0 ] &&
    pass "2: each unit one extent; written blocks back, the rest zeros; fsck clean" || fail "2: $R"
ct_exit
