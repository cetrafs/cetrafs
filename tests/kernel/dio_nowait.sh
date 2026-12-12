#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# non-blocking I/O: an O_DIRECT overwrite of written blocks is served inline, everything else is -EAGAIN
#
# io_uring issues each request inline with IOCB_NOWAIT, but only to a file
# that advertises FMODE_NOWAIT; cetrafs advertised none, so every request
# went to an io_uring worker thread, and that worker's writes to one file
# run one at a time. Measured with a VM's mail load: OCFS2 (inline) more
# than doubled on io_uring against thread mode, cetrafs stayed level, and
# trailed it by 8-21% (docs/PERFORMANCE.md). Now regular files advertise
# it; the shared-lock overwrite path serves NOWAIT with trylocks, and every
# other NOWAIT write is -EAGAIN before anything is mapped, for the worker
# to redo as before (cetrafs_dio_overwrite_write(),
# __cetrafs_file_write_iter()).
#
# One node, loop device, pwritev2/preadv2 with RWF_NOWAIT:
#   1. 256 aligned O_DIRECT overwrites of written blocks: all served, the
#      data reads back, dio_nowait_writes counts them;
#   2. -EAGAIN, and nothing changed, for a write into a hole (no block
#      allocated), into preallocated space (still reads zeros), past EOF
#      (size unchanged), unaligned, buffered, and O_DSYNC;
#   3. an O_DIRECT read of written blocks is served, the data right;
#   4. while a slowed fallocate holds the file's lock, a NOWAIT overwrite
#      is -EAGAIN at once, and a plain one waits;
#   7. a fresh open of a fragmented file (read map not built): a NOWAIT
#      read is -EAGAIN rather than reading every leaf on the submitting
#      thread; after one plain write, NOWAIT reads and writes go inline;
#   6. a setuid file written by a user without CAP_FSETID: NOWAIT is
#      -EAGAIN with the bit kept; the plain write then strips it;
#   5. fio, io_uring, depth 16, 4 KiB random overwrites with verify:
#      requests handed to an io_uring worker under 5% of those issued
#      (tracepoint io_uring_queue_async_work), verify clean; fsck clean.
#
# DISCRIMINATION: nowait_off=1 (no FMODE_NOWAIT, as before) -> 1 fails
# with EOPNOTSUPP and 5 hands every write to a worker;
# nowait_map_unchecked=1 (map through the device) -> 7's cold read is served.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
P=/sys/module/cetrafs/parameters
for k in nowait_off fallocate_block_delay_us nowait_map_unchecked; do
    [ -w "$P/$k" ] || { skip "$k is missing"; ct_exit; }
done
T=/sys/kernel/tracing
HAVE_FIO=0
if command -v fio >/dev/null 2>&1 && grep -qw io_uring <<<"$(fio --enghelp 2>/dev/null || true)" &&
    [ -w "$T/events/io_uring/io_uring_queue_async_work/enable" ]; then
    HAVE_FIO=1
fi
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set nowait_off 0
ct_param_set fallocate_block_delay_us 0
ct_param_set nowait_map_unchecked 0
DEV="$(ct_dev 600 dnw)"
MNT="$(ct_mnt dnw)"
ct_track mnt "$MNT"
ct_mkfs_small "$DEV" >/dev/null
ct_mount "$DEV" "$MNT"
PROC="$(ct_procdir "$DEV")"
info() { sed -n "s/^$1: //p" "$PROC/info"; }
get() { sed -n "s/.*\b$1=\([-0-9a-zA-Z]*\).*/\1/p" <<<"$2"; }

DRV="$(ct_tmp dnw-drv)"
cat >"$DRV" <<'PY'
import os, sys, mmap, errno, random, time
op, d = sys.argv[1], sys.argv[2]
B = 4096
N = 2048                                  # 8 MiB files
def stamp(b, g): return (b"N%02d%07d" % (g, b)) * 409 + b"\0" * 6
def nw(fd, buf, off):
    try:
        return os.pwritev(fd, [buf], off, os.RWF_NOWAIT)
    except OSError as e:
        return -e.errno
buf = mmap.mmap(-1, B)
if op == "prep":
    f = os.open(d + "/f", os.O_RDWR | os.O_CREAT | os.O_DIRECT, 0o644)
    for b in range(N):
        buf.seek(0); buf.write(stamp(b, 0)); os.pwritev(f, [buf], b * B)
    os.fsync(f); os.close(f)
    g = os.open(d + "/g", os.O_RDWR | os.O_CREAT, 0o644); os.ftruncate(g, N * B); os.close(g)
    h = os.open(d + "/h", os.O_RDWR | os.O_CREAT, 0o644); os.posix_fallocate(h, 0, N * B); os.close(h)
    print("prep=ok")
elif op == "overwrite":                   # 1 and 3
    f = os.open(d + "/f", os.O_RDWR | os.O_DIRECT)
    buf.seek(0); buf.write(stamp(0, 1)); os.pwritev(f, [buf], 0)   # one plain write first
    rng = random.Random(7); blocks = rng.sample(range(1, N), 256)
    ok = eagain = other = 0
    for b in blocks:
        buf.seek(0); buf.write(stamp(b, 1))
        r = nw(f, buf, b * B)
        if r == B: ok += 1
        elif r == -errno.EAGAIN: eagain += 1
        else: other = r
    bad = 0; rd = 0
    for b in blocks:
        try:
            n = os.preadv(f, [buf], b * B, os.RWF_NOWAIT)
        except OSError as e:
            n = -e.errno
        if n == B: rd += 1
        buf.seek(0)
        if buf.read(B) != stamp(b, 1): bad += 1
    os.close(f)
    print("ok=%d eagain=%d other=%d nowait_reads=%d bad=%d" % (ok, eagain, other, rd, bad))
elif op == "refused":                     # 2
    res = {}
    f = os.open(d + "/f", os.O_RDWR | os.O_DIRECT)
    g = os.open(d + "/g", os.O_RDWR | os.O_DIRECT)
    h = os.open(d + "/h", os.O_RDWR | os.O_DIRECT)
    buf.seek(0); buf.write(stamp(9, 2))
    res["hole"] = nw(g, buf, 5 * B)
    res["prealloc"] = nw(h, buf, 5 * B)
    res["eof"] = nw(f, buf, N * B)
    small = mmap.mmap(-1, B)
    try:
        res["unaligned"] = nw(f, memoryview(small)[:512], 512)
    except OSError as e:
        res["unaligned"] = -e.errno
    fb = os.open(d + "/f", os.O_RDWR)
    res["buffered"] = nw(fb, buf, 7 * B)
    fs = os.open(d + "/f", os.O_RDWR | os.O_DIRECT | os.O_DSYNC)
    res["dsync"] = nw(fs, buf, 7 * B)
    for x in (f, g, h, fb, fs): os.close(x)
    st_g = os.stat(d + "/g"); st_f = os.stat(d + "/f")
    with open(d + "/h", "rb") as x: hz = x.read(N * B).count(0) == N * B
    print(" ".join("%s=%d" % (k, v) for k, v in res.items()) +
          " g_blocks=%d f_size=%d h_zeros=%d" % (st_g.st_blocks, st_f.st_size, hz))
elif op == "suidprep":                    # 6: written, then setuid and world-writable (root)
    f = os.open(d + "/s", os.O_RDWR | os.O_CREAT | os.O_DIRECT, 0o644)
    for b in range(16):
        buf.seek(0); buf.write(stamp(b, 0)); os.pwritev(f, [buf], b * B)
    os.fsync(f); os.close(f); os.chmod(d + "/s", 0o4777)
    print("suidprep=ok")
elif op == "suid":                        # 6: run unprivileged (no CAP_FSETID)
    f = os.open(d + "/s", os.O_RDWR | os.O_DIRECT)
    buf.seek(0); buf.write(stamp(4, 6))
    r = nw(f, buf, 4 * B)
    m1 = os.stat(d + "/s").st_mode & 0o7777
    w = os.pwritev(f, [buf], 4 * B)
    m2 = os.stat(d + "/s").st_mode & 0o7777
    buf.seek(0); os.preadv(f, [buf], 4 * B); ok = buf.read(B) == stamp(4, 6)
    os.close(f)
    print("nowait=%d mode_after_nowait=%o plain=%d mode_after_plain=%o data=%d" % (r, m1, w, m2, ok))
elif op == "fragprep":                    # 7: every other block written: 2,048 extents, a spilled tree
    f = os.open(d + "/x", os.O_RDWR | os.O_CREAT | os.O_DIRECT, 0o644)
    os.ftruncate(f, 2 * N * B)
    for b in range(0, 2 * N, 2):
        buf.seek(0); buf.write(stamp(b, 7)); os.pwritev(f, [buf], b * B)
    os.fsync(f); os.close(f)
    print("fragprep=ok")
elif op == "cold":                        # 7: a fresh open, its read map not built yet
    f = os.open(d + "/x", os.O_RDWR | os.O_DIRECT)
    try:
        r1 = os.preadv(f, [buf], 2 * B, os.RWF_NOWAIT)
    except OSError as e:
        r1 = -e.errno
    buf.seek(0); buf.write(stamp(0, 7)); os.pwritev(f, [buf], 0)   # plain: builds the map, sets S_NOSEC
    try:
        r2 = os.preadv(f, [buf], 2 * B, os.RWF_NOWAIT)
    except OSError as e:
        r2 = -e.errno
    ok2 = buf[:B] == stamp(2, 7)
    buf.seek(0); buf.write(stamp(4, 8))
    w2 = nw(f, buf, 4 * B)
    buf.seek(0); os.preadv(f, [buf], 4 * B); ok4 = buf[:B] == stamp(4, 8)
    os.close(f)
    print("cold_read=%d warm_read=%d warm_write=%d data=%d" % (r1, r2, w2, ok2 and ok4))
elif op == "contend":                     # 4: opened first, then told to go while a fallocate holds the lock
    f = os.open(d + "/f", os.O_RDWR | os.O_DIRECT)
    buf.seek(0); buf.write(stamp(3, 3))
    open(sys.argv[3] + ".ready", "w").close()
    for i in range(1000):
        if os.path.exists(sys.argv[3] + ".go"): break
        time.sleep(0.01)
    t = time.monotonic(); r = nw(f, buf, 3 * B); dt = time.monotonic() - t
    t = time.monotonic(); os.pwritev(f, [buf], 3 * B); dt2 = time.monotonic() - t
    os.close(f)
    print("r=%d nowait_ms=%d plain_ms=%d" % (r, dt * 1000, dt2 * 1000))
PY

python3 -I "$DRV" prep "$MNT" >/dev/null

# 1, 3
w0="$(info dio_nowait_writes)"
O="$(python3 -I "$DRV" overwrite "$MNT")"
log "overwrites: $O (dio_nowait_writes +$(($(info dio_nowait_writes) - w0)))"
[ "$(get ok "$O")" = 256 ] && [ "$(get bad "$O")" = 0 ] && [ "$(($(info dio_nowait_writes) - w0))" -ge 256 ] &&
    pass "1: 256 NOWAIT overwrites of written blocks served inline, data right" || fail "1: $O"
[ "$(get nowait_reads "$O")" = 256 ] && pass "3: NOWAIT O_DIRECT reads served" || fail "3: $O"

# 2
p0="$(info nowait_punts)"
R="$(python3 -I "$DRV" refused "$MNT")"
log "refused: $R (nowait_punts +$(($(info nowait_punts) - p0)))"
EAGAIN=-11
ok2=1
for k in hole prealloc eof unaligned buffered dsync; do
    [ "$(get "$k" "$R")" = "$EAGAIN" ] || { ok2=0; fail "2: a NOWAIT $k write was not -EAGAIN ($R)"; }
done
[ "$(get g_blocks "$R")" = 0 ] && [ "$(get f_size "$R")" = $((2048 * 4096)) ] && [ "$(get h_zeros "$R")" = 1 ] ||
    { ok2=0; fail "2: a refused write changed something ($R)"; }
[ "$ok2" = 1 ] && pass "2: hole, preallocated, past EOF, unaligned, buffered and O_DSYNC: -EAGAIN, nothing changed"

# 6: a setuid file: a non-blocking write would have to strip the bit, which is
# a setattr; it is refused, and the plain write that follows strips it.
python3 -I "$DRV" suidprep "$MNT" >/dev/null
chmod a+r "$DRV"   # read by the unprivileged writer below
if command -v setpriv >/dev/null 2>&1; then
    U="$(setpriv --reuid=65534 --regid=65534 --clear-groups python3 -I "$DRV" suid "$MNT" 2>&1)" || true
    log "setuid file, unprivileged writer: $U"
    [ "$(get nowait "$U")" = "$EAGAIN" ] && [ "$(get mode_after_nowait "$U")" = 4777 ] &&
        [ "$(get plain "$U")" = 4096 ] && [ "$(get mode_after_plain "$U")" = 777 ] && [ "$(get data "$U")" = 1 ] &&
        pass "6: a setuid file: NOWAIT is -EAGAIN with the bit kept, the plain write strips it" ||
        fail "6: $U"
else
    skip "6: setpriv is not installed"
fi

# 7: a fresh open of a fragmented file: its read map is not built, and
# mapping would read every leaf on the submitting thread. -EAGAIN until a
# plain access has built it; then inline.
python3 -I "$DRV" fragprep "$MNT" >/dev/null
cold() { sync; echo 3 >/proc/sys/vm/drop_caches; python3 -I "$DRV" cold "$MNT"; }
K="$(cold)"
log "cold map: $K"
[ "$(get cold_read "$K")" = "$EAGAIN" ] && [ "$(get warm_read "$K")" = 4096 ] && [ "$(get warm_write "$K")" = 4096 ] &&
    [ "$(get data "$K")" = 1 ] &&
    pass "7: a cold map is -EAGAIN, not read on the submitter; once built, reads and writes go inline" ||
    fail "7: $K"
echo 1 >$P/nowait_map_unchecked
KC="$(cold)"
echo 0 >$P/nowait_map_unchecked
log "control (map not checked): $KC"
[ "$(get cold_read "$KC")" = 4096 ] &&
    pass "control: without the check the cold read is served inline, reading the tree -- 7 can fail" ||
    fail "control: without the check the cold read was still refused -- 7 cannot fail ($KC)"

# 4: a fallocate past EOF (KEEP_SIZE) holds inode_lock exclusively, slowed per block.
echo 400 >$P/fallocate_block_delay_us
# The file is opened BEFORE the fallocate starts: an open takes the lock too.
SYNC="$(ct_tmp dnw-sync)"
rm -f "$SYNC.ready" "$SYNC.go"
python3 -I "$DRV" contend "$MNT" "$SYNC" >"$SYNC.out" &
CP=$!
wait_for 10 '[ -e "'"$SYNC"'.ready" ]' || { fail "4: setup: the writer did not open the file"; ct_exit; }
fallocate -n -o $((2048 * 4096)) -l $((4096 * 4096)) "$MNT/f" &
FP=$!
sleep 0.3
touch "$SYNC.go"
wait "$CP" || true
wait "$FP" || true
C="$(cat "$SYNC.out")"
echo 0 >$P/fallocate_block_delay_us
log "under a held lock: $C"
[ "$(get r "$C")" = "$EAGAIN" ] && [ "$(get nowait_ms "$C")" -lt 100 ] && [ "$(get plain_ms "$C")" -ge 200 ] &&
    pass "4: under a held lock NOWAIT is -EAGAIN at once ($(get nowait_ms "$C") ms), a plain write waited ($(get plain_ms "$C") ms)" ||
    fail "4: $C"

# 5: io_uring, inline or handed to a worker. <off 0|1> -> "issued= async= verify="
uring() {
    local tr out v kb
    echo "$1" >$P/nowait_off
    kb="$(cat "$T/buffer_size_kb")"
    echo 0 >"$T/tracing_on"
    echo 16384 >"$T/buffer_size_kb"
    echo >"$T/trace"
    echo 1 >"$T/events/io_uring/io_uring_queue_async_work/enable"
    echo 1 >"$T/events/io_uring/io_uring_submit_req/enable"
    echo 1 >"$T/tracing_on"
    v=ok
    fio --name=u --filename="$MNT/f" --rw=randwrite --bs=4k --iodepth=16 --ioengine=io_uring --direct=1 \
        --size=8M --loops=4 --verify=crc32c --do_verify=1 --verify_fatal=1 --verify_state_save=0 --randrepeat=0 \
        --output=/dev/null >/dev/null 2>&1 || v=FAILED
    echo 0 >"$T/tracing_on"
    echo 0 >"$T/events/io_uring/io_uring_queue_async_work/enable"
    echo 0 >"$T/events/io_uring/io_uring_submit_req/enable"
    tr="$(grep 'io_uring_submit_req' "$T/trace" | grep -c '^ *fio' || true)"
    out="$(grep 'io_uring_queue_async_work' "$T/trace" | grep -c '^ *fio' || true)"
    echo >"$T/trace"
    echo "$kb" >"$T/buffer_size_kb"
    echo 0 >$P/nowait_off
    echo "issued=$tr async=$out verify=$v"
}
if [ "$HAVE_FIO" = 1 ]; then
    U="$(uring 0)"
    log "io_uring: $U"
    [ "$(get issued "$U")" -ge 4096 ] || { fail "5: setup: fio issued too few requests ($U)"; ct_exit; }
    [ "$(get verify "$U")" = ok ] && [ $(($(get async "$U") * 20)) -lt "$(get issued "$U")" ] &&
        pass "5: io_uring issued $(get issued "$U") requests, $(get async "$U") handed to a worker; verify clean" ||
        fail "5: $U"
    UC="$(uring 1)"
    log "control (no FMODE_NOWAIT): $UC"
    [ $(($(get async "$UC") * 2)) -ge "$(get issued "$UC")" ] &&
        pass "control: without FMODE_NOWAIT $(get async "$UC") of $(get issued "$UC") went to a worker -- 5 can fail" ||
        fail "control: without FMODE_NOWAIT the requests stayed inline -- 5 cannot fail ($UC)"
else
    skip "5: fio with io_uring, or the io_uring tracepoints, are not available here"
fi

# control for 1
echo 1 >$P/nowait_off
OC="$(python3 -I "$DRV" overwrite "$MNT")"
echo 0 >$P/nowait_off
log "control (no FMODE_NOWAIT): $OC"
[ "$(get ok "$OC")" = 0 ] && [ "$(get other "$OC")" = -95 ] &&
    pass "control: without FMODE_NOWAIT RWF_NOWAIT is refused (EOPNOTSUPP) -- 1 can fail" ||
    fail "control: $OC"

ct_umount "$MNT"
ct_fsck "$DEV" >/dev/null 2>&1 && pass "fsck clean" || fail "fsck reports errors"
ct_exit
