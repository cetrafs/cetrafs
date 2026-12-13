#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a unit no held group has a run for claims a Zone Group when the pool has no Block Group
#
# A first write whose unit no held group has a run for takes a group from
# the pool (cetrafs_sparse_unit_pool()) -- an unowned Block Group into a
# Zone Group held. A volume of one Block Group per Zone Group, mkfs's
# usual shape, never has one: every first write then went down the
# converting single-block path (sparse_unit_pool.sh measured that at 4.8k
# IOPS against 26k), until the held group was full by COUNT, which a
# fragmented one is not. sparse_unit_pool.sh builds three groups in ONE
# Zone Group and so never saw it. Now the unit claims as defrag and
# placement do (cetrafs_alloc_claim_for_run(): a free Block Group, else
# one more Zone Group).
#
# Setup: three Zone Groups of one 512 MiB group each; the node holds one.
# With Zone Group claims off, F1 fills it to ENOSPC, then one block in
# every 8 of its first 320 MiB is punched: 10,240 free, no run longer
# than a block. Claims back on, stock off; 20 first writes into 20 units
# of a sparse file:
#   1. 20 units, no single block (no convert), at least one group claimed;
#   2. each unit one extent; written blocks read back, the rest zeros;
#      fsck clean.
# SETUP (a separate failure): the fill stopped on ENOSPC and the punch
# freed 10,240 blocks.
#
# DISCRIMINATION: sparse_unit_claim_off=1 must leave single blocks -- the
# proof that the setup left no held group with a unit-long run.
# ct-timeout: 300
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
# The punched holes leave no unit-long run only on unaligned data.
ct_param_set alloc_align_blocks 1
P=/sys/module/cetrafs/parameters
for k in sparse_unit_claim_off prezero_units sparse_unit_off alloc_claim_zg_off; do
    [ -w "$P/$k" ] || { skip "$k is missing"; ct_exit; }
done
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
MNT="$(ct_mnt spcz)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set alloc_crumbs_first 1
ct_param_set alloc_run_blocks 0
ct_param_set convert_unit_blocks 128
ct_param_set sparse_unit_off 0
ct_param_set sparse_unit_claim_off 0
ct_param_set prezero_units 0
ct_param_set alloc_claim_zg_off 0

DRV="$(ct_tmp spcz-drv)"
cat >"$DRV" <<'PY'
import ctypes, mmap, os, sys
def stamp(i): return (b"BLK%08d" % i) * 372 + b"\0" * 4
op, path = sys.argv[1], sys.argv[2]
if op == "punch":  # punch PATH BLOCKS: one block in every 8 of the first BLOCKS
    libc = ctypes.CDLL("libc.so.6", use_errno=True)
    libc.fallocate.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_long, ctypes.c_long]
    fd = os.open(path, os.O_RDWR)
    n = 0
    for b in range(4, int(sys.argv[3]), 8):
        assert libc.fallocate(fd, 0x03, b * 4096, 4096) == 0  # PUNCH_HOLE | KEEP_SIZE
        n += 1
    os.fsync(fd); os.close(fd)
    print(n)
elif op == "scatter":  # one first write into each of units 1..20, O_DIRECT
    fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_DIRECT, 0o644)
    os.ftruncate(fd, 64 * 128 * 4096)
    buf = mmap.mmap(-1, 4096)
    for u in range(1, 21):
        b = u * 128 + 5
        buf.seek(0); buf.write(stamp(b))
        os.pwritev(fd, [buf], b * 4096)
    os.fsync(fd); os.close(fd)
elif op == "check":  # check PATH
    want = {u * 128 + 5 for u in range(1, 21)}
    d = open(path, "rb").read()
    bad = [i for i in range(len(d) // 4096) if d[i * 4096:(i + 1) * 4096] != (stamp(i) if i in want else bytes(4096))]
    print("ok" if not bad else "BAD_%d" % len(bad))
elif op == "units":  # FIEMAP records inside each of units 1..20, summed
    import fcntl, struct
    n = 0
    with open(path, "rb") as f:
        for u in range(1, 21):
            req = bytearray(struct.pack("=QQIIII", u * 128 * 4096, 128 * 4096, 0, 0, 64, 0) + bytes(56 * 64))
            fcntl.ioctl(f, 0xC020660B, req)
            n += struct.unpack_from("=I", req, 20)[0]
    print(n)
PY
info() { sed -n "s/^$1: //p" "$PROC/info"; }
get() { sed -n "s/.*$1=\([^ ]*\).*/\1/p" <<<"$2"; }

# <tag> <claim_off 0|1> -> RES
round() {
    local img dev fill_log fillrc k u0 c0 cl0
    img="$(ct_image 1600 "spcz$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs "$dev" -z 3 -b 512 -J 0 -N 1024 -f >/dev/null
    ct_mount "$dev" "$MNT"
    PROC="$(ct_procdir "$dev")"
    echo 1 >$P/alloc_claim_zg_off
    fill_log="$(ct_tmp "spcz$1-fill")"
    fillrc=0
    dd if=/dev/zero of="$MNT/f1" bs=1M oflag=direct status=none 2>"$fill_log" || fillrc=$?
    sync
    k="$(python3 -I "$DRV" punch "$MNT/f1" 81920)"
    echo 0 >$P/alloc_claim_zg_off
    echo "$2" >$P/sparse_unit_claim_off
    u0="$(info sparse_units)"
    c0="$(info dio_converts)"
    cl0="$(info alloc_run_claims)"
    python3 -I "$DRV" scatter "$MNT/s"
    echo 0 >$P/sparse_unit_claim_off
    RES="enospc=$(grep -c 'No space left on device' "$fill_log" || true) punched=$k"
    RES="$RES units=$(($(info sparse_units) - u0)) claims=$(($(info alloc_run_claims) - cl0))"
    RES="$RES single=$(($(info dio_converts) - c0)) unit_ext=$(python3 -I "$DRV" units "$MNT/s")"
    RES="$RES data=$(python3 -I "$DRV" check "$MNT/s")"
    ct_umount "$MNT"
    RES="$RES fsck_err=$(ct_fsck "$dev" 2>&1 | grep -cE '^ERR|leaked|FREE' || true)"
}
setup_ok() { [ "$(get enospc "$1")" -ge 1 ] && [ "$(get punched "$1")" = 10240 ]; }

round c 1
C="$RES"
log "control (no claim): $C"
round f 0
R="$RES"
log "with the claim: $R"
if ! setup_ok "$C" || ! setup_ok "$R"; then
    fail "setup: the held group was not left fragmented and full ($C / $R)"
else
    [ "$(get single "$C")" -gt 0 ] &&
        pass "control: without the claim $(get single "$C") first writes took a single block (no held run, as arranged)" ||
        fail "control: $C -- the setup left a unit-long run in the held group"
    [ "$(get units "$R")" = 20 ] && [ "$(get single "$R")" = 0 ] && [ "$(get claims "$R")" -ge 1 ] &&
        pass "1: 20 units, no single block, $(get claims "$R") group(s) claimed" ||
        fail "1: $R"
    [ "$(get unit_ext "$R")" = 20 ] && [ "$(get data "$R")" = ok ] && [ "$(get fsck_err "$R")" = 0 ] &&
        pass "2: each unit one extent, data reads back, fsck clean" ||
        fail "2: $R"
fi
ct_exit
