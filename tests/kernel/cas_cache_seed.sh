#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a record swap at fdatasync compares against the clean cached record, and a stale one still lands right
#
# The first write into a preallocated block ends at fdatasync in two
# swaps of the inode record (the tree claim, the publish). Each was
# preceded by a device read of the record -- which the same fdatasync
# had read forced-fresh moments before, leaving the cache clean. The
# first attempt now compares against that clean cached copy: a peer's
# write since only makes the CAW miscompare, and the next attempt reads
# the device as before.
#
# On a real CAW target (the LIO loopback fabric), one node:
#   setup: converting writes ran and their swaps took cache seeds;
#   1. the same workload reads the device less than with the cache seed
#      off (cas_cache_seed_off=1, the control);
#   2. a peer's swap between the seed and the CAW (cas_cache_seed_stale_once
#      fires cetrafs_cas_fake_peer_swap()) makes the CAW miscompare, and
#      the fdatasync still succeeds;
#   3. the data written reads back after a remount, and fsck is clean.
#
# NOT OBSERVABLE HERE: the "no change" verdict on a cached image is
# re-asked of the device (cas_seed_reverdicts), but no converting
# fdatasync swaps a record into the image it already holds, so nothing
# here reaches it.
#
# DISCRIMINATION: with cas_cache_seed_off=1 in both rounds, 1 fails (the
# reads are equal) and the setup fails (no seeds); 2 fails if the stale
# knob does not reach a cache-seeded swap (no miscompare counted).
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in cas_cache_seed_off cas_cache_seed_stale_once; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
IMG="$(ct_image 560 cascseed)"
MNT="$(ct_mnt cascseed)"
WHY="$(ct_tmp cascseed-why)"
DISK="$(ct_lio_disks "$IMG" 1 2>"$WHY")" || { skip "$(cat "$WHY")"; ct_exit; }
ct_track mnt "$MNT"
ct_param_set cas_cache_seed_off 0
ct_param_set cas_cache_seed_stale_once 0
ct_mkfs_small "$DISK" >/dev/null
ct_mount "$DISK" "$MNT"
require_cetrafs_mount "$MNT"
PROC="$(ct_procdir "$DISK")"
grep -q 'available=yes' "$PROC/properties" || { fail "setup: the LIO disk is not driven with CAW"; ct_exit; }
STAT="/sys/class/block/$(basename "$(readlink -f "$DISK")")/stat"
[ -r "$STAT" ] || { fail "setup: no block stat for $DISK"; ct_exit; }

ctr() { sed -n "s/^$1: //p" "$PROC/info"; }
reads() { awk '{print $1}' "$STAT"; }

# <file> <count> <tag>: one open, <count> 4 KiB O_DIRECT writes into a
# preallocated file, each followed by fdatasync.
convert() {
    python3 -I - "$1" "$2" "$3" <<'PY'
import mmap, os, sys
path, n, tag = sys.argv[1], int(sys.argv[2]), sys.argv[3]
fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_DIRECT, 0o644)
os.posix_fallocate(fd, 0, n * 2 * 4096)
buf = mmap.mmap(-1, 4096)
for i in range(n):
    buf.seek(0)
    buf.write(("%s-%d" % (tag, i)).encode().ljust(4096, b"."))
    os.pwrite(fd, buf, i * 2 * 4096)
    os.fdatasync(fd)
os.close(fd)
print("done", flush=True)
PY
}

# <seed_off 0|1> <file> -> "reads= seeds="
round() {
    local r0 s0 r1 s1
    echo "$1" >/sys/module/cetrafs/parameters/cas_cache_seed_off
    sync
    r0="$(reads)"
    s0="$(ctr cas_cache_seeds)"
    convert "$MNT/$2" 200 "$2" >/dev/null
    r1="$(reads)"
    s1="$(ctr cas_cache_seeds)"
    echo 0 >/sys/module/cetrafs/parameters/cas_cache_seed_off
    echo "reads=$((r1 - r0)) seeds=$((s1 - s0))"
}
field() { sed -n "s/.*\b$1=\([0-9]*\).*/\1/p" <<<"$2"; }

# Interleaved, twice each, so a background beat lands on both sides.
A1="$(round 0 a1)"
C1="$(round 1 c1)"
A2="$(round 0 a2)"
C2="$(round 1 c2)"
log "seeded: $A1 / $A2; control (seed off): $C1 / $C2"
[ "$(field seeds "$A1")" -ge 200 ] && [ "$(field seeds "$A2")" -ge 200 ] ||
    { fail "setup: the converting writes took too few cache seeds ($A1 / $A2)"; ct_exit; }
[ "$(field seeds "$C1")" = 0 ] && [ "$(field seeds "$C2")" = 0 ] ||
    { fail "setup: the control took cache seeds anyway ($C1 / $C2)"; ct_exit; }
pass "setup: 200 converting fdatasyncs took cache seeds, none with the seed off"
SA=$(($(field reads "$A1") + $(field reads "$A2")))
SC=$(($(field reads "$C1") + $(field reads "$C2")))
# At least one read saved per converting fdatasync, both rounds summed.
[ $((SC - SA)) -ge 400 ] && pass "1: the seeded rounds read the device $SA times against $SC" ||
    fail "1: the cache seed saved too few device reads ($SA against $SC)"

m0="$(ctr cas_miscompares)"
s0="$(ctr cas_cache_seeds)"
echo 1 >/sys/module/cetrafs/parameters/cas_cache_seed_stale_once
MARK="$(dmesg_mark)"
OUT="$(convert "$MNT/stale" 1 stale 2>&1)" || true
left="$(cat /sys/module/cetrafs/parameters/cas_cache_seed_stale_once)"
echo 0 >/sys/module/cetrafs/parameters/cas_cache_seed_stale_once
m1="$(ctr cas_miscompares)"
s1="$(ctr cas_cache_seeds)"
D="$(dmesg_since "$MARK")"
log "stale: seeds +$((s1 - s0)), miscompares +$((m1 - m0)), knob left $left, out: $OUT"
case "$left" in N | 0) ;; *) fail "setup: no cache-seeded swap took the stale knob"; ct_exit ;; esac
grep -q "TEST cas_fresh_timeout_once -- a peer's swap" <<<"$D" ||
    { fail "setup: the fake peer swap did not run: $(grep 'CAS' <<<"$D" | head -2)"; ct_exit; }
[ "$OUT" = done ] && [ $((m1 - m0)) -ge 1 ] &&
    pass "2: a stale cache seed miscompared and the fdatasync still succeeded" ||
    fail "2: stale seed: miscompares +$((m1 - m0)), writer said: $OUT"

ct_umount "$MNT"
ct_mount "$DISK" "$MNT"
ok=1
for f in a1 a2 c1 c2; do
    python3 -I - "$MNT/$f" "$f" <<'PY' || ok=0
import sys
path, tag = sys.argv[1], sys.argv[2]
with open(path, "rb") as fh:
    for i in range(200):
        fh.seek(i * 2 * 4096)
        want = ("%s-%d" % (tag, i)).encode().ljust(4096, b".")
        if fh.read(4096) != want:
            print("mismatch", path, i, flush=True)
            sys.exit(1)
PY
done
s="$(head -c 7 "$MNT/stale")"
[ "$s" = stale-0 ] || ok=0
ct_umount "$MNT"
ct_fsck "$DISK" >/dev/null 2>&1 && fsck=1 || fsck=0
[ "$ok" = 1 ] && [ "$fsck" = 1 ] && pass "3: every write reads back after a remount and fsck is clean" ||
    fail "3: readback ok=$ok fsck=$fsck"
ct_exit
