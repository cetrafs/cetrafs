#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# data placement on the device's I/O boundary: every new extent's disk offset matches its file offset
#
# An array that works in pages larger than a block (a thin LUN's 16 KiB)
# does a write straddling two of its pages as two page updates. So a new
# data run starts where its disk position matches its file offset modulo
# the device's minimum I/O size (alloc.c, cetrafs_alloc_align_probe()),
# and what extends from it contiguously keeps the match.
#   1. a device that reports nothing (a loop device) gets no alignment;
#   2. with alignment 4 forced, every extent of every way a file gets
#      blocks -- buffered write, O_DIRECT first writes into a sparse file
#      (with and without the zeroed-ahead stock), O_DIRECT extending
#      writes past holes, fallocate -- is congruent modulo 4, after spacer
#      files have shifted first-fit off the boundary; data reads back,
#      fsck is clean;
#   3. a volume whose free space is all misaligned gaps still fills to
#      the end: no ENOSPC with space free, fsck clean;
#   4. O_DIRECT writes past holes (every other block) stay on the boundary
#      AND packed: the file's reserved run moves on to the block on the
#      phase, giving back the ones it skips, instead of being refused and
#      a new run claimed per write -- a synchronous bitmap write each, and
#      a fresh page of a thin LUN each. Data reads back, fsck clean, the
#      free count matches the bitmaps;
#   5. a volume filled to ENOSPC by one writer has nothing left free: the
#      last blocks the allocator has are the writer's own reserved run,
#      which a write off its phase turned down -- the write failed ENOSPC
#      and the close gave the run back free. It now takes them.
#
# DISCRIMINATION: the same files with alignment 1 (off) must show
# misaligned extents, or 2 proves nothing.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
P=/sys/module/cetrafs/parameters
for k in alloc_align_blocks prezero_units sparse_unit_off; do
    [ -w "$P/$k" ] || { skip "$k is missing"; ct_exit; }
done
MNT="$(ct_mnt aln)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set sparse_unit_off 0
ct_param_set prezero_units 0

DRV="$(ct_tmp aln-drv)"
cat >"$DRV" <<'PY'
import os, sys, mmap, random
mode, path = sys.argv[1], sys.argv[2]
B = 4096
buf = mmap.mmap(-1, B)
def stamp(i): return (b"ALN%08d" % i) * 372 + b"\0" * 4
def wr(f, blk):
    buf.seek(0); buf.write(stamp(blk)); os.pwritev(f, [buf], blk * B)
f = os.open(path, os.O_RDWR | os.O_CREAT | os.O_DIRECT, 0o644)
done = []
if mode == "sparse":          # first writes into a sized sparse file
    os.ftruncate(f, 64 << 20)
    rng = random.Random(3)
    for blk in rng.sample(range(1, 16384), 300):
        wr(f, blk); done.append(blk)
elif mode == "stride":        # past EOF, every other block
    for i in range(128):
        wr(f, 2 * i); done.append(2 * i)
elif mode == "extend":        # past EOF, with holes, block by block
    blk = 0
    for i in range(400):
        if i % 50 == 49:
            blk += 5 + i % 3
        wr(f, blk); done.append(blk); blk += 1
os.close(f)
open(path + ".list", "w").write(" ".join(map(str, done)))
PY
CHK="$(ct_tmp aln-chk)"
cat >"$CHK" <<'PY'
import sys
path = sys.argv[1]
want = set(int(x) for x in open(sys.argv[2]).read().split())
def stamp(i): return (b"ALN%08d" % i) * 372 + b"\0" * 4
d = open(path, "rb").read()
bad = sum(1 for i in range(len(d) // 4096) if d[i * 4096:(i + 1) * 4096] != (stamp(i) if i in want else bytes(4096)))
print("ok" if bad == 0 else "BAD_%d" % bad)
PY
# extents of <file> whose disk offset differs from the file offset modulo 4 blocks; "none" if no extents
mis() {
    filefrag -v -b4096 "$1" | awk 'NR > 3 && $4 ~ /^[0-9]/ {
        split($2, l, "[.:]"); split($4, p, "[.:]"); n++; if ((p[1] - l[1]) % 4 != 0) m++ }
        END { if (n == 0) print "none"; else print m + 0 }'
}
info() { sed -n "s/^$1: //p" "$PROC/info"; }
spacer() { dd if=/dev/zero of="$MNT/sp$1" bs=4k count="$1" conv=fsync status=none; }

# <tag> <align> -> RES: per-way misaligned counts, totals, readback, fsck
round() {
    local img dev a0 f0 m t=0 out
    img="$(ct_image 600 "aln$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs_small "$dev" >/dev/null
    ct_param_set alloc_align_blocks "$2"
    ct_mount "$dev" "$MNT"
    PROC="$(ct_procdir "$dev")"
    a0="$(info alloc_aligned)"
    f0="$(info alloc_align_fallbacks)"
    RES="align=$(info alloc_align_blocks)"
    spacer 1
    dd if=/dev/zero of="$MNT/seq" bs=1M count=8 conv=fsync status=none
    spacer 2
    python3 -I "$DRV" sparse "$MNT/sparse"
    spacer 3
    python3 -I "$DRV" extend "$MNT/extend"
    spacer 1
    fallocate -l 8M "$MNT/falloc"
    echo 8 >$P/prezero_units
    sleep 2
    spacer 3
    python3 -I "$DRV" sparse "$MNT/sparsepz"
    echo 0 >$P/prezero_units
    for f in seq sparse extend falloc sparsepz; do
        m="$(mis "$MNT/$f")"
        RES="$RES $f=$m"
        [ "$m" = none ] || t=$((t + m))
    done
    RES="$RES total=$t aligned=$(($(info alloc_aligned) - a0)) fallbacks=$(($(info alloc_align_fallbacks) - f0))"
    ct_umount "$MNT"
    ct_mount "$dev" "$MNT"
    out=ok
    for f in sparse extend sparsepz; do
        [ "$(python3 -I "$CHK" "$MNT/$f" "$MNT/$f.list")" = ok ] || out="BAD_$f"
    done
    ct_umount "$MNT"
    RES="$RES readback=$out fsck=$(ct_fsck "$dev" >/dev/null 2>&1 && echo ok || echo bad)"
}
get() { sed -n "s/.*$1=\([^ ]*\).*/\1/p" <<<"$2"; }

# 1: a device reporting nothing is not aligned
img="$(ct_image 600 alnauto)"
dev="$(ct_loop "$img")"
ct_mkfs_small "$dev" >/dev/null
ct_param_set alloc_align_blocks 0
ct_mount "$dev" "$MNT"
PROC="$(ct_procdir "$dev")"
A="$(info alloc_align_blocks)"
ct_umount "$MNT"
[ "$A" = 1 ] && pass "1: a loop device (minimum I/O $(cat /sys/block/"$(basename "$dev")"/queue/minimum_io_size) bytes) gets no alignment" ||
    fail "1: a loop device got alignment $A"

round c 1
log "control (alignment off): $RES"
for f in seq sparse extend falloc sparsepz; do
    [ "$(get "$f" "$RES")" != none ] || { fail "setup: $f got no extents ($RES)"; ct_exit; }
done
[ "$(get total "$RES")" -gt 0 ] &&
    pass "control: with alignment off the spacers put extents off the boundary -- 2 can see it" ||
    fail "control: no extent was misaligned with alignment off ($RES) -- 2 proves nothing"

round a 4
log "aligned: $RES"
[ "$(get align "$RES")" = 4 ] && [ "$(get aligned "$RES")" -gt 0 ] || fail "2: alignment was not in force ($RES)"
[ "$(get total "$RES")" = 0 ] &&
    pass "2: every extent of every allocation path is on the boundary (aligned runs: $(get aligned "$RES"))" ||
    fail "2: misaligned extents with alignment 4 ($RES)"
[ "$(get readback "$RES")" = ok ] && [ "$(get fsck "$RES")" = ok ] &&
    pass "2: data reads back after a remount; fsck clean" || fail "2: $RES"

# 4: writes past holes keep the reserved run
img="$(ct_image 600 alnstride)"
dev="$(ct_loop "$img")"
ct_mkfs_small "$dev" >/dev/null
ct_param_set alloc_align_blocks 4
ct_mount "$dev" "$MNT"
PROC="$(ct_procdir "$dev")"
a0="$(info alloc_aligned)"
python3 -I "$DRV" stride "$MNT/stride"
RUNS=$(($(info alloc_aligned) - a0))
M="$(mis "$MNT/stride")"
SPAN="$(filefrag -v -b4096 "$MNT/stride" | awk 'NR > 3 && $4 ~ /^[0-9]/ { split($4, p, "[.:]");
    if (lo == "" || p[1] < lo) lo = p[1]; if (p[1] > hi) hi = p[1] } END { print hi - lo + 1 }')"
ct_umount "$MNT"
ct_mount "$dev" "$MNT"
RB="$(python3 -I "$CHK" "$MNT/stride" "$MNT/stride.list")"
ct_umount "$MNT"
FS="$(ct_fsck "$dev" 2>&1)" && FSOK=ok || FSOK=bad
log "stride: misaligned=$M runs=$RUNS span=$SPAN readback=$RB fsck=$FSOK"
[ "$M" != none ] || { fail "4 setup: the stride file got no extents"; ct_exit; }
[ "$M" = 0 ] && pass "4: every write past a hole is on the boundary" || fail "4: $M misaligned extents"
[ "$RUNS" -le 4 ] && [ "$SPAN" -le 300 ] &&
    pass "4: and packed from the file's run ($RUNS runs claimed, 128 blocks over $SPAN)" ||
    fail "4: a run per write past a hole ($RUNS runs claimed, 128 blocks over $SPAN)"
[ "$RB" = ok ] && [ "$FSOK" = ok ] && ! grep -qiE 'leak|mismatch' <<<"$FS" &&
    pass "4: data reads back; fsck clean, nothing leaked" || fail "4: readback=$RB fsck=$FSOK $(grep -iE 'leak|mismatch|^ERR' <<<"$FS" | head -3)"

# 5: a fill to ENOSPC leaves nothing free
img="$(ct_image 560 alnfill)"
dev="$(ct_loop "$img")"
ct_mkfs "$dev" -z 1 -b 512 -J 0 -N 1024 -f >/dev/null
ct_param_set alloc_align_blocks 4
ct_mount "$dev" "$MNT"
PROC="$(ct_procdir "$dev")"
r0="$(info alloc_resv_last_resort)"
dd if=/dev/zero of="$MNT/hole" bs=1M count=1 conv=fsync status=none
dd if=/dev/zero of="$MNT/fill" bs=1M conv=fsync status=none 2>/dev/null || true
sync
LEFT="$(info free_data_blocks)"
LR=$(($(info alloc_resv_last_resort) - r0))
ct_umount "$MNT"
log "fill: free_data_blocks=$LEFT last_resort=$LR"
[ "$LEFT" = 0 ] && pass "5: the fill left nothing free ($LR block(s) from the writer's own run)" ||
    fail "5: ENOSPC with $LEFT blocks free after the fill"
ct_fsck "$dev" >/dev/null 2>&1 && pass "5: fsck clean after the fill" || fail "5: fsck after the fill"

# 3: free space all misaligned gaps -- one-block files at file offset 0
# land on the boundary and leave three-block gaps; then fill to the end.
img="$(ct_image 600 alnfull)"
dev="$(ct_loop "$img")"
ct_mkfs_small "$dev" >/dev/null
ct_param_set alloc_align_blocks 4
ct_param_set alloc_run_blocks 0
ct_mount "$dev" "$MNT"
PROC="$(ct_procdir "$dev")"
mkdir "$MNT/one"
for i in $(seq 1 900); do printf 'x' >"$MNT/one/$i"; done
sync
gaps=0
for i in 1 300 600 900; do [ "$(mis "$MNT/one/$i")" = 0 ] || gaps=1; done
[ "$gaps" = 0 ] || fail "3 setup: one-block files are not on the boundary"
f0="$(info alloc_align_fallbacks)"
dd if=/dev/zero of="$MNT/fill" bs=1M status=none 2>/dev/null || true
sync
FB=$(($(info alloc_align_fallbacks) - f0))
FREE="$(info free_data_blocks)"
log "after the fill: fallbacks=$FB free_data_blocks=$FREE"
ct_umount "$MNT"
[ "$FB" -gt 0 ] || fail "3 setup: the fill never ran out of aligned space -- the case was not arranged"
[ "$FREE" -lt 64 ] && pass "3: the misaligned gaps were used to the end ($FB unaligned runs, $FREE blocks left)" ||
    fail "3: ENOSPC with $FREE blocks free"
ct_fsck "$dev" >/dev/null 2>&1 && pass "3: fsck clean after the fill" || fail "3: fsck after the fill"
ct_exit
