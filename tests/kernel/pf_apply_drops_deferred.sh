#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# applying a peer's queued free drops this node's held-back copy of the block
#
# A tree block edited here is held back (leafdefer.c) and written at the
# next boundary, in place. This node's own free of such a block drops the
# held-back copy (__cetrafs_free_data_extent()): a tree that no longer
# names the block must not have its edit written onto the block's next
# owner. The owner's apply of a PEER's queued free cleared the bits
# itself and dropped nothing. Under nofilelock a close whose boundary did
# not write leaves the copy listed until sync or unmount; a peer then
# truncating the file frees the leaf through this node's queue, the apply
# frees it here, and the block goes to another file. The late boundary
# checks the device first (the old leaf is still there) and writes after;
# a new owner's write landing between the two was overwritten by the old
# tree, and the read-back after the write saw only its own image: nothing
# told (audit 2026-11-28, from the comment pass on leafdefer.c).
#
# Staged on one node, nofilelock, one Zone Group:
#   - a preallocated file F whose O_DIRECT writes spill its map into a
#     leaf L; one more write, its close's boundary skipped
#     (tree_flush_skip_all), leaves L's edit held back;
#   - a file G created, then the volume filled, so L is the one block a
#     write can get once it is free;
#   - the peer's free of L planted in Zone Group 0's queue; the heartbeat
#     applies it;
#   - sync, held between its device check and its writes
#     (late_flush_window_ms); inside the hold G's O_DIRECT write takes L.
# F's record still names L: the peer's map publish is not staged (no
# helper writes a record's tree), so fsck is not the verdict -- G's block,
# read back from the device, is.
#   setup: L was held back, the free was applied, G's block is L;
#   1. G's block holds G's data after the sync;
#   2. the apply dropped the copy (pf_apply_deferred_dropped).
# DISCRIMINATION: pf_apply_keeps_deferred=1, the old apply: the sync
# writes the old leaf over G's data inside the hold.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in tree_flush_skip_all pf_apply_keeps_deferred late_flush_window_ms; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
LP="$(ct_helper leaf_poke)"
PP="$(ct_helper pending_poke)"
MNT="$(ct_mnt pfdd)"
ct_track mnt "$MNT"
ct_param_set scrub 0
ct_param_set auto_defrag 0
ct_param_set tree_flush_skip_all 0
ct_param_set pf_apply_keeps_deferred 0
ct_param_set late_flush_window_ms 0
ct_param_set hb_interval_secs 1

dio_write() { # <path> <block> <tag>
    python3 -I - "$@" <<'PY'
import mmap, os, sys
fd = os.open(sys.argv[1], os.O_RDWR | os.O_DIRECT)
buf = mmap.mmap(-1, 4096)
buf.write(sys.argv[3].encode() * (4096 // len(sys.argv[3])))
os.pwritev(fd, [buf], int(sys.argv[2]) * 4096)
os.close(fd)
PY
}
fill() { # <path>: fallocate until nothing more fits
    python3 -I - "$1" <<'PY'
import os, sys
fd = os.open(sys.argv[1], os.O_RDWR | os.O_CREAT, 0o644)
off = 0
for step in (64 << 20, 1 << 20, 4096):
    while True:
        try:
            os.posix_fallocate(fd, off, step)
        except OSError:
            break
        off += step
os.close(fd)
PY
}

# <keeps 0|1> -> "held= applied= isl= tag= dropped= paused="
round() {
    local img dev f g proc ino l gi gl d0 d1 mark sp held=0 applied=0 isl=0 tag=0 paused=0
    img="$(ct_image 560 "pfdd$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs "$dev" -z 1 -b 512 -J 4 -M 4 -N 1024 -f >/dev/null
    mount -t cetrafs -o nofilelock "$dev" "$MNT"
    proc="$(ct_procdir "$dev")"
    f="$MNT/f"
    g="$MNT/g"
    touch "$g"
    fallocate -l $((4 << 20)) "$f"
    for i in $(seq 0 7); do dio_write "$f" $((i * 64)) "$(printf 'F%07d' $((i * 64)))"; done
    sync # the leaf on the device, nothing held back yet
    ino="$(stat -c %i "$f")"
    l="$("$LP" "$img" leaf "$ino")"
    echo 1 >/sys/module/cetrafs/parameters/tree_flush_skip_all
    dio_write "$f" 900 F0000900 # its close writes nothing: the leaf edit stays held back
    echo 0 >/sys/module/cetrafs/parameters/tree_flush_skip_all
    fill "$MNT/fill"
    echo "$1" >/sys/module/cetrafs/parameters/pf_apply_keeps_deferred
    d0="$(sed -n 's/^pf_apply_deferred_dropped: //p' "$proc/info")"
    "$PP" "$img" add 0 "$l" 1 >/dev/null
    # applied: L free again, so one more block fits
    for _ in $(seq 1 40); do
        [ "$("$PP" "$img" dump 0 | wc -l)" = 0 ] && { applied=1; break; }
        sleep 0.5
    done
    d1="$(sed -n 's/^pf_apply_deferred_dropped: //p' "$proc/info")"
    mark="$(dmesg_mark)"
    echo 4000 >/sys/module/cetrafs/parameters/late_flush_window_ms
    sync &
    sp=$!
    for _ in $(seq 1 20); do
        dmesg_since "$mark" | grep -q "deferred: ino=$ino: TEST pause" && { paused=1; break; }
        sleep 0.2
    done
    dio_write "$g" 0 GGGG0000
    wait "$sp" || true
    echo 0 >/sys/module/cetrafs/parameters/late_flush_window_ms
    echo 0 >/sys/module/cetrafs/parameters/pf_apply_keeps_deferred
    gi="$(stat -c %i "$g")"
    umount "$MNT"
    gl="$("$PP" "$img" extent "$gi" | awk '{print $1}')"
    [ "$gl" = "$l" ] && isl=1
    [ "$(dd if="$img" bs=4096 skip="$l" count=1 status=none | head -c 8)" = GGGG0000 ] && tag=1
    # Held back: the old apply's sync paused on F's set, or the new
    # apply dropped a copy.
    [ "$paused" = 1 ] || [ $((d1 - d0)) -ge 1 ] && held=1
    losetup -d "$dev" 2>/dev/null || true
    echo "held=$held applied=$applied isl=$isl tag=$tag dropped=$((d1 - d0)) paused=$paused"
}
get() { sed -n "s/.*\b$1=\([0-9]*\).*/\1/p" <<<"$2"; }

R="$(round 0)"
log "fixed: $R"
C="$(round 1)"
log "control (apply keeps the copy): $C"
for v in "$R" "$C"; do
    [ "$(get held "$v")" = 1 ] && [ "$(get applied "$v")" = 1 ] && [ "$(get isl "$v")" = 1 ] ||
        { fail "setup: L was not held back, the free not applied, or G did not get L ($v)"; ct_exit; }
done
pass "setup: L held back, the peer's free applied, and G's block is L"
[ "$(get paused "$C")" = 1 ] || { fail "setup: the control's sync never paused on F's set -- the window was not reached ($C)"; ct_exit; }
pass "setup: the control's sync paused on F's held-back set with G's write inside"
[ "$(get tag "$R")" = 1 ] && pass "1: G's block holds G's data after the sync" ||
    fail "1: G's block was overwritten ($R)"
[ "$(get dropped "$R")" -ge 1 ] && pass "2: the apply dropped the held-back copy" ||
    fail "2: the apply dropped nothing ($R)"
[ "$(get tag "$C")" = 0 ] &&
    pass "control: the old apply left the copy, and the sync wrote the old leaf over G's data" ||
    fail "control: G's data survived the old apply -- the suite does not reach the window ($C)"
ct_exit
