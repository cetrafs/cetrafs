#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a TRIM zeroed under a peer is given back once the file has no peer (the zero scan)
#
# A punch of a file a peer has open cannot free (the peer's map may name
# the blocks): it zeroes the range in place. That marks the file
# (CETRAFS_INODE_ZERO_SCAN, the fact only, no ranges), and once the file
# has no peer a background pass frees every whole sparse unit that reads
# zero and clears the mark (kmod/zscan.c).
#
# The volume is mounted with sparse_unit=64: units of 16 blocks. The
# image is 256 blocks of random data written as parallel direct writes
# into an empty file leave it -- every block its own extent, in shuffled
# places -- so every unit the scan gives back spans 16 extents (judged
# within one extent, the first version gave back nothing on such an
# image). A peer is node 1, registered and beating, with its bit in the
# file's read_open_nodes.
#   M. with the peer: punch blocks 32..95 (4 units) -- zeroed in place,
#      nothing freed, the record marked, zscan_marks moves.
#      CONTROL zscan_no_mark: not marked.
#   G. the peer leaves; this node's own punch of block 200 (no peer, finds
#      the mark) starts a pass: the 64 zero blocks go back to the
#      allocator, the mark is cleared, blocks 32..95 read zero and every
#      other block is unchanged.
#   N. the control's file (no mark) under the same trigger: no pass, the
#      64 zeroed blocks stay allocated.
#   W. a write in the gap (rule 15): marked again (blocks 128..191), the
#      pass held between its look and its punch (zscan_stall_ms), and a
#      write to block 130 lands there -- the run is kept, the write reads
#      back. CONTROL zscan_skip_verify: the same write is freed under the
#      punch and reads back as zeros.
#   P. a peer arriving while the pass is held: the pass stops, nothing is
#      freed, and the file is owed again (ZERO_SCAN, not ZERO_SCANNING).
#   S. nobody has the file open: the scrub's walk queues the pass (a mark
#      planted on a file whose units were written as zeros).
#   fsck clean after each.
# ct-timeout: 600
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
P=/sys/module/cetrafs/parameters
for k in zero_scan zscan_no_mark zscan_skip_verify zscan_stall_ms lock_ignore_readers peer_zero_refuse; do
    [ -w "$P/$k" ] || { skip "$k is missing"; ct_exit; }
done
export CT_IMG_DIR="${CT_IMG_DIR:-/var/tmp}"
ZR="$(mktemp "$CT_IMG_DIR/cetrafs-zr-XXXXXX")"
truncate -s 1M "$ZR"
if ! fallocate -z -o 0 -l 65536 "$ZR" 2>/dev/null; then
    rm -f "$ZR"
    skip "$CT_IMG_DIR cannot zero a range in place (FALLOC_FL_ZERO_RANGE) -- set CT_IMG_DIR to one that can"
    ct_exit
fi
rm -f "$ZR"
LOCK_POKE="$(ct_helper inode_lock_poke)"
NODE_POKE="$(ct_helper node_poke)"
IPOKE="$(ct_helper inode_block_poke)"
MNT="$(ct_mnt zscan)"
ct_track mnt "$MNT"
ct_param_set zero_scan 1
ct_param_set zscan_no_mark 0
ct_param_set zscan_skip_verify 0
ct_param_set zscan_stall_ms 0
ct_param_set peer_zero_refuse 0
ct_param_set lock_ignore_readers 0
ct_param_set auto_defrag 0
ct_param_set scrub 0
counter() { sed -n "s/^$1: //p" "$INFO"; }
get() { grep -o "$1=[^ ]*" <<<"$2" | head -1 | cut -d= -f2; }
flags() { "$IPOKE" "$IMG" flags "$1" 2>/dev/null; }

# fallocate <file> <mode> <first block> <blocks> -> "rc errno"
FALLOC="$(ct_tmp zscan-falloc)"
cat >"$FALLOC" <<'PY'
import ctypes, os, sys
libc = ctypes.CDLL("libc.so.6", use_errno=True)
f = os.open(sys.argv[1], os.O_RDWR)
r = libc.fallocate(f, int(sys.argv[2], 0), ctypes.c_long(int(sys.argv[3]) * 4096), ctypes.c_long(int(sys.argv[4]) * 4096))
e = ctypes.get_errno()
os.close(f)
print("%d %d" % (r, e))
PY
punch() { python3 -I "$FALLOC" "$1" 0x03 "$2" "$3"; } # PUNCH_HOLE|KEEP_SIZE
# zmap <file> <first> <count> -> one char per block: z (zeros) or d (data)
ZMAP="$(ct_tmp zscan-zmap)"
cat >"$ZMAP" <<'PY'
import os, sys
f = os.open(sys.argv[1], os.O_RDONLY | os.O_DIRECT)
first, n = int(sys.argv[2]), int(sys.argv[3])
import mmap
buf = mmap.mmap(-1, 4096)
out = []
for i in range(first, first + n):
    os.preadv(f, [buf], i * 4096)
    out.append("z" if buf[:] == b"\0" * 4096 else "d")
print("".join(out))
PY
zmap() { python3 -I "$ZMAP" "$1" "$2" "$3"; }
# shufwrite <file> <blocks>: every block once, O_DIRECT, shuffled, into an empty file
SHUF="$(ct_tmp zscan-shuf)"
cat >"$SHUF" <<'PY'
import mmap, os, random, sys
f = os.open(sys.argv[1], os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_DIRECT, 0o644)
buf = mmap.mmap(-1, 4096)
order = list(range(int(sys.argv[2])))
random.seed(7)
random.shuffle(order)
for i in order:
    buf[:] = os.urandom(4096)
    os.pwrite(f, buf, i * 4096)
os.fsync(f)
os.close(f)
PY
sumof() { dd if="$1" bs=4096 skip="$2" count="$3" status=none | md5sum | cut -c1-12; }

# wait_count <counter> <above> <secs>: until the counter passes a value
wait_count() {
    local i
    for ((i = 0; i < $3 * 10; i++)); do
        [ "$(counter "$1")" -gt "$2" ] && return 0
        sleep 0.1
    done
    return 1
}

# <tag> [extra mount opts] -> IMG, DEV, INFO; mounted; F (the image), INO
setup() {
    IMG="$(ct_image 560 "zscan$1")"
    DEV="$(ct_loop "$IMG")"
    ct_mkfs_small "$DEV" >/dev/null
    CT_MOUNT_OPTS="sparse_unit=64${2:+,$2}" ct_mount "$DEV" "$MNT"
    INFO="$(ct_procdir "$DEV")/info"
    F="$MNT/image"
    python3 -I "$SHUF" "$F" 256
    sync
    INO="$(stat -c %i "$F")"
    NEXT="$(filefrag "$F" | awk '{print $2}')"
}
peer_in() {
    "$NODE_POKE" "$DEV" 1 1 aa "$(date +%s)" >/dev/null
    ct_beat_row "$DEV" 1
    "$LOCK_POKE" "$DEV" "$INO" --reader 1 >/dev/null
    echo 1 >$P/lock_ignore_readers # this node's own write-open past the reader is not under test
}
peer_out() {
    "$LOCK_POKE" "$DEV" "$INO" --reader 65535 >/dev/null 2>&1 || true
    ct_unbeat
    "$NODE_POKE" "$DEV" 1 0 aa 0 >/dev/null
    echo 0 >$P/lock_ignore_readers
}
teardown() {
    ct_umount "$MNT"
    ct_fsck "$DEV" >/dev/null 2>&1 && FSCK="$FSCK ok" || FSCK="$FSCK FAIL($1)"
}
FSCK=""

# ---- M, G: marked under the peer, given back after it leaves ----
setup g
rest() { echo "$(sumof "$F" 0 32)$(sumof "$F" 96 104)$(sumof "$F" 201 55)"; }
REST0="$(rest)"
peer_in
f0="$(counter free_data_blocks)"; m0="$(counter zscan_marks)"
p="$(punch "$F" 32 64)"
sync
M="punch=${p// /,} freed=$(($(counter free_data_blocks) - f0)) marks=$(($(counter zscan_marks) - m0)) flags=$(flags "$INO") map=$(zmap "$F" 32 64)"
log "M (punch under the peer): $M (the image in $NEXT extents)"
[ "$NEXT" -ge 128 ] || { fail "setup: the image is $NEXT extents, not fragmented -- this suite would not see a unit spanning extents"; ct_exit; }
peer_out
f0="$(counter free_data_blocks)"; d0="$(counter zscan_done)"; z0="$(counter zscan_freed_blocks)"
punch "$F" 200 1 >/dev/null # the trigger: no peer, the mark found
wait_count zscan_done "$d0" 30 && ok=done || ok=timeout
sync
REST1="$(rest)"
G="pass=$ok freed=$(($(counter free_data_blocks) - f0)) zfreed=$(($(counter zscan_freed_blocks) - z0)) flags=$(flags "$INO") map=$(zmap "$F" 32 64)"
log "G (the peer gone, the pass): $G"
teardown G
# the rest of the image, unchanged: compared to before the punches
RESTCMP="$([ "$REST0" = "$REST1" ] && echo same || echo changed)"

# ---- N: the control -- not marked, nothing given back ----
ct_param_set zscan_no_mark 1
setup n
peer_in
m0="$(counter zscan_marks)"
punch "$F" 32 64 >/dev/null
sync
NM="marks=$(($(counter zscan_marks) - m0)) flags=$(flags "$INO")"
ct_param_set zscan_no_mark 0
peer_out
f0="$(counter free_data_blocks)"; p0="$(counter zscan_passes)"
punch "$F" 200 1 >/dev/null
sleep 3
NM="$NM passes=$(($(counter zscan_passes) - p0)) freed=$(($(counter free_data_blocks) - f0))"
log "N control (zscan_no_mark): $NM"
teardown N

# ---- W: a write between the look and the punch ----
BLK="$(ct_tmp zscan-blk)" # one file: every ct_tmp call is a new one
# wround <tag> <skip_verify> -> RES
wround() {
    local f0 k0 d0 s0 pid
    setup "$1"
    peer_in
    punch "$F" 128 64 >/dev/null
    sync
    peer_out
    echo "$2" >$P/zscan_skip_verify
    echo 3000 >$P/zscan_stall_ms
    f0="$(counter free_data_blocks)"; k0="$(counter zscan_kept_blocks)"; d0="$(counter zscan_done)"; s0="$(counter zscan_passes)"
    punch "$F" 200 1 >/dev/null
    wait_count zscan_passes "$s0" 10 || true
    sleep 0.5 # the look is done; the pass sleeps before its punch
    head -c 4096 /dev/urandom >"$BLK"
    dd if="$BLK" of="$F" bs=4096 seek=130 count=1 oflag=direct conv=notrunc status=none
    [ "$(zmap "$F" 130 1)" = d ] || { fail "setup: the write to block 130 did not land"; ct_exit; }
    wait_count zscan_done "$d0" 30 || true
    echo 0 >$P/zscan_stall_ms
    echo 0 >$P/zscan_skip_verify
    RES="kept=$(($(counter zscan_kept_blocks) - k0)) freed=$(($(counter free_data_blocks) - f0)) blk130=$(zmap "$F" 130 1) want=$(cmp -s <(dd if="$F" bs=4096 skip=130 count=1 status=none) "$BLK" && echo same || echo lost)"
    teardown "W$1"
}
wround w 0
W="$RES"
log "W (a write in the gap): $W"
wround v 1
V="$RES"
log "W control (zscan_skip_verify): $V"

# ---- P: a peer arriving while the pass is held ----
setup p
peer_in
punch "$F" 32 64 >/dev/null
sync
peer_out
echo 3000 >$P/zscan_stall_ms
f0="$(counter free_data_blocks)"; st0="$(counter zscan_stopped)"; s0="$(counter zscan_passes)"
punch "$F" 200 1 >/dev/null
wait_count zscan_passes "$s0" 10 || true
sleep 0.5
peer_in
wait_count zscan_stopped "$st0" 30 && ok=stopped || ok=timeout
echo 0 >$P/zscan_stall_ms
sync
PR="pass=$ok freed=$(($(counter free_data_blocks) - f0)) flags=$(flags "$INO")"
peer_out
log "P (a peer arrives mid-pass): $PR"
teardown P

# ---- S: the scrub queues it for a file nobody has open ----
ct_param_set trim_quarantine_secs 1
ct_param_set scrub_interval_secs 2
ct_param_set scrub_gap_floor_secs 1
ct_param_set scrub_gap_secs 1
ct_param_set scrub 1
setup s
dd if=/dev/zero of="$F" bs=4096 seek=32 count=64 conv=notrunc,fsync status=none
sync
f0="$(counter free_data_blocks)"; d0="$(counter zscan_done)"
"$IPOKE" "$IMG" flags "$INO" $(( $(flags "$INO") | 0x20 )) >/dev/null
wait_count zscan_done "$d0" 60 && ok=done || ok=timeout
SR="pass=$ok freed=$(($(counter free_data_blocks) - f0)) flags=$(flags "$INO") map=$(zmap "$F" 32 64)"
log "S (the scrub's walk): $SR"
ct_param_set scrub 0
teardown S

Z64="$(printf 'z%.0s' $(seq 64))"
[ "$(get punch "$M")" = 0,0 ] && [ "$(get freed "$M")" = 0 ] && [ "$(get marks "$M")" = 1 ] &&
    [ $(($(get flags "$M") & 0x20)) != 0 ] && [ "$(get map "$M")" = "$Z64" ] &&
    pass "M: the punch under a peer zeroed in place, freed nothing, and marked the file" || fail "M: $M"
[ "$(get pass "$G")" = done ] && [ "$(get zfreed "$G")" = 64 ] && [ "$(get freed "$G")" -ge 64 ] &&
    [ $(($(get flags "$G") & 0x60)) = 0 ] && [ "$(get map "$G")" = "$Z64" ] &&
    pass "G: with the peer gone the pass gave the 64 zeroed blocks back and cleared the mark" || fail "G: $G"
[ "$RESTCMP" = same ] && pass "G: every other block unchanged" || fail "G: the rest of the image changed"
[ "$(get marks "$NM")" = 0 ] && [ "$(get passes "$NM")" = 0 ] && [ "$(get freed "$NM")" -lt 64 ] &&
    pass "N control: unmarked, the same trigger gives nothing back -- the mark is what drives it" || fail "N: $NM"
[ "$(get want "$W")" = same ] && [ "$(get kept "$W")" -ge 16 ] &&
    pass "W: a write landing between the look and the punch kept its block and the run" || fail "W: $W"
[ "$(get want "$V")" = lost ] && [ "$(get blk130 "$V")" = z ] &&
    pass "W control: without the re-read under the locks the same write is freed -- the gap is real" ||
    fail "W control: $V -- the stall did not put the write between the look and the punch"
[ "$(get pass "$PR")" = stopped ] && [ "$(get freed "$PR")" -lt 64 ] && [ $(($(get flags "$PR") & 0x60)) = $((0x20)) ] &&
    pass "P: a peer arriving mid-pass stopped it; nothing freed, the file owed again" || fail "P: $PR"
[ "$(get pass "$SR")" = done ] && [ "$(get freed "$SR")" -ge 64 ] && [ $(($(get flags "$SR") & 0x60)) = 0 ] &&
    [ "$(get map "$SR")" = "$Z64" ] &&
    pass "S: the scrub's walk queued the pass for a file nobody had open" || fail "S: $SR"
case "$FSCK" in *FAIL*) fail "fsck:$FSCK" ;; *) pass "fsck clean after every round" ;; esac
ct_exit
