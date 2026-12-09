#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a full volume gets the stock of zeroed units back before any allocation answers ENOSPC
#
# The stock (prezero.c) is space allocated ahead of need. It must never
# be the reason a write fails: an allocation that finds every owned Block
# Group full -- claims tried -- asks for it back
# (cetrafs_prezero_pressure(), from cetrafs_alloc_pick_bg()) and looks
# again, and the stock is not refilled for a while after.
#
# A stock is built by first writes into a sparse file, then the volume is
# filled to ENOSPC by an O_DIRECT writer while a second writer keeps
# making first writes into sparse holes:
#   1. at ENOSPC nothing is left in stock, and the stock was given back
#      to the allocation (prezero_pressure_freed);
#   2. the space it held went to the files: everything the writers got
#      exceeds what they got with the stock kept, by at least half of it;
#   3. space freed right after (inside the pressure window) is not taken
#      back into stock: first writes there zero inline, and read zeros;
#   4. fsck is clean after unmount: nothing leaked, nothing shared.
#
# DISCRIMINATION: prezero_no_pressure_drain=1 keeps the stock at ENOSPC.
# 1 must then see units held, 2 a smaller total, and 3 (the pressure
# window is opened by the same ask) a refill after the free.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
P=/sys/module/cetrafs/parameters
for k in prezero_units prezero_idle_secs prezero_no_pressure_drain sparse_unit_off; do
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
MNT="$(ct_mnt pzf)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set alloc_run_blocks 0
ct_param_set convert_unit_blocks 16
ct_param_set sparse_unit_off 0
ct_param_set prezero_units 32
ct_param_set prezero_idle_secs 300
ct_param_set prezero_no_pressure_drain 0
UB=$((16 * 4096))

DRV="$(ct_tmp pzf-drv)"
cat >"$DRV" <<'PY'
import os, sys, mmap, random, errno, time
op, path = sys.argv[1], sys.argv[2]
buf = mmap.mmap(-1, 1 << 16)
buf.write(b"\x5c" * (1 << 16))
if op == "fill":
    # O_DIRECT until ENOSPC, 64 KiB then 4 KiB for the last scraps.
    f = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_DIRECT, 0o644)
    off = 0
    for sz in (1 << 16, 4096):
        while True:
            try:
                n = os.pwritev(f, [memoryview(buf)[:sz]], off)
            except OSError as e:
                if e.errno != errno.ENOSPC:
                    raise
                break
            off += n
    os.close(f)
    print(off)
elif op == "sparse":
    # First writes, one per unit, into a 64 MiB sparse file: <count> of
    # them, <gap> seconds apart; stops quietly at ENOSPC.
    count, gap, seed = int(sys.argv[3]), float(sys.argv[4]), int(sys.argv[5])
    f = os.open(path, os.O_RDWR | os.O_CREAT | os.O_DIRECT, 0o644)
    os.ftruncate(f, 1024 * 16 * 4096)
    rng = random.Random(seed)
    done = 0
    for u in rng.sample(range(1, 1024), count):
        try:
            os.pwritev(f, [memoryview(buf)[:4096]], (u * 16 + rng.randrange(16)) * 4096)
            done += 1
        except OSError as e:
            if e.errno != errno.ENOSPC:
                raise
            break
        time.sleep(gap)
    os.close(f)
    print(done)
elif op == "zeros":
    # Every block not written by 'sparse' (5c) reads zeros.
    d = open(path, "rb").read()
    bad = sum(1 for i in range(len(d) // 4096) if d[i * 4096:(i + 1) * 4096] not in (bytes(4096), b"\x5c" * 4096))
    print("ok" if bad == 0 else "BAD_%d" % bad)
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
held() { info prezero_held; }

# <tag> <no_drain 0|1> -> RES
round() {
    local img dev pf0 r0 m0 h0 w fill used
    img="$(ct_image 560 "pzf$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs_small "$dev" >/dev/null
    ct_mount "$dev" "$MNT"
    PROC="$(ct_procdir "$dev")"
    echo "$2" >$P/prezero_no_pressure_drain
    # The stock goes only into a group that already holds data.
    head -c 1M /dev/urandom >"$MNT/keep"
    sync
    python3 -I "$DRV" sparse "$MNT/s0" 40 0 1 >/dev/null
    wait_for 15 "[ \"\$(sed -n 's/^prezero_held: //p' '$PROC/info')\" -ge 16 ]" || true # refills below half of 32
    h0="$(held)"
    pf0="$(info prezero_pressure_freed)"
    # A second writer keeps taking from the stock while the volume fills.
    python3 -I "$DRV" sparse "$MNT/s1" 8 0.1 2 >"$MNT.s1" &
    w=$!
    fill="$(python3 -I "$DRV" fill "$MNT/fill")"
    wait "$w"
    RES="held_before=$h0 held_at_enospc=$(held) pressure_freed=$(($(info prezero_pressure_freed) - pf0))"
    # A last 4 KiB write anywhere: the volume really is out.
    if dd if=/dev/zero of="$MNT/last" bs=4k count=1 oflag=direct 2>/dev/null; then RES="$RES out=no"; else RES="$RES out=yes"; fi
    used="$(du -B1 -c "$MNT/keep" "$MNT/s0" "$MNT/s1" "$MNT/fill" | tail -1 | cut -f1)"
    RES="$RES used=$used"
    # Space back, inside the pressure window: first writes there.
    truncate -s $((fill / 2)) "$MNT/fill"
    sync
    r0="$(info prezero_refilled)"
    m0="$(info prezero_misses)"
    python3 -I "$DRV" sparse "$MNT/s2" 30 0.05 3 >/dev/null
    sleep 2
    RES="$RES window_refilled=$(($(info prezero_refilled) - r0)) window_misses=$(($(info prezero_misses) - m0))"
    RES="$RES s2=$(python3 -I "$DRV" zeros "$MNT/s2") s1=$(python3 -I "$DRV" zeros "$MNT/s1")"
    echo 0 >$P/prezero_no_pressure_drain
    ct_umount "$MNT"
    RES="$RES fsck=$(fsck_v "$dev")"
    rm -f "$MNT.s1"
}

round c 1
C="$RES"
log "control (stock kept at ENOSPC): $C"
[ "$(get held_before "$C")" -ge 16 ] || { fail "control setup: no stock to keep ($C)"; ct_exit; }
[ "$(get out "$C")" = yes ] || { fail "control setup: the volume was not filled ($C)"; ct_exit; }
[ "$(get held_at_enospc "$C")" -gt 0 ] &&
    pass "control: ENOSPC with $(get held_at_enospc "$C") units still in stock -- 1 can see a stock kept" ||
    fail "control: the stock was empty at ENOSPC without the drain ($C) -- 1 proves nothing"
[ "$(get window_refilled "$C")" -gt 0 ] &&
    pass "control: without the ask the stock refilled from freed space -- 3 can see a refill" ||
    fail "control: no refill even without the ask ($C) -- 3 proves nothing"
round f 0
R="$RES"
log "stock: $R"
[ "$(get held_before "$R")" -ge 16 ] && [ "$(get out "$R")" = yes ] || { fail "setup: no stock, or the volume was not filled ($R)"; ct_exit; }
[ "$(get held_at_enospc "$R")" = 0 ] && [ "$(get pressure_freed "$R")" -gt 0 ] &&
    pass "1: at ENOSPC the stock was empty: $(get pressure_freed "$R") units given back to the allocation" ||
    fail "1: ENOSPC answered with the stock held ($R)"
gain=$(($(get used "$R") - $(get used "$C")))
need=$(($(get held_at_enospc "$C") * UB / 2))
[ "$gain" -ge "$need" ] &&
    pass "2: the writers got $((gain / 1024)) KiB more than with the stock kept (at least $((need / 1024)) KiB expected)" ||
    fail "2: the stock's space did not reach the writers: gain $gain < $need ($R / $C)"
[ "$(get window_refilled "$R")" = 0 ] && [ "$(get window_misses "$R")" -gt 0 ] && [ "$(get s2 "$R")" = ok ] && [ "$(get s1 "$R")" = ok ] &&
    pass "3: no refill inside the pressure window; first writes there zeroed inline and read zeros" ||
    fail "3: $R"
[ "$(get fsck "$R")" = ok ] && pass "4: fsck clean after a fill to ENOSPC with a stock" || fail "4: $R"
ct_exit
