#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# the read path's extent map carried across a first write's new unit answers every block right
#
# A first write into a sparse file's hole appends one unit to the tree.
# That used to retire the read path's sorted map (its key moved), so under
# a random first-write load every write walked the unordered leaves. Now
# the append carries the map (cetrafs_inode_xmap_carry()): the run goes in,
# sorted, and the key moves to the new record -- only when the map was
# current for the record the append started from.
#   1. used: O_DIRECT reads (which build the map) interleaved with first
#      writes into new units of a spilled tree -- xmap_carried moves;
#   2. exact: after every first write, the block just written, a block of
#      an older unit and a hole all read back right, from the carried map;
#   3. after a remount every block reads back; fsck clean.
#
# DISCRIMINATION: xmap_carry_drop_run=1 moves the key and leaves the run
# out: the map then answers "hole" for the new unit and 2 must catch it.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
P=/sys/module/cetrafs/parameters
for k in xmap_carry_drop_run xmap_max_runs sparse_unit_off prezero_units; do
    [ -w "$P/$k" ] || { skip "$k is missing"; ct_exit; }
done
# A unit is zeroed with WRITE ZEROES: a loop device serves it as
# FALLOC_FL_ZERO_RANGE on its backing file.
export CT_IMG_DIR="${CT_IMG_DIR:-/var/tmp}"
ZR="$(mktemp "$CT_IMG_DIR/cetrafs-zr-XXXXXX")"
truncate -s 1M "$ZR"
if ! fallocate -z -o 0 -l 65536 "$ZR" 2>/dev/null; then
    rm -f "$ZR"
    skip "$CT_IMG_DIR cannot zero a range in place -- set CT_IMG_DIR to one that can"
    ct_exit
fi
rm -f "$ZR"
MNT="$(ct_mnt xmc)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set alloc_run_blocks 0
ct_param_set convert_unit_blocks 16
ct_param_set sparse_unit_off 0
ct_param_set xmap_max_runs 65536
ct_param_set xmap_carry_drop_run 0

DRV="$(ct_tmp xmc-drv)"
cat >"$DRV" <<'PY'
import os, sys, mmap, random, time
path, seed = sys.argv[1], int(sys.argv[2])
U, NU = 16, 2048
def stamp(i): return (b"XMC%08d" % i) * 372 + b"\0" * 4
rng = random.Random(seed)
units = rng.sample(range(1, NU), 600)
f = os.open(path, os.O_RDWR | os.O_CREAT | os.O_DIRECT, 0o644)
os.ftruncate(f, NU * U * 4096)
wb, rb = mmap.mmap(-1, 4096), mmap.mmap(-1, 4096)
def wr(b):
    wb.seek(0); wb.write(stamp(b)); os.pwritev(f, [wb], b * 4096)
def rd(b):
    os.preadv(f, [rb], b * 4096); return bytes(rb)
written = []
# 1: spill the tree (one extent per unit, never adjacent by chance often)
for u in units[:100]:
    b = u * U + rng.randrange(U); wr(b); written.append(b)
bad = 0
taken = set(units)
holes = [u for u in range(1, NU) if u not in taken]
for u in units[100:]:
    rd(written[rng.randrange(len(written))])   # a reader: builds / uses the map
    time.sleep(0.06)                           # past the build throttle
    rd(written[rng.randrange(len(written))])
    b = u * U + rng.randrange(U); wr(b); written.append(b)
    if rd(b) != stamp(b): bad += 1                         # the new unit's block
    o = written[rng.randrange(len(written))]
    if rd(o) != stamp(o): bad += 1                         # an older one
    h = rng.choice(holes) * U + rng.randrange(U)
    if rd(h) != bytes(4096): bad += 1                      # a hole
    nb = (b // U) * U + ((b % U + 1) % U)                  # same unit, unwritten block: zeros
    if nb not in written and rd(nb) != bytes(4096): bad += 1
os.close(f)
open(path + ".list", "w").write(" ".join(map(str, written)))
print("ok" if bad == 0 else "BAD_%d" % bad)
PY
CHK="$(ct_tmp xmc-chk)"
cat >"$CHK" <<'PY'
import sys
path = sys.argv[1]
want = set(int(x) for x in open(sys.argv[2]).read().split())
def stamp(i): return (b"XMC%08d" % i) * 372 + b"\0" * 4
d = open(path, "rb").read()
bad = sum(1 for i in range(len(d) // 4096) if d[i * 4096:(i + 1) * 4096] != (stamp(i) if i in want else bytes(4096)))
print("ok" if bad == 0 else "BAD_%d" % bad)
PY
info() { sed -n "s/^$1: //p" "$PROC/info"; }
fsck_v() {
    local o rc=0
    o="$(ct_fsck "$1" 2>&1)" || rc=$?
    [ "$rc" = 0 ] && echo ok || echo "rc$rc"
}

# <tag> <drop_run 0|1> -> RES
round() {
    local img dev c0 r0 out lst
    img="$(ct_image 600 "xmc$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs_small "$dev" >/dev/null
    ct_mount "$dev" "$MNT"
    PROC="$(ct_procdir "$dev")"
    c0="$(info xmap_carried)"
    r0="$(info xmap_hits)"
    echo "$2" >$P/xmap_carry_drop_run
    out="$(python3 -I "$DRV" "$MNT/f" 7)"
    echo 0 >$P/xmap_carry_drop_run
    RES="carried=$(($(info xmap_carried) - c0)) hits=$(($(info xmap_hits) - r0)) live=$out"
    lst="$(ct_tmp "xmc$1-list")"
    cp "$MNT/f.list" "$lst"
    ct_umount "$MNT"
    ct_mount "$dev" "$MNT"
    RES="$RES remount=$(python3 -I "$CHK" "$MNT/f" "$lst")"
    ct_umount "$MNT"
    RES="$RES fsck=$(fsck_v "$dev")"
}
get() { sed -n "s/.*$1=\([^ ]*\).*/\1/p" <<<"$2"; }

round c 1
log "control (the run left out of the carried map): $RES"
[ "$(get carried "$RES")" -gt 0 ] || { fail "control setup: no map was carried ($RES)"; ct_exit; }
case "$(get live "$RES")" in
BAD_*) pass "control: a carried map missing the new unit is caught by the reads -- 2 can see it" ;;
*) fail "control: a carried map missing the new unit went unseen ($RES) -- 2 proves nothing" ;;
esac
round f 0
log "carry: $RES"
[ "$(get carried "$RES")" -gt 100 ] && [ "$(get hits "$RES")" -gt 0 ] &&
    pass "1: the map was carried across $(get carried "$RES") first writes and answered $(get hits "$RES") lookups" ||
    fail "1: the carry was not used ($RES)"
[ "$(get live "$RES")" = ok ] && pass "2: every block read through the carried map came back right" || fail "2: $RES"
[ "$(get remount "$RES")" = ok ] && [ "$(get fsck "$RES")" = ok ] &&
    pass "3: every block reads back after a remount; fsck clean" || fail "3: $RES"
ct_exit
