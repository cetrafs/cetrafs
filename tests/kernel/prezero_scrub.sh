#!/usr/bin/env bash
# the scrub never takes a unit of the zeroed stock: allocated, named by no file, and registered
#
# A unit in stock is allocated and named by no file -- to the scrub,
# exactly a leaked block. What keeps it is the reservation registry: each
# batch is published there in the same alloc_mutex section that sets its
# bits, and a write taking a unit publishes it on its own span before the
# batch lets go of it (prezero.c).
#   1. two full scrub cycles run while a stock is held: the scrub reclaims
#      nothing, and the stock is still there;
#   2. first writes then take those units: everything written reads back,
#      everything else zeros;
#   3. fsck is clean after unmount.
#
# DISCRIMINATION: prezero_unregistered=1 keeps batches off the registry:
# the same scrub cycles must then reclaim blocks (and the stock is left
# allocated at unmount, prezero_keep_at_close, so nothing frees them twice).
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
P=/sys/module/cetrafs/parameters
for k in prezero_units prezero_idle_secs prezero_unregistered prezero_keep_at_close sparse_unit_off scrub_interval_secs; do
    [ -w "$P/$k" ] || { skip "$k is missing"; ct_exit; }
done
export CT_IMG_DIR="${CT_IMG_DIR:-/var/tmp}"
ZR="$(mktemp "$CT_IMG_DIR/cetrafs-zr-XXXXXX")"
truncate -s 1M "$ZR"
if ! fallocate -z -o 0 -l 65536 "$ZR" 2>/dev/null; then
    rm -f "$ZR"
    skip "$CT_IMG_DIR cannot zero a range in place -- set CT_IMG_DIR to one that can"
    ct_exit
fi
rm -f "$ZR"
MNT="$(ct_mnt pzs)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set alloc_run_blocks 0
ct_param_set convert_unit_blocks 16
ct_param_set sparse_unit_off 0
ct_param_set prezero_units 32
ct_param_set prezero_idle_secs 300
ct_param_set prezero_unregistered 0
ct_param_set prezero_keep_at_close 0
ct_param_set trim_quarantine_secs 1 # else every claim holds the scrub off for 600 s
ct_param_set scrub 0
ct_param_set scrub_interval_secs 2 # scheduled at mount: set before it
ct_param_set scrub_gap_floor_secs 1
ct_param_set scrub_gap_secs 1

DRV="$(ct_tmp pzs-drv)"
cat >"$DRV" <<'PY'
import os, sys, mmap, random
op, path, count, seed = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
def stamp(i): return (b"BLK%08d" % i) * 372 + b"\0" * 4
rng = random.Random(seed)
blocks = [u * 16 + rng.randrange(16) for u in rng.sample(range(1, 1024), count)]
if op == "write":
    f = os.open(path, os.O_RDWR | os.O_CREAT | os.O_DIRECT, 0o644)
    os.ftruncate(f, 1024 * 16 * 4096)
    buf = mmap.mmap(-1, 4096)
    for b in blocks:
        buf.seek(0); buf.write(stamp(b))
        os.pwritev(f, [buf], b * 4096)
    os.fsync(f)
    os.close(f)
else:
    want = set(blocks)
    d = open(path, "rb").read()
    bad = sum(1 for i in range(len(d) // 4096) if d[i * 4096:(i + 1) * 4096] != (stamp(i) if i in want else bytes(4096)))
    print("ok" if bad == 0 else "BAD_%d" % bad)
PY
info() { sed -n "s/^$1: //p" "$PROC/info"; }
get() { sed -n "s/.*$1=\([^ ]*\).*/\1/p" <<<"$2"; }
fsck_v() {
    local o rc=0 lk
    o="$(ct_fsck "$1" 2>&1)" || rc=$?
    lk="$(grep -c 'leaked' <<<"$o" || true)"
    [ "$rc" = 0 ] && [ "$lk" = 0 ] && echo ok || echo "rc${rc}_leak${lk}"
}

# <tag> <unregistered 0|1> -> RES
round() {
    local img dev c0 r0 t0
    img="$(ct_image 560 "pzs$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs_small "$dev" >/dev/null
    echo "$2" >$P/prezero_unregistered
    ct_mount "$dev" "$MNT"
    PROC="$(ct_procdir "$dev")"
    head -c 1M /dev/urandom >"$MNT/keep"
    sync
    python3 -I "$DRV" write "$MNT/s0" 40 1
    wait_for 15 "[ \"\$(sed -n 's/^prezero_held: //p' '$PROC/info')\" -ge 16 ]" || true # refills below half of 32
    RES="held_before=$(info prezero_held)"
    # Two whole cycles, each with its two passes and the gap between.
    c0="$(info scrub_cycles)"
    r0="$(info scrub_reclaimed)"
    ct_param_set scrub 1
    wait_for 60 "[ \"\$(sed -n 's/^scrub_cycles: //p' '$PROC/info')\" -ge $((c0 + 2)) ]" || true
    ct_param_set scrub 0
    RES="$RES cycles=$(($(info scrub_cycles) - c0)) reclaimed=$(($(info scrub_reclaimed) - r0)) held_after=$(info prezero_held)"
    echo 0 >$P/prezero_unregistered
    if [ "$2" = 0 ]; then
        t0="$(info prezero_taken)"
        python3 -I "$DRV" write "$MNT/s1" 20 2
        RES="$RES taken=$(($(info prezero_taken) - t0)) s0=$(python3 -I "$DRV" check "$MNT/s0" 40 1) s1=$(python3 -I "$DRV" check "$MNT/s1" 20 2)"
    else
        echo 1 >$P/prezero_keep_at_close # the scrub freed some of it: never free it again
    fi
    ct_umount "$MNT"
    echo 0 >$P/prezero_keep_at_close
    RES="$RES fsck=$(fsck_v "$dev")"
}

round c 1
C="$RES"
log "control (stock unregistered): $C"
[ "$(get held_before "$C")" -ge 16 ] && [ "$(get cycles "$C")" -ge 2 ] || { fail "control setup: no stock, or the scrub did not run two cycles ($C)"; ct_exit; }
[ "$(get reclaimed "$C")" -gt 0 ] &&
    pass "control: an unregistered stock is reclaimed by the scrub ($(get reclaimed "$C") blocks) -- 1 can see it" ||
    fail "control: the scrub left an unregistered stock alone ($C) -- 1 proves nothing"
round f 0
R="$RES"
log "stock: $R"
[ "$(get held_before "$R")" -ge 16 ] && [ "$(get cycles "$R")" -ge 2 ] || { fail "setup: no stock, or the scrub did not run two cycles ($R)"; ct_exit; }
[ "$(get reclaimed "$R")" = 0 ] && [ "$(get held_after "$R")" -gt 0 ] &&
    pass "1: $(get cycles "$R") scrub cycles over a held stock reclaimed nothing" ||
    fail "1: the scrub took from the stock ($R)"
[ "$(get taken "$R")" -gt 0 ] && [ "$(get s0 "$R")" = ok ] && [ "$(get s1 "$R")" = ok ] &&
    pass "2: $(get taken "$R") first writes took those units: data back, zeros elsewhere" || fail "2: $R"
[ "$(get fsck "$R")" = ok ] && pass "3: fsck clean after unmount" || fail "3: $R"
ct_exit
