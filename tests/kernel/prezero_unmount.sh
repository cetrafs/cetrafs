#!/usr/bin/env bash
# unmount gives the stock of zeroed units back, also with a refill queued an instant before
#
# A unit in stock is allocated and named by no file. Unmount must free
# every one of them (cetrafs_prezero_close(), from cetrafs_free_sb_info(),
# before the final bitmap and free-count flush), and nothing may run or
# queue after it (CLAUDE.md rule 20): a refill the last first write
# queued is cancelled, not left to allocate into a mount being torn down.
#   1. a stock built by first writes is freed at unmount: fsck finds no
#      leaked block;
#   2. five times over, a first write that leaves the stock empty (a miss
#      queues a refill) is followed at once by the unmount: every fsck
#      clean, and no warning or Oops in the kernel log.
#
# DISCRIMINATION: prezero_keep_at_close=1 leaves the stock allocated at
# unmount: fsck must then report the units as leaked.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
P=/sys/module/cetrafs/parameters
for k in prezero_units prezero_idle_secs prezero_keep_at_close sparse_unit_off; do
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
MNT="$(ct_mnt pzu)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set alloc_run_blocks 0
ct_param_set convert_unit_blocks 16
ct_param_set sparse_unit_off 0
ct_param_set prezero_units 32
ct_param_set prezero_idle_secs 300
ct_param_set prezero_keep_at_close 0

DRV="$(ct_tmp pzu-drv)"
cat >"$DRV" <<'PY'
import os, sys, mmap, random
path, count, seed = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
buf = mmap.mmap(-1, 4096)
buf.write(b"\x5c" * 4096)
f = os.open(path, os.O_RDWR | os.O_CREAT | os.O_DIRECT, 0o644)
os.ftruncate(f, 1024 * 16 * 4096)
rng = random.Random(seed)
for u in rng.sample(range(1, 1024), count):
    os.pwritev(f, [buf], (u * 16 + rng.randrange(16)) * 4096)
os.close(f)
PY
info() { sed -n "s/^$1: //p" "$PROC/info"; }
fsck_v() {
    local o rc=0 lk
    o="$(ct_fsck "$1" 2>&1)" || rc=$?
    lk="$(grep -c 'leaked' <<<"$o" || true)"
    [ "$rc" = 0 ] && [ "$lk" = 0 ] && echo ok || echo "rc${rc}_leak${lk}"
}

# <tag> <keep 0|1> -> HELD (units in stock just before the unmount), FV
stock_round() {
    local img dev
    img="$(ct_image 560 "pzu$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs_small "$dev" >/dev/null
    ct_mount "$dev" "$MNT"
    PROC="$(ct_procdir "$dev")"
    head -c 1M /dev/urandom >"$MNT/keep"
    sync
    python3 -I "$DRV" "$MNT/s" 40 1
    wait_for 15 "[ \"\$(sed -n 's/^prezero_held: //p' '$PROC/info')\" -ge 16 ]" || true # refills below half of 32
    HELD="$(info prezero_held)"
    echo "$2" >$P/prezero_keep_at_close
    ct_umount "$MNT"
    echo 0 >$P/prezero_keep_at_close
    FV="$(fsck_v "$dev")"
}

stock_round c 1
log "control (stock kept at unmount): held=$HELD fsck=$FV"
[ "$HELD" -ge 16 ] || { fail "control setup: no stock built (held=$HELD)"; ct_exit; }
case "$FV" in
*_leak[1-9]*) pass "control: a stock left at unmount shows as leaked blocks -- 1 can see it" ;;
*) fail "control: a stock left allocated went unseen by fsck ($FV) -- 1 proves nothing" ;;
esac
stock_round f 0
log "stock: held=$HELD fsck=$FV"
[ "$HELD" -ge 16 ] || { fail "setup: no stock built (held=$HELD)"; ct_exit; }
[ "$FV" = ok ] && pass "1: a stock of $HELD units was freed at unmount: fsck clean" || fail "1: fsck after unmount: $FV"

# 2: unmount on the heels of a refill. Fresh images: the stock is empty at
# mount, so the first write misses and queues one.
DM="$(dmesg_mark)"
bad=""
for i in 1 2 3 4 5; do
    img="$(ct_image 560 "pzr$i")"
    dev="$(ct_loop "$img")"
    ct_mkfs_small "$dev" >/dev/null
    ct_mount "$dev" "$MNT"
    PROC="$(ct_procdir "$dev")"
    head -c 1M /dev/urandom >"$MNT/keep"
    m0="$(info prezero_misses)"
    python3 -I "$DRV" "$MNT/s" 1 "$i"
    [ "$(info prezero_misses)" -gt "$m0" ] || bad="$bad setup$i"
    ct_umount "$MNT"
    v="$(fsck_v "$dev")"
    [ "$v" = ok ] || bad="$bad fsck$i=$v"
done
kl="$(dmesg_since "$DM")"
nk="$(grep -cE 'WARNING|BUG|Oops|Busy inodes|refcount' <<<"$kl" || true)"
case "$bad" in
*setup*) fail "2 setup: a first write did not find the stock empty ($bad)" ;;
"") [ "$nk" = 0 ] && pass "2: five unmounts on the heels of a refill: fsck clean, kernel log quiet" ||
    fail "2: kernel log after the unmounts: $(grep -E 'WARNING|BUG|Oops|Busy inodes|refcount' <<<"$kl" | head -3)" ;;
*) fail "2: $bad" ;;
esac
ct_exit
