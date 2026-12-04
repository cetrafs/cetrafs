#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# an O_DIRECT read runs under the SHARED inode_lock, and nothing frees its blocks under it
#
# blockdev_direct_IO()'s DIO_LOCKING took inode_lock EXCLUSIVELY for every
# direct read, through its mapping and submission, so readers of one file
# queued behind each other -- qemu's io_uring engine hands a disk's
# requests to worker threads, and they took turns. cetrafs_file_read_iter()
# now takes the lock shared, as ext4 and XFS do. This suite proves:
#
#   race       a punch, a truncate or a defrag that starts while a read is
#              held between its mapping and its I/O completes only AFTER
#              the read, and the read returns the data it mapped;
#   control    dio_read_lock=2 (no lock) must fail that check for the
#              defrag, which only the lock keeps out. Punch and truncate
#              are kept out twice: they also drain in-flight direct I/O
#              before they free (inode_dio_wait), and a read raises its
#              in-flight count before its first mapping -- so with the
#              lock removed they still wait, which this suite records
#              rather than asserts (the drain's own suites:
#              dio_truncate_drain.sh, dio_no_fallback.sh);
#   gain       four synchronous readers over a 3 ms delay device overlap
#              (shared) where dio_read_lock=1 (exclusive for the whole
#              read) runs them one at a time, with every byte right.
#
# The window is dio_read_gap_ms, a TEST knob that pauses the next direct
# read after its get_block has mapped, inside the locked section. Why the
# shared lock is enough is argued at cetrafs_file_read_iter() in
# kmod/file.c. Under nofilelock a peer may change the file outside any
# local lock: a ctest matter (ctest/).
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in dio_read_lock dio_read_gap_ms auto_defrag; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
[ -x "$ROOT/userspace/defrag.cetra" ] || { skip "defrag.cetra is not built"; ct_exit; }

ct_param_set auto_defrag 0
ct_param_set dio_read_gap_ms 0
ct_param_set dio_read_lock 0

DEV="$(ct_dev 560 dioread)"
MNT="$(ct_mnt dioread)"
ct_mkfs_small "$DEV" >/dev/null
ct_mount "$DEV" "$MNT"
require_cetrafs_mount "$MNT"
INFO="$(ct_procdir "$DEV")/info"
[ -r "$INFO" ] || { fail "setup: no $INFO"; ct_exit; }

# ---- race: punch / truncate / defrag vs a read held in its section ----
#
# The read is held between its mapping and its I/O for 1500 ms; the other
# operation starts 400 ms in. Correct: it cannot run until the read has
# finished, so it ends after the read, and the read returns the 'A's it
# mapped. The file is written in two passes so it has two extents and the
# defrag has something to move.
RACE_PY='
import os, sys, time, ctypes, subprocess, threading, mmap
MNT, INFO, op, defrag = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
BS = 4096
A = b"A" * BS
def counter():
    for line in open(INFO):
        if line.startswith("dio_shared_reads:"):
            return int(line.split(":")[1])
    raise SystemExit("setup: no dio_shared_reads counter")
def abuf(n):
    b = mmap.mmap(-1, n + BS)
    return b, (-ctypes.addressof(ctypes.c_char.from_buffer(b))) % BS
p = os.path.join(MNT, "race_" + op)
if os.path.exists(p): os.unlink(p)
fd = os.open(p, os.O_RDWR | os.O_CREAT, 0o644)
os.write(fd, A * 4); os.fsync(fd)
f2 = os.open(os.path.join(MNT, "spacer_" + op), os.O_RDWR | os.O_CREAT, 0o644)
os.write(f2, b"S" * BS); os.fsync(f2); os.close(f2)
os.pwrite(fd, A * 4, 4 * BS); os.fsync(fd); os.close(fd)
res = {}
def read():
    fd = os.open(p, os.O_RDONLY | os.O_DIRECT)
    b, o = abuf(8 * BS)
    res["t0"] = time.monotonic()
    c0 = counter()
    try:
        res["rc"] = os.preadv(fd, [memoryview(b)[o:o + 8 * BS]], 0)
    except OSError as e:
        res["rc"] = -e.errno
    res["t1"] = time.monotonic()
    res["delta"] = counter() - c0
    res["data"] = bytes(b[o:o + 8 * BS])
    os.close(fd)
libc = ctypes.CDLL(None, use_errno=True)
libc.fallocate.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_long, ctypes.c_long]
def other():
    time.sleep(0.4)
    res["o0"] = time.monotonic()
    if op == "punch":
        fd = os.open(p, os.O_RDWR)
        rc = libc.fallocate(fd, 0x01 | 0x02, 0, 8 * BS)  # PUNCH_HOLE | KEEP_SIZE
        os.close(fd)
        res["oerr"] = 0 if rc == 0 else ctypes.get_errno()
    elif op == "truncate":
        os.truncate(p, 0)
        res["oerr"] = 0
    elif op == "defrag":
        r = subprocess.run([defrag, p], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        res["oerr"] = r.returncode
    res["o1"] = time.monotonic()
r = threading.Thread(target=read); o = threading.Thread(target=other)
r.start(); o.start(); r.join(); o.join()
print("RESULT rc=%d delta=%d read_s=%.3f op_start_s=%.3f op_end_s=%.3f op_err=%d" % (
    res["rc"], res["delta"], res["t1"] - res["t0"], res["o0"] - res["t0"], res["o1"] - res["t0"], res["oerr"]))
print("DATA %s" % ("ok" if res["rc"] == 8 * BS and res["data"] == A * 8 else "BAD"))
'
race() {
    local op="$1" OUT RC=0
    echo 1500 >/sys/module/cetrafs/parameters/dio_read_gap_ms
    OUT="$(python3 -c "$RACE_PY" "$MNT" "$INFO" "$op" "$ROOT/userspace/defrag.cetra")" || RC=$?
    echo 0 >/sys/module/cetrafs/parameters/dio_read_gap_ms
    RACE_OUT="$OUT"
    RACE_RC=$RC
}
for op in punch truncate defrag; do
    race "$op"
    RES="$(grep '^RESULT' <<<"$RACE_OUT" || true)"
    DATA="$(grep '^DATA' <<<"$RACE_OUT" || true)"
    RD="$(sed -n 's/.*read_s=\([0-9.]*\).*/\1/p' <<<"$RES")"
    SETUP_OK=0
    case "$RES" in *"delta=1 "*) SETUP_OK=1 ;; esac
    if [ "$SETUP_OK" = 1 ] && awk -v s="${RD:-0}" 'BEGIN { exit !(s >= 1.3) }'; then
        pass "race/$op setup: the read took the shared lock and was held for the window ($RES)"
    else
        fail "race/$op setup: the read did not sit in its section long enough -- $RES $DATA (rc=$RACE_RC)"
        ct_exit
    fi
    OPEND="$(sed -n 's/.*op_end_s=\([0-9.]*\).*/\1/p' <<<"$RES")"
    if awk -v op="${OPEND:-0}" -v rd="${RD:-0}" 'BEGIN { exit !(op >= rd) }' && [ "$DATA" = "DATA ok" ]; then
        pass "race/$op: $op finished after the read, and the read returned the data it mapped"
    else
        fail "race/$op: the operation ran inside the read's section, or the read returned wrong data -- $RES $DATA"
    fi
    ct_umount "$MNT"
    ct_fsck "$DEV" >/dev/null && pass "race/$op: fsck clean" || fail "race/$op: fsck found faults"
    ct_mount "$DEV" "$MNT"
done

# Negative control: the same races with no lock. The defrag must get
# inside the window -- finish before the read does -- which is the
# failure the lock exists to prevent. Punch and truncate drain in-flight
# direct I/O as well, so without the lock they still wait: recorded, not
# asserted (see the header).
ct_param_set dio_read_lock 2
for op in punch truncate defrag; do
    race "$op"
    RES="$(grep '^RESULT' <<<"$RACE_OUT" || true)"
    OPEND="$(sed -n 's/.*op_end_s=\([0-9.]*\).*/\1/p' <<<"$RES")"
    RD="$(sed -n 's/.*read_s=\([0-9.]*\).*/\1/p' <<<"$RES")"
    if [ "$op" != defrag ]; then
        log "control/nolock/$op (not asserted; the drain also holds it off): $RES"
    elif awk -v op="${OPEND:-0}" -v rd="${RD:-0}" 'BEGIN { exit !(op < rd) }'; then
        pass "control/nolock/$op: with no lock the operation got inside the window and the check catches it ($RES)"
    else
        fail "control/nolock/$op: with no lock the check still passed -- it cannot discriminate ($RES)"
    fi
    ct_umount "$MNT"
    ct_mount "$DEV" "$MNT"
done
ct_param_set dio_read_lock 0

# ---- gain: four synchronous readers over a delay device ----
#
# A 3 ms per-I/O delay stands in for a SAN. Each reader reads its own
# blocks one at a time. Shared, the device sees four reads at once;
# exclusive for the whole read (dio_read_lock=1), one. The wall-time
# ratio is the measurement; the counter confirms the shared path ran.
GAIN_PY='
import os, sys, time, mmap, ctypes, multiprocessing as mp
MNT, INFO, nproc, nblk = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
BS = 4096
def counter():
    for line in open(INFO):
        if line.startswith("dio_shared_reads:"):
            return int(line.split(":")[1])
def stamp(i, k):
    return (b"R%03d.%06d;" % (i, k)).ljust(BS, b"-")
def worker(args):
    i, path = args
    fd = os.open(path, os.O_RDONLY | os.O_DIRECT)
    m = mmap.mmap(-1, BS + BS)
    o = (-ctypes.addressof(ctypes.c_char.from_buffer(m))) % BS
    bad = 0
    for k in range(nblk):
        n = os.preadv(fd, [memoryview(m)[o:o + BS]], (i * nblk + k) * BS)
        if n != BS or bytes(m[o:o + BS]) != stamp(i, k):
            bad += 1
    os.close(fd)
    return bad
if __name__ == "__main__":
    p = os.path.join(MNT, "gain")
    if not os.path.exists(p):
        fd = os.open(p, os.O_RDWR | os.O_CREAT, 0o644)
        for i in range(nproc):
            for k in range(nblk):
                os.write(fd, stamp(i, k))
        os.fsync(fd); os.close(fd)
    c0 = counter()
    t0 = time.monotonic()
    with mp.Pool(nproc) as pool:
        bads = pool.map(worker, [(i, p) for i in range(nproc)])
    el = time.monotonic() - t0
    print("GAIN elapsed_s=%.3f delta=%d reads=%d bad=%d" % (el, counter() - c0, nproc * nblk, sum(bads)), flush=True)
'
if [ -z "${CT_NO_DELAY:-}" ] && command -v dmsetup >/dev/null 2>&1; then
    ct_umount "$MNT" >/dev/null 2>&1 || true
    DDEV="$(ct_delay_dev 560 3 dioread)"
    if [ -z "$DDEV" ]; then
        skip "gain: dm-delay is not available"
    else
        DMNT="$(ct_mnt dioread_gain)"
        ct_mkfs_small "$DDEV" >/dev/null
        ct_mount "$DDEV" "$DMNT"
        require_cetrafs_mount "$DMNT"
        DINFO="$(ct_procdir "$DDEV")/info"
        for mode in 0 1; do
            ct_param_set dio_read_lock "$mode"
            OUT="$(python3 -c "$GAIN_PY" "$DMNT" "$DINFO" 4 60)" || true
            if [ "$mode" = 0 ]; then SHARED_OUT="$OUT"; else EXCL_OUT="$OUT"; fi
        done
        ct_param_set dio_read_lock 0
        S_EL="$(sed -n 's/^GAIN elapsed_s=\([0-9.]*\).*/\1/p' <<<"$SHARED_OUT")"
        E_EL="$(sed -n 's/^GAIN elapsed_s=\([0-9.]*\).*/\1/p' <<<"$EXCL_OUT")"
        S_D="$(sed -n 's/.*delta=\([0-9]*\).*/\1/p' <<<"$SHARED_OUT")"
        E_D="$(sed -n 's/.*delta=\([0-9]*\).*/\1/p' <<<"$EXCL_OUT")"
        S_BAD="$(sed -n 's/.*bad=\([0-9]*\).*/\1/p' <<<"$SHARED_OUT")"
        E_BAD="$(sed -n 's/.*bad=\([0-9]*\).*/\1/p' <<<"$EXCL_OUT")"
        log "gain: shared ${S_EL:-?}s (counter ${S_D:-?}), exclusive ${E_EL:-?}s (counter ${E_D:-?}), 4 readers x 60 at 3 ms"
        if [ "${S_D:-x}" = 240 ] && [ "${E_D:-x}" = 0 ] && [ "${S_BAD:-x}" = 0 ] && [ "${E_BAD:-x}" = 0 ]; then
            pass "gain: the shared path carried all 240 reads and the exclusive control none, with every byte right"
        else
            fail "gain: counts or data wrong -- shared [$SHARED_OUT] exclusive [$EXCL_OUT]"
        fi
        if [ -n "$S_EL" ] && [ -n "$E_EL" ] && awk -v s="$S_EL" -v e="$E_EL" 'BEGIN { exit !(e / s >= 2.0) }'; then
            pass "gain: shared is $(awk -v s="$S_EL" -v e="$E_EL" 'BEGIN { printf "%.1f", e / s }')x the exclusive control"
        else
            fail "gain: shared ${S_EL:-?}s is not at least 2x faster than exclusive ${E_EL:-?}s"
        fi
        ct_umount "$DMNT" >/dev/null 2>&1 || true
    fi
fi

ct_exit
