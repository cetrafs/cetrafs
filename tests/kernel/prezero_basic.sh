#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# first writes into a sparse file take units zeroed ahead, and every unit still reads as zeros
#
# A first write into a hole zeroed its unit on the device in the writer's
# context, and a VM's whole write stream waited behind each zeroing. Each
# mount now keeps a few units zeroed ahead (prezero_units) and a first
# write takes one (prezero.c). Only WHEN the zeros are written moves.
#
# 2,000 scattered 4 KiB first writes, four into each of 500 units, into
# a sparse file over free space poisoned with 0xAA, O_DIRECT then
# buffered:
#   1. first writes were served from the stock (prezero_taken), and the
#      stock was refilled behind them;
#   2. every written block reads back and every other block reads zeros,
#      before and after a remount;
#   3. a stock nobody uses goes back after prezero_idle_secs
#      (prezero_expired), and nothing is left held;
#   4. unmount gives the stock back: fsck finds no leaked block.
#
# DISCRIMINATION: prezero_skip_zero=1 stocks units without zeroing them:
# 2 must then find 0xAA in blocks nobody wrote.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
P=/sys/module/cetrafs/parameters
for k in prezero_units prezero_idle_secs prezero_skip_zero sparse_unit_off; do
    [ -w "$P/$k" ] || { skip "$k is missing"; ct_exit; }
done
# Units are zeroed with WRITE ZEROES: the loop device serves it as
# ZERO_RANGE on its backing file (sparse_unit_alloc.sh).
export CT_IMG_DIR="${CT_IMG_DIR:-/var/tmp}"
ZR="$(mktemp "$CT_IMG_DIR/cetrafs-zr-XXXXXX")"
truncate -s 1M "$ZR"
if ! fallocate -z -o 0 -l 65536 "$ZR" 2>/dev/null; then
    rm -f "$ZR"
    skip "$CT_IMG_DIR cannot zero a range in place -- set CT_IMG_DIR to one that can"
    ct_exit
fi
rm -f "$ZR"
MNT="$(ct_mnt pzb)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set alloc_run_blocks 0
ct_param_set convert_unit_blocks 16
ct_param_set sparse_unit_off 0
ct_param_set prezero_units 32
ct_param_set prezero_idle_secs 3
ct_param_set prezero_skip_zero 0
UNITS=500
PER=4

DRV="$(ct_tmp pzb-drv)"
cat >"$DRV" <<'PY'
import os, sys, mmap, random
op, path, units, per = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
def stamp(i): return (b"BLK%08d" % i) * 372 + b"\0" * 4
rng = random.Random(11)
us = rng.sample(range(1, 1024), units)
blocks = sorted({u * 16 + o for u in us for o in rng.sample(range(16), per)})
order = blocks[:]
rng.shuffle(order)
if op in ("dio", "buf"):
    f = os.open(path, os.O_RDWR | os.O_CREAT | (os.O_DIRECT if op == "dio" else 0), 0o644)
    os.ftruncate(f, 1024 * 16 * 4096)
    buf = mmap.mmap(-1, 4096)
    for b in order:
        buf.seek(0); buf.write(stamp(b))
        os.pwritev(f, [buf], b * 4096)
    os.fsync(f)
    os.close(f)
elif op == "check":
    want = set(blocks)
    d = open(path, "rb").read()
    bad = [i for i in range(len(d) // 4096) if d[i * 4096:(i + 1) * 4096] != (stamp(i) if i in want else bytes(4096))]
    aa = sum(1 for i in bad if d[i * 4096:i * 4096 + 1] == b"\xaa")
    print("ok" if not bad and len(d) == 1024 * 16 * 4096 else "BAD_%d_stale_%d" % (len(bad), aa))
PY
info() { sed -n "s/^$1: //p" "$PROC/info"; }
# fsck's verdict: "ok", or its exit code and whether it reports a leak
# (a leak is a WARN, exit 0: both are looked at).
fsck_v() {
    local o rc=0 lk
    o="$(ct_fsck "$1" 2>&1)" || rc=$?
    lk="$(grep -c 'leaked' <<<"$o" || true)"
    [ "$rc" = 0 ] && [ "$lk" = 0 ] && echo ok || echo "rc${rc}_leak${lk}"
}
get() { sed -n "s/.*$1=\([^ ]*\).*/\1/p" <<<"$2"; }

# <tag> <skip_zero 0|1> -> RES
round() {
    local img dev t0 m0 r0 e0
    img="$(ct_image 560 "pzb$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs_small "$dev" >/dev/null
    ct_mount "$dev" "$MNT"
    PROC="$(ct_procdir "$dev")"
    # Free space poisoned: a unit nobody zeroed reads 0xAA.
    python3 -I -c '
import os, sys
fd = os.open(sys.argv[1], os.O_WRONLY | os.O_CREAT, 0o644)
chunk = b"\xaa" * (1 << 20)
for i in range(300):
    os.write(fd, chunk)
os.fsync(fd); os.close(fd)' "$MNT/poison"
    rm -f "$MNT/poison"
    sync
    # The poison's groups must keep data for the stock to go there (it
    # never stocks from an empty group): a small file stays.
    head -c 1M /dev/urandom >"$MNT/keep"
    sync
    echo "$2" >$P/prezero_skip_zero
    t0="$(info prezero_taken)"
    m0="$(info prezero_misses)"
    r0="$(info prezero_refilled)"
    python3 -I "$DRV" dio "$MNT/d" "$UNITS" "$PER"
    python3 -I "$DRV" buf "$MNT/b" "$UNITS" "$PER"
    RES="taken=$(($(info prezero_taken) - t0)) misses=$(($(info prezero_misses) - m0)) refilled=$(($(info prezero_refilled) - r0))"
    echo 0 >$P/prezero_skip_zero
    RES="$RES dio=$(python3 -I "$DRV" check "$MNT/d" "$UNITS" "$PER") buf=$(python3 -I "$DRV" check "$MNT/b" "$UNITS" "$PER")"
    # Nobody takes now: the stock expires after prezero_idle_secs.
    e0="$(info prezero_expired)"
    wait_for 15 "[ \"\$(sed -n 's/^prezero_held: //p' '$PROC/info')\" = 0 ]" || true
    RES="$RES held_after_idle=$(info prezero_held) expired=$(($(info prezero_expired) - e0))"
    ct_umount "$MNT"
    ct_mount "$dev" "$MNT"
    PROC="$(ct_procdir "$dev")"
    RES="$RES rdio=$(python3 -I "$DRV" check "$MNT/d" "$UNITS" "$PER") rbuf=$(python3 -I "$DRV" check "$MNT/b" "$UNITS" "$PER")"
    ct_umount "$MNT"
    RES="$RES fsck=$(fsck_v "$dev")"
}

round c 1
C="$RES"
log "control (stock not zeroed): $C"
[ "$(get taken "$C")" -gt 0 ] || { fail "control setup: no first write took from the stock ($C) -- the suite cannot see it"; ct_exit; }
case "$(get dio "$C")$(get buf "$C")" in
*stale_[1-9]*) pass "control: units stocked unzeroed show 0xAA where nobody wrote -- 2 can see a bad stock" ;;
*) fail "control: unzeroed stock was not caught ($C) -- 2 proves nothing" ;;
esac
round f 0
R="$RES"
log "stock: $R"
[ "$(get taken "$R")" -ge $((UNITS)) ] && [ "$(get refilled "$R")" -ge "$(get taken "$R")" ] &&
    pass "1: $(get taken "$R") of $((UNITS * 2)) unit first writes came from the stock ($(get misses "$R") found it empty), refilled behind them" ||
    fail "1: the stock served too few first writes ($R)"
[ "$(get dio "$R")" = ok ] && [ "$(get buf "$R")" = ok ] && [ "$(get rdio "$R")" = ok ] && [ "$(get rbuf "$R")" = ok ] &&
    pass "2: written blocks read back and the rest zeros, before and after a remount" || fail "2: $R"
[ "$(get held_after_idle "$R")" = 0 ] && [ "$(get expired "$R")" -gt 0 ] &&
    pass "3: an unused stock went back after prezero_idle_secs ($(get expired "$R") units)" || fail "3: $R"
[ "$(get fsck "$R")" = ok ] && pass "4: fsck clean after unmount: no unit of the stock leaked" || fail "4: $R"
ct_exit
