#!/usr/bin/env bash
# a unit no held group has a run for comes from a pool group, and the stock is cut past a fragmented group
#
# cetrafs_alloc_pick_bg() claims a Block Group only when every held one
# is full by COUNT, which a fragmented group never is. After a fill the
# held groups had blocks free in pieces under a unit: 74% of the unit
# allocations failed, each first write went down the converting block
# path, every convert retired the read path's map, and a sparse writer
# ran at 4.8k IOPS against 26k (docs/PERFORMANCE.md). Now the unit takes
# a group from the pool (cetrafs_sparse_unit_pool()), and the zeroed stock
# tries the next fullest held group instead of only the fullest
# (cetrafs_pz_alloc_batch()).
#
# Setup, three 512 MiB groups in one Zone Group: F1 fills group 0, one
# block in every 8 of its first 320 MiB is punched -- 10,240 free, past
# the stock's margin, and no run longer than a block; groups 1 and 2,
# empty, are handed back to the pool.
# Then 20 first writes into 20 units of a sparse file, stock off:
#   1. 20 units, at least one pool claim, no single block (no convert);
#   2. each unit one extent; written blocks read back, the rest zeros;
#      fsck clean;
#   3. with the claimed group holding data, a stock of 8 is cut: the
#      fullest held group (0) has no run, the next one has;
#   4. four writers released together on the same setup: one pool claim
#      serves the burst; 20 units, one extent each, data, fsck clean.
#
# 4 holds the first claim 300 ms (pool_claim_delay_ms) so the other
# writers reach it together: they must get its group, not a stale one.
#
# DISCRIMINATION: sparse_unit_claim_off=1 must leave single blocks (and
# shows the setup left no held group with a unit-long run);
# prezero_one_group=1 must leave the stock empty; pool_claim_nodedupe=1
# must make the four-writer burst take more than one group.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
# The punched holes are laid out so that no free run a unit needs is
# left in the held group; with data aligned to a minimum I/O size
# (CT_ALIGN) the file sits differently and the holes leave one.
ct_param_set alloc_align_blocks 1
P=/sys/module/cetrafs/parameters
for k in sparse_unit_claim_off prezero_one_group prezero_units sparse_unit_off pool_claim_nodedupe pool_claim_delay_ms alloc_crumbs_first; do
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
MNT="$(ct_mnt spup)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set scrub 0
# The unit's own pool claim, alone: the allocator passing over a group of
# crumbs (alloc_skip_crumbs.sh) would claim the pool group for it first.
# The claim here still serves a group whose runs are past a crumb and
# short of a unit.
ct_param_set alloc_crumbs_first 1
ct_param_set alloc_run_blocks 0
ct_param_set convert_unit_blocks 128
ct_param_set sparse_unit_off 0
ct_param_set sparse_unit_claim_off 0
ct_param_set prezero_one_group 0
ct_param_set prezero_units 0
ct_param_set pool_claim_nodedupe 0
ct_param_set pool_claim_delay_ms 0
# The hand-back of the two empty groups is the setup: a 1 s tick -- but
# only while waiting for it. The fills write a gigabyte, and a 3 s lease
# over that much I/O on a small box let a renewal miss and the node
# fence itself (EIO mid-fill).
HB0="$(cat $P/hb_interval_secs)" ST0="$(cat $P/stale_secs)"
compress_timing
relax_timing() { echo "$ST0" >$P/stale_secs; echo "$HB0" >$P/hb_interval_secs; }
relax_timing

DRV="$(ct_tmp spup-drv)"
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
elif op == "punch":  # punch PATH BLOCKS: one block in every 8 of the first BLOCKS
    import ctypes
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
elif op == "pscatter":  # pscatter DIR N: N processes, released together, 5 first writes each into DIR/pK
    n = int(sys.argv[3])
    r, w = os.pipe()
    pids = []
    for k in range(n):
        pid = os.fork()
        if pid == 0:
            os.close(w)
            os.read(r, 1)  # the barrier: all start at once
            fd = os.open("%s/p%d" % (path, k), os.O_RDWR | os.O_CREAT | os.O_DIRECT, 0o644)
            os.ftruncate(fd, 64 * 128 * 4096)
            buf = mmap.mmap(-1, 4096)
            for u in range(1, 6):
                b = u * 128 + 5
                buf.seek(0); buf.write(stamp(b))
                os.pwritev(fd, [buf], b * 4096)
            os.fsync(fd); os.close(fd)
            os._exit(0)
        pids.append(pid)
    os.close(r); os.close(w)
    bad = sum(1 for p in pids if os.waitpid(p, 0)[1])
    sys.exit(1 if bad else 0)
elif op == "kick":  # one first write into a new sparse file: a refill runs on a take
    fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_DIRECT, 0o644)
    os.ftruncate(fd, 4 * 128 * 4096)
    buf = mmap.mmap(-1, 4096)
    buf.write(stamp(0))
    os.pwritev(fd, [buf], 2 * 128 * 4096)
    os.close(fd)
elif op == "check":  # check PATH [UNITS]
    want = {u * 128 + 5 for u in range(1, int(sys.argv[3]) + 1 if len(sys.argv) > 3 else 21)}
    d = open(path, "rb").read()
    bad = [i for i in range(len(d) // 4096) if d[i * 4096:(i + 1) * 4096] != (stamp(i) if i in want else bytes(4096))]
    print("ok" if not bad else "BAD_%d" % len(bad))
PY
info() { sed -n "s/^$1: //p" "$PROC/info"; }
get() { sed -n "s/.*$1=\([^ ]*\).*/\1/p" <<<"$2"; }
# FIEMAP records inside each of units 1..N (default 20), summed: N when every unit is one extent.
unit_extents() {
    python3 -I - "$1" "${2:-20}" <<'PY2'
import fcntl, struct, sys
n = 0
with open(sys.argv[1], "rb") as f:
    for u in range(1, int(sys.argv[2]) + 1):
        req = bytearray(struct.pack("=QQIIII", u * 128 * 4096, 128 * 4096, 0, 0, 64, 0) + bytes(56 * 64))
        fcntl.ioctl(f, 0xC020660B, req)
        n += struct.unpack_from("=I", req, 20)[0]
print(n)
PY2
}

# <tag> <claim_off 0|1> -> RES
round() {
    local img dev f0 per k u0 c0 cl0 pool
    img="$(ct_image 1600 "spup$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs "$dev" -z 1 -b 512 -J 0 -N 1024 -f >/dev/null
    ct_mount "$dev" "$MNT"
    PROC="$(ct_procdir "$dev")"
    f0="$(info free_data_blocks)"
    per=$((f0 / 3))
    python3 -I "$DRV" fill "$MNT/f1" "$PROC/info" $((f0 - per)) >/dev/null
    k="$(python3 -I "$DRV" punch "$MNT/f1" 81920)"
    sync
    # Groups 1 and 2 are empty: wait for their hand-back to the pool.
    compress_timing
    pool=0
    if wait_for 60 '[ "$(ct_bgs_of_zg "'"$dev"'" 65535 2>/dev/null | wc -l)" -ge 1 ]' 2>/dev/null; then
        pool="$(ct_bgs_of_zg "$dev" 65535 2>/dev/null | wc -l)"
    fi
    relax_timing
    echo "$2" >$P/sparse_unit_claim_off
    u0="$(info sparse_units)"
    c0="$(info dio_converts)"
    cl0="$(info alloc_run_claims)"
    python3 -I "$DRV" scatter "$MNT/s"
    echo 0 >$P/sparse_unit_claim_off
    RES="punched=$k pool=$pool units=$(($(info sparse_units) - u0)) claims=$(($(info alloc_run_claims) - cl0))"
    RES="$RES single=$(($(info dio_converts) - c0)) unit_ext=$(unit_extents "$MNT/s") data=$(python3 -I "$DRV" check "$MNT/s")"
    # 3: the stock, from the held groups as they now stand -- first from
    # the fullest group alone (its control), then past it.
    echo 1 >$P/prezero_one_group
    echo 8 >$P/prezero_units
    python3 -I "$DRV" kick "$MNT/k1"
    sleep 3
    RES="$RES stock_one=$(info prezero_held)"
    echo 0 >$P/prezero_one_group
    python3 -I "$DRV" kick "$MNT/k2"
    wait_for 10 '[ "$(info prezero_held)" -ge 4 ]' 2>/dev/null || true
    RES="$RES stock=$(info prezero_held)"
    echo 0 >$P/prezero_units
    ct_umount "$MNT"
    RES="$RES fsck_err=$(ct_fsck "$dev" 2>&1 | grep -cE '^ERR|leaked|FREE' || true)"
}

# <tag> <nodedupe 0|1> -> RES: four writers, released together, first
# writes into the same fragmented setup.
pround() {
    local img dev f0 per u0 c0 cl0 pool k ext=0 data=ok
    img="$(ct_image 1600 "spupp$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs "$dev" -z 1 -b 512 -J 0 -N 1024 -f >/dev/null
    ct_mount "$dev" "$MNT"
    PROC="$(ct_procdir "$dev")"
    f0="$(info free_data_blocks)"
    per=$((f0 / 3))
    python3 -I "$DRV" fill "$MNT/f1" "$PROC/info" $((f0 - per)) >/dev/null
    python3 -I "$DRV" punch "$MNT/f1" 81920 >/dev/null
    sync
    compress_timing
    pool=0
    if wait_for 60 '[ "$(ct_bgs_of_zg "'"$dev"'" 65535 2>/dev/null | wc -l)" -ge 2 ]' 2>/dev/null; then
        pool="$(ct_bgs_of_zg "$dev" 65535 2>/dev/null | wc -l)"
    fi
    relax_timing
    echo "$2" >$P/pool_claim_nodedupe
    # The first claimer holds the lock 300 ms: the other three fail their
    # held groups meanwhile and all reach the claim, every run.
    echo 300 >$P/pool_claim_delay_ms
    u0="$(info sparse_units)"
    c0="$(info dio_converts)"
    cl0="$(info alloc_run_claims)"
    mkdir "$MNT/par"
    python3 -I "$DRV" pscatter "$MNT/par" 4 || data=WRITER_FAILED
    echo 0 >$P/pool_claim_nodedupe
    echo 0 >$P/pool_claim_delay_ms
    for k in 0 1 2 3; do
        ext=$((ext + $(unit_extents "$MNT/par/p$k" 5)))
        [ "$(python3 -I "$DRV" check "$MNT/par/p$k" 5)" = ok ] || data=BAD
    done
    RES="pool=$pool units=$(($(info sparse_units) - u0)) claims=$(($(info alloc_run_claims) - cl0))"
    RES="$RES single=$(($(info dio_converts) - c0)) unit_ext=$ext data=$data"
    ct_umount "$MNT"
    RES="$RES fsck_err=$(ct_fsck "$dev" 2>&1 | grep -cE '^ERR|leaked|FREE' || true)"
}

round c 1
C="$RES"
log "control (no pool claim): $C"
round f 0
R="$RES"
log "fixed: $R"
[ "$(get pool "$C")" -ge 1 ] && [ "$(get pool "$R")" -ge 1 ] ||
    { fail "setup: no group was handed back to the pool (control $C / fixed $R)"; ct_exit; }
[ "$(get single "$C")" -ge 10 ] && [ "$(get units "$C")" -le 10 ] ||
    { fail "setup: a held group could hold the units anyway ($C) -- nothing here tests the claim"; ct_exit; }
pass "control: with no pool claim, $(get single "$C") of 20 first writes went in as single blocks (converted)"
[ "$(get units "$R")" = 20 ] && [ "$(get single "$R")" = 0 ] && [ "$(get claims "$R")" -ge 1 ] &&
    pass "1: 20 units from $(get claims "$R") pool claim(s); no single block" || fail "1: $R"
[ "$(get unit_ext "$R")" = 20 ] && [ "$(get data "$R")" = ok ] && [ "$(get fsck_err "$R")" = 0 ] &&
    pass "2: each unit one extent, the data reads back, fsck clean" || fail "2: $R"
[ "$(get stock_one "$R")" = 0 ] ||
    fail "control: the stock was cut from the fullest group alone ($R) -- 3 proves nothing"
[ "$(get stock "$R")" -ge 4 ] && pass "3: the stock was cut past the fragmented group ($(get stock "$R") units)" ||
    fail "3: the stock stayed empty ($R)"

# 4: the same, four writers at once. One claim serves them all; without
# the fold (control) more than one group is taken for the same burst.
pround pc 1
PC="$RES"
log "parallel control (no fold): $PC"
pround pf 0
PF="$RES"
log "parallel: $PF"
[ "$(get pool "$PC")" -ge 2 ] && [ "$(get pool "$PF")" -ge 2 ] ||
    { fail "setup: fewer than two groups in the pool -- a second claim could not happen ($PC / $PF)"; ct_exit; }
[ "$(get claims "$PC")" -ge 2 ] &&
    pass "4: control: with no fold, one burst took $(get claims "$PC") pool groups" ||
    fail "4: control: the burst took $(get claims "$PC") group(s) even unfolded -- 4 proves nothing ($PC)"
[ "$(get claims "$PF")" = 1 ] && pass "4: four writers at once: one pool claim served all" || fail "4: claims: $PF"
[ "$(get units "$PF")" = 20 ] && [ "$(get single "$PF")" = 0 ] && [ "$(get unit_ext "$PF")" = 20 ] &&
    [ "$(get data "$PF")" = ok ] && [ "$(get fsck_err "$PF")" = 0 ] &&
    pass "4: 20 units, one extent each, data reads back, fsck clean" || fail "4: $PF"
[ "$(get data "$PC")" = ok ] && [ "$(get fsck_err "$PC")" = 0 ] ||
    fail "4: the unfolded control lost data or failed fsck ($PC)"
ct_exit
