#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a strided first write gets its sparse unit at every step, not at every second one
#
# A first write starting a sparse unit right where this node's last
# write or allocation ended is a stream continuing, and keeps the block
# path (cetrafs_sparse_unit_alloc()). The allocation end of a unit used
# to be the unit's END: a writer touching one block per unit -- a strided
# fill -- then started the next unit exactly there, looked like a stream,
# and took a lone block. Every second unit was one block, and each later
# first write into one of those 15/16-empty stretches allocated a block
# alone again: an extent each, and the read path's map retired each time
# (on a 2 GiB file, ~15,000 new extents in 15 s of random writes). The
# stream hint is now where the data ended: the block after what the
# allocating call was asked to map, or where the last write ended.
#
# One node, 64 KiB units (16 blocks), a 64 MiB sparse file:
#   1. strided: one O_DIRECT 4 KiB write at the start of each unit,
#      units 1..1023 -> every step a whole unit (16 blocks each);
#   2. sequential: 4 KiB O_DIRECT writes from unit 1 to the end of unit
#      64 -> one unit (the first), the rest the block path as before;
#   3. both read back what was written and zeros elsewhere after a
#      remount; fsck clean.
#
# DISCRIMINATION: sparse_unit_stream_by_alloc=1 (the unit's end, as
# before) -> 1 fails, half the steps a lone block.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in sparse_unit_off sparse_unit_seq_by_map sparse_unit_stream_by_alloc; do
    [ -w /sys/module/cetrafs/parameters/$k ] || { skip "$k is missing"; ct_exit; }
done
# Units are zeroed with WRITE ZEROES: FALLOC_FL_ZERO_RANGE on a loop
# device's backing file (as sparse_unit_alloc.sh).
export CT_IMG_DIR="${CT_IMG_DIR:-/var/tmp}"
ZR="$(mktemp "$CT_IMG_DIR/cetrafs-zr-XXXXXX")"
truncate -s 1M "$ZR"
if ! fallocate -z -o 0 -l 65536 "$ZR" 2>/dev/null; then
    rm -f "$ZR"
    skip "$CT_IMG_DIR cannot zero a range in place (FALLOC_FL_ZERO_RANGE) -- set CT_IMG_DIR to one that can"
    ct_exit
fi
rm -f "$ZR"
MNT="$(ct_mnt sus)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set alloc_run_blocks 0
ct_param_set convert_unit_blocks 16
ct_param_set sparse_unit_off 0
ct_param_set sparse_unit_seq_by_map 0
ct_param_set sparse_unit_stream_by_alloc 0
P=/sys/module/cetrafs/parameters

DRV="$(ct_tmp sus-drv)"
cat >"$DRV" <<'PY'
import os, sys, mmap
op, path = sys.argv[1], sys.argv[2]
def stamp(b): return (b"S%07d" % b) * 512
if op == "strided":
    blocks = [u * 16 for u in range(1, 1024)]
elif op == "seq":
    blocks = list(range(16, 65 * 16))
if op in ("strided", "seq"):
    f = os.open(path, os.O_RDWR | os.O_CREAT | os.O_DIRECT, 0o644)
    os.ftruncate(f, 1024 * 16 * 4096)
    buf = mmap.mmap(-1, 4096)
    for b in blocks:
        buf.seek(0); buf.write(stamp(b))
        os.pwritev(f, [buf], b * 4096)
    os.fsync(f); os.close(f)
    print("written=%d" % len(blocks))
else:  # verify <strided|seq>
    kind = sys.argv[3]
    want = set([u * 16 for u in range(1, 1024)] if kind == "strided" else range(16, 65 * 16))
    bad = 0
    with open(path, "rb") as f:
        for b in range(1024 * 16):
            d = f.read(4096)
            if d != (stamp(b) if b in want else b"\0" * 4096):
                bad += 1
    print("bad=%d" % bad)
PY

info() { sed -n "s/^$1: //p" "$PROC/info"; }
get() { sed -n "s/.*\b$1=\([0-9]*\).*/\1/p" <<<"$2"; }

# <tag> <kind> <stream_by_alloc 0|1> -> "units= blocks= written= bad= fsck="
round() {
    local u0 out blocks bad fsck=0
    DEV="$(ct_loop "$(ct_image 560 "sus$1")")"
    ct_mkfs_small "$DEV" >/dev/null
    ct_mount "$DEV" "$MNT"
    PROC="$(ct_procdir "$DEV")"
    echo "$3" >$P/sparse_unit_stream_by_alloc
    u0="$(info sparse_units)"
    out="$(python3 -I "$DRV" "$2" "$MNT/f")"
    echo 0 >$P/sparse_unit_stream_by_alloc
    blocks=$(($(stat -c %b "$MNT/f") / 8))
    local units=$(($(info sparse_units) - u0))
    ct_umount "$MNT"
    ct_mount "$DEV" "$MNT"
    bad="$(python3 -I "$DRV" verify "$MNT/f" "$2")"
    ct_umount "$MNT"
    ct_fsck "$DEV" >/dev/null 2>&1 && fsck=1
    echo "units=$units blocks=$blocks $out $bad fsck=$fsck"
}

S="$(round s strided 0)"
log "strided: $S"
[ "$(get written "$S")" = 1023 ] || { fail "setup: the strided fill did not write ($S)"; ct_exit; }
[ "$(get units "$S")" = 1023 ] && [ "$(get blocks "$S")" = $((1023 * 16)) ] &&
    pass "1: every step of a strided fill got its whole unit ($S)" || fail "1: $S"
[ "$(get bad "$S")" = 0 ] && [ "$(get fsck "$S")" = 1 ] &&
    pass "3: the strided file reads back after a remount, fsck clean" || fail "3: $S"

Q="$(round q seq 0)"
log "sequential: $Q"
[ "$(get units "$Q")" = 1 ] && [ "$(get blocks "$Q")" = $((64 * 16)) ] &&
    pass "2: a sequential writer still took one unit, then the block path" || fail "2: $Q"
[ "$(get bad "$Q")" = 0 ] && [ "$(get fsck "$Q")" = 1 ] &&
    pass "3: the sequential file reads back after a remount, fsck clean" || fail "3: $Q"

N="$(round n strided 1)"
log "control (the unit's end as the stream hint): $N"
[ "$(get units "$N")" -lt 1000 ] &&
    pass "control: with the old hint only $(get units "$N") of 1023 steps got a unit -- 1 can fail" ||
    fail "control: the old hint gave every step a unit -- 1 cannot fail ($N)"
ct_exit
