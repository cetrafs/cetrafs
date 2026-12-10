#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# the read path's whole extent map is used, never answers for a tree that changed, and is never built across a drop or a move
#
# A VM image's random reads land anywhere in ~16k extents: the 16-slot
# ring missed 87% of them on a pgbench run and every miss walked the
# tree, ~13 us of a read's 16-32 us in the filesystem (OCFS2: 2-4 us in
# all). A reader of a spilled tree now builds the whole map, sorted
# (cetrafs_xmap_build()), and looks blocks up in it -- under the ring's
# rules: its key, its generation, its trust gate, holes to readers only,
# and a preallocated run never answered.
#
#   1. used: an O_DIRECT read of a depth-2 file builds one map and is
#      answered from it, and every block reads back right;
#   2. never stale: islands written, read (the map is built), then a
#      punch, a shrink and a regrow -- every block reads back as it
#      should. CONTROL: xmap_trust_stale=1 (no key check, no drop, no
#      rebuild) and the same sequence must be caught;
#   3. a tree move during a build refuses it: an async O_DIRECT write into
#      preallocated space converts, forced to split a leaf (a move) and
#      held there, while a read's build is paused (xmap_build_stall_ms)
#      across it; the generation check off, so the move check is the sole
#      path -- xmap_build_fails moves. CONTROL: tree_move_rerun_off=1, and
#      no build is refused.
#   4. every file reads back after a remount; fsck clean.
#   A drop during a build (the generation): ext_cache_fill_fenced.sh, run
#   against this map as well as the ring.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for p in xmap_max_runs xmap_trust_stale xmap_build_stall_ms ext_cache_ignore_gen tree_move_rerun_off \
    leaf_split_force leaf_split_stall_ms; do
    [ -w "/sys/module/cetrafs/parameters/$p" ] || { skip "$p is missing"; ct_exit; }
done
AIO="$(ct_helper dio_aio)"
ct_param_set convert_unit_blocks 1 # one block per convert: many extents, a depth-2 tree
ct_param_set auto_defrag 0
ct_param_set scrub 0
# The stale-map control reads the punched island's freed blocks through the
# old map and needs their old contents there; the zeroed-ahead stock
# (CT_PREZERO) can refill over them first, and the stale read then
# returns the zeros the check expects.
ct_param_set prezero_units 0
IMG="$(ct_image 600 xmap)"
DEV="$(ct_loop "$IMG")"
MNT="$(ct_mnt xmap)"
ct_track mnt "$MNT"
PD="$(basename "$DEV")"
ct_mkfs "$DEV" -f >/dev/null
ct_mount "$DEV" "$MNT"
require_cetrafs_mount "$MNT"
c() { sed -n "s/^$1: //p" "/proc/fs/cetrafs/$PD/info"; }
remount() { ct_umount "$MNT"; ct_mount "$DEV" "$MNT"; }

NBLK=16384
NW=1500
# <file> <seed>: fallocated, block 0 then seeded random blocks past 63 written
fill() {
    python3 - "$1" "$2" "$NBLK" "$NW" <<'PY'
import os, sys, ctypes, random
path, seed, nblk, nw = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
l = ctypes.CDLL("libc.so.6", use_errno=True)
fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o644)
if l.fallocate(fd, 0, ctypes.c_long(0), ctypes.c_long(nblk * 4096)) != 0:
    sys.exit(3)
os.close(fd)
buf = ctypes.create_string_buffer(8192)
a = (ctypes.addressof(buf) + 4095) & ~4095
mv = (ctypes.c_char * 4096).from_address(a)
fd = os.open(path, os.O_RDWR | os.O_DIRECT)
r = random.Random(seed)
for b in [0] + [r.randrange(64, nblk) for _ in range(nw)]:
    tag = (b"blk%08d-seed%04d\n" % (b, seed))
    mv[:] = (tag * (4096 // len(tag) + 1))[:4096]
    os.pwrite(fd, mv, b * 4096)
os.fsync(fd)
os.close(fd)
PY
}
# <file> <seed> [block1]: every block O_DIRECT, against what fill() wrote; block 1
# is 'D' when the race wrote it, else zeros. Prints bad=<n>.
check() {
    python3 - "$1" "$2" "$NBLK" "$NW" "${3:-zero}" <<'PY'
import os, sys, ctypes, random
path, seed, nblk, nw, b1 = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4]), sys.argv[5]
r = random.Random(seed)
written = set([0] + [r.randrange(64, nblk) for _ in range(nw)])
buf = ctypes.create_string_buffer((1 << 20) + 4096)
a = (ctypes.addressof(buf) + 4095) & ~4095
mv = (ctypes.c_char * (1 << 20)).from_address(a)
fd = os.open(path, os.O_RDONLY | os.O_DIRECT)
bad = 0
zero = bytes(4096)
for chunk in range(0, nblk, 256):
    n = os.preadv(fd, [mv], chunk * 4096)
    data = bytes(mv[:n])
    for i in range(n // 4096):
        b = chunk + i
        d = data[i * 4096:(i + 1) * 4096]
        if b == 1 and b1 == "D":
            ok = d == b"D" * 4096
        elif b in written:
            tag = (b"blk%08d-seed%04d\n" % (b, seed))
            ok = d == (tag * (4096 // len(tag) + 1))[:4096]
        else:
            ok = d == zero
        if not ok:
            bad += 1
            if bad <= 3:
                print("block %d wrong" % b)
os.close(fd)
print("bad=%d" % bad)
sys.stdout.flush()
PY
}

log "setup: three depth-2 fallocated files"
fill "$MNT/a" 1 || { skip "fallocate unsupported here"; ct_umount "$MNT"; ct_exit; }
fill "$MNT/m" 4
fill "$MNT/mc" 5

log "1: used"
remount
B0="$(c xmap_builds)"; H0="$(c xmap_hits)"
OUT="$(check "$MNT/a" 1)"
B1="$(c xmap_builds)"; H1="$(c xmap_hits)"
log "1: builds $((B1 - B0)), hits $((H1 - H0)); $(tr '\n' ' ' <<<"$OUT")"
[ "$((B1 - B0))" -ge 1 ] && [ "$((H1 - H0))" -gt 1000 ] && pass "1: one map built, and it answered the reads" ||
    fail "1: builds $((B1 - B0)), hits $((H1 - H0)) -- the map was not used"
grep -q "^bad=0$" <<<"$OUT" && pass "1: every block read back right from the map" || fail "1: $(tr '\n' ' ' <<<"$OUT")"

# 2. islands with a self-identifying payload, read (the map is built), then
# punched, shrunk and regrown; read back through the mapping path.
content_ok() {
    python3 - "$MNT/frag" <<'PY'
import os, sys, ctypes
ISL, N, PUNCH = 65536, 128, 10
p = sys.argv[1]
f = os.open(p, os.O_RDWR | os.O_CREAT, 0o644)
os.ftruncate(f, 0)
os.ftruncate(f, N * ISL)
for i in range(0, N, 2):
    os.pwrite(f, bytes([(i & 0x7f) | 0x80]) * ISL, i * ISL)
os.fsync(f)
os.posix_fadvise(f, 0, N * ISL, os.POSIX_FADV_DONTNEED)
for i in range(0, N, 2):
    if os.pread(f, ISL, i * ISL) != bytes([(i & 0x7f) | 0x80]) * ISL:
        print("island %d was already wrong before any mutation" % i)
        sys.stdout.flush()
        os._exit(1)
libc = ctypes.CDLL("libc.so.6", use_errno=True)
if libc.fallocate(f, 0x03, ctypes.c_long(PUNCH * ISL), ctypes.c_long(ISL)) != 0:
    print("punch failed")
    sys.stdout.flush()
    os._exit(1)
os.ftruncate(f, 64 * ISL)
os.ftruncate(f, N * ISL)
os.fsync(f)
os.posix_fadvise(f, 0, N * ISL, os.POSIX_FADV_DONTNEED)
bad = []
if os.pread(f, ISL, PUNCH * ISL) != bytes(ISL):
    bad.append("punched island %d does not read as zeros" % PUNCH)
for i in range(64, N, 2):
    if os.pread(f, ISL, i * ISL) != bytes(ISL):
        bad.append("island %d past the truncate does not read as zeros" % i)
        break
for i in range(0, 64, 2):
    if i != PUNCH and os.pread(f, ISL, i * ISL) != bytes([(i & 0x7f) | 0x80]) * ISL:
        bad.append("island %d lost its contents" % i)
        break
os.close(f)
for b in bad:
    print(b)
sys.stdout.flush()
os._exit(1 if bad else 0)
PY
}
log "2: never stale"
# A remount first, each time: the map must be built inside the sequence,
# not left over from a run whose final state this one repeats.
remount
B0="$(c xmap_builds)"
content_ok && R=ok || R=bad
B1="$(c xmap_builds)"
[ "$((B1 - B0))" -ge 1 ] && pass "2: the island file's reads built a map ($((B1 - B0)))" ||
    fail "2: setup: no map was built for the island file -- the check below would test the walk"
[ "$R" = ok ] && pass "2: content survives a punch, a shrink and a regrow under the map" ||
    fail "2: a read landed on the wrong blocks after the tree changed"
remount
ct_param_set xmap_trust_stale 1
content_ok && R=ok || R=bad
ct_param_set xmap_trust_stale 0
[ "$R" = bad ] && pass "2: control: a map kept past the change IS caught" ||
    fail "2: control: the content check passed with a stale map -- it cannot see one"

# <file>: the race of part 3. An async O_DIRECT write of
# block 1 (preallocated) is submitted; 300 ms later an O_DIRECT read of
# block 0 builds the map, paused 2.5 s between its walk and its publish,
# while the write's completion converts. Sets OUT and the counter deltas.
race() {
    local f="$1" b0 r0 x0
    shift
    remount
    b0="$(c xmap_builds)"; r0="$(c xmap_refused)"; x0="$(c xmap_build_fails)"
    ct_param_set xmap_build_stall_ms 2500
    OUT="$("$AIO" readmid "$f" 4096 4096 300 0)"
    ct_param_set xmap_build_stall_ms 0
    DB=$(($(c xmap_builds) - b0)); DR=$(($(c xmap_refused) - r0)); DX=$(($(c xmap_build_fails) - x0))
}

log "3: a tree move during a build"
ct_param_set ext_cache_ignore_gen 1 # the move check alone
ct_param_set leaf_split_force 1
ct_param_set leaf_split_stall_ms 800
race "$MNT/m"
log "3: $OUT; builds $DB refused $DR failed $DX"
# A later build, once the move is over, is right to succeed; the one that
# straddled it must not have.
[ "$DX" -ge 1 ] && pass "3: the build a tree move overlapped was refused ($DX)" ||
    fail "3: builds $DB, failed $DX -- no build was refused across the move (or the race was not arranged)"
grep -q 'read=4096 first=b' <<<"$OUT" && pass "3: the read returned block 0's data" || fail "3: the read returned: $OUT"
ct_param_set tree_move_rerun_off 1
race "$MNT/mc"
ct_param_set tree_move_rerun_off 0
ct_param_set leaf_split_force 0
ct_param_set leaf_split_stall_ms 0
ct_param_set ext_cache_ignore_gen 0
log "3 control: $OUT; builds $DB refused $DR failed $DX"
[ "$DX" = 0 ] && [ "$DB" -ge 1 ] && pass "3: control: with the move check off nothing is refused -- the refusal is the check's" ||
    fail "3: control: builds $DB, failed $DX -- something else refused it, the check is not shown to work"

log "4: after a remount, fsck"
remount
for f in a:1:zero m:4:D mc:5:D; do
    IFS=: read -r n s b1 <<<"$f"
    out="$(check "$MNT/$n" "$s" "$b1")"
    grep -q "^bad=0$" <<<"$out" && pass "4: $n reads back right" || fail "4: $n: $(tr '\n' ' ' <<<"$out")"
done
ct_umount "$MNT"
ct_fsck "$DEV" >/dev/null 2>&1 && pass "4: fsck clean" || fail "4: fsck: $(ct_fsck "$DEV" 2>&1 | grep -m3 ERR | tr '\n' ' ')"
ct_exit
