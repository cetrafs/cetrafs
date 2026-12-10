#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a ZERO_RANGE under nofilelock reads the file's record fresh once, not twice, and still sees a peer
#
# Every ZERO_RANGE expired the file's foreign-opener verdict (so the map
# it zeroes through is judged now, not a second ago), read the record
# forced-fresh to judge the peers, and then walked the extent map --
# whose trust check found the verdict expired and read the same record
# forced-fresh again. Two device round trips per call, under the
# image's exclusive locks, and qemu sends one per guest zero write.
# The peer check's read now refills the verdict
# (cetrafs_lock_foreign_user_settled_fill()).
#
# nofilelock, a file with an external extent leaf:
#  A. eight ZERO_RANGEs over written blocks: the peer check refilled the
#     verdict eight times and the walks read the record for it not at
#     all. CONTROL: settled_fill_off=1 -- a refill per call again.
#  C. a peer moved block 0 elsewhere and published its change stamp
#     (file_seq): the next ZERO_RANGE of block 0 zeroes the block the
#     peer's map names, not the one this node's cached leaf does.
#     CONTROL: settled_fill_no_stamp=1 -- the refill skips the stamp, the
#     cached leaf is used and the peer's block is left intact.
#  B. a peer in the file (node 1's presence bit, its row beating): the
#     walk reads the leaf fresh. No control knob makes the refill say
#     "absent" there; B is what fails if it ever does.
#  D. fsck is clean.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
# Its file spills to a leaf by interleaving its blocks with another
# file's; with data aligned to a minimum I/O size (CT_ALIGN) they pack
# back together and the file never spills.
ct_param_set alloc_align_blocks 1
command -v fallocate >/dev/null || { skip "no fallocate(1)"; ct_exit; }
P=/sys/module/cetrafs/parameters
for k in settled_fill_off settled_fill_no_stamp lock_ignore_readers; do
    [ -w "$P/$k" ] || { skip "$k is missing"; ct_exit; }
done
LPOKE="$(ct_helper inode_lock_poke)"
LEAF_POKE="$(ct_helper leaf_poke)"
EXTENT_POKE="$(ct_helper pending_poke)"
NODE_POKE="$(ct_helper node_poke)"
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set alloc_run_blocks 0 # one block at a time: the fillers fragment the file
ct_param_set settled_fill_off 0
ct_param_set settled_fill_no_stamp 0
ct_param_set lock_ignore_readers 0

IMG="$(ct_image 560 zr1)"
DEV="$(ct_loop "$IMG")"
MNT="$(ct_mnt zr1)"
[ "$(cat "/sys/block/$(basename "$(readlink -f "$DEV")")/queue/write_zeroes_max_bytes")" != 0 ] ||
    { skip "this loop device cannot zero in place (backing fs?)"; ct_exit; }
ct_mkfs_small "$DEV" >/dev/null
CT_MOUNT_OPTS=nofilelock ct_mount "$DEV" "$MNT"
require_cetrafs_mount "$MNT"
INFO="$(ct_procdir "$DEV")/info"
grep -q '^file_lock: off$' "$INFO" || { fail "setup: the mount is not nofilelock"; ct_exit; }
F="$MNT/img"
c() { sed -n "s/^$1: //p" "$INFO"; }
ERR="$(ct_tmp zr1err)"

# 64 blocks, a filler file grown between each pair: 64 extents, past the
# inline slots, so the map lives in a leaf block the walk reads
for i in $(seq 0 63); do
    head -c 4096 /dev/urandom | dd of="$F" bs=4096 seek="$i" count=1 conv=notrunc status=none
    printf x >>"$MNT/filler$((i % 8))"
    sync "$MNT/filler$((i % 8))"
done
sync "$F"
INO="$(stat -c %i "$F")"
SIZE="$(stat -c %s "$F")"

zero8() { # eight 32 KiB ZERO_RANGEs over the file's blocks
    local i
    for i in $(seq 0 7); do
        fallocate -z -n -o $((i * 8 * 4096)) -l $((8 * 4096)) "$F" 2>"$ERR" || { fail "ZERO_RANGE $i: $(cat "$ERR")"; return 1; }
    done
}

# ------------------------------------------------------------------- A
log "A: one record read per call"
T0="$(c tree_reads)"; V0="$(c verdict_fills)"; S0="$(c settled_fills)"
zero8
DT=$(($(c tree_reads) - T0)); DV=$(($(c verdict_fills) - V0)); DS=$(($(c settled_fills) - S0))
[ "$DT" -gt 0 ] || { fail "A setup: the calls walked no tree block ($DT) -- the file has no leaf"; ct_exit; }
[ "$DS" = 8 ] && [ "$DV" = 0 ] && pass "A: 8 calls, 8 refills by the peer check, 0 by the walks" ||
    fail "A: settled_fills +$DS, verdict_fills +$DV (want 8 and 0)"
ct_param_set settled_fill_off 1
V0="$(c verdict_fills)"
zero8
DV=$(($(c verdict_fills) - V0))
ct_param_set settled_fill_off 0
[ "$DV" -ge 8 ] && pass "A: CONTROL: settled_fill_off=1 -- the walks refill it again ($DV)" ||
    fail "A: CONTROL: settled_fill_off=1 gave $DV walk refills, want >= 8 -- A proves nothing"

# ------------------------------------------------------------------- C
log "C: a peer's change stamp is still seen"
# A peer moved block 0 of the file to another block (the donor's) and
# published its stamp. A ZERO_RANGE of block 0 must zero where the map
# NOW points -- the donor's block -- not where this node's cached leaf
# says. Read the donor block straight from the image: the zero lands
# there only through a fresh map. (Counting cold marks cannot tell: the
# same call's preallocation notes the stamp too, after the zeroing.)
read_phys() { # <phys> -> sha of that block on the image
    dd if="$IMG" bs=4096 skip="$1" count=1 iflag=direct status=none | sha256sum | cut -c1-16
}
ZSUM="$(head -c 4096 /dev/zero | sha256sum | cut -c1-16)"
# Through ONE fd held across the peer's change, as qemu holds its image:
# a new open re-reads the record and drops the cached map by itself
# (cetrafs_lock_open()), which would decide C before the zero is asked.
HELD="$(ct_tmp zr1held)"
READY="$(ct_tmp zr1ready)"; GO="$(ct_tmp zr1go)"; OUT1="$(ct_tmp zr1out)"
cat >"$HELD" <<'PY2'
import ctypes, os, sys, time
libc = ctypes.CDLL("libc.so.6", use_errno=True)
f = os.open(sys.argv[1], os.O_RDWR)
def zero(blk):  # FALLOC_FL_ZERO_RANGE | FALLOC_FL_KEEP_SIZE
    if libc.fallocate(f, 0x10 | 0x01, ctypes.c_long(blk * 4096), ctypes.c_long(4096)):
        print("ZERO errno %d" % ctypes.get_errno(), flush=True); sys.exit(1)
zero(32)  # warm this node's cached leaf and verdict
open(sys.argv[2], "w").close()
while not os.path.exists(sys.argv[3]):
    time.sleep(0.05)
zero(0)
print("done", flush=True)
PY2
stamp_case() { # <donor> <settled_fill_no_stamp> -> "zeroed" or "intact" for the donor's block
    local dp ent p0 r ready go out pid i
    dp="$("$EXTENT_POKE" "$IMG" extent "$(stat -c %i "$MNT/$1")" | cut -d' ' -f1)"
    ct_umount "$MNT"
    CT_MOUNT_OPTS=nofilelock ct_mount "$DEV" "$MNT"
    INFO="$(ct_procdir "$DEV")/info"
    read -r ent p0 <<<"$("$LEAF_POKE" "$IMG" show "$INO" | awk '$3 == "block=0" { split($4, a, "="); print $2, a[2] }')"
    [ -n "$p0" ] || { echo "NOLEAF"; return; }
    [ "$(read_phys "$dp")" != "$ZSUM" ] || { echo "DONORZERO"; return; }
    ready="$READY"; go="$GO"; out="$OUT1"
    rm -f "$ready" "$go"
    python3 -I "$HELD" "$F" "$ready" "$go" >"$out" 2>&1 &
    pid=$!
    for i in $(seq 1 100); do [ -e "$ready" ] && break; sleep 0.1; done
    [ -e "$ready" ] || { kill "$pid" 2>/dev/null; echo "WARM $(cat "$out")"; return; }
    # the knob only now: without the stamp check from the mount on, the
    # tree is never trusted at all and the control would pass for that
    echo "$2" >$P/settled_fill_no_stamp
    "$LEAF_POKE" "$IMG" setphys "$INO" "$ent" "$dp" >/dev/null
    "$LPOKE" "$IMG" --peer-size "$INO" "$SIZE" 1 >/dev/null
    : >"$go"
    wait "$pid" || true
    echo 0 >$P/settled_fill_no_stamp
    if [ "$(cat "$out")" != done ]; then
        r="HELD $(cat "$out")"
    elif [ "$(read_phys "$dp")" = "$ZSUM" ]; then
        r=zeroed
    else
        r=intact
    fi
    ct_umount "$MNT"
    "$LEAF_POKE" "$IMG" setphys "$INO" "$ent" "$p0" >/dev/null # the file's own block back, for fsck
    CT_MOUNT_OPTS=nofilelock ct_mount "$DEV" "$MNT"
    INFO="$(ct_procdir "$DEV")/info"
    echo "$r"
}
for d in donor1 donor2; do
    head -c 4096 /dev/urandom | dd of="$MNT/$d" bs=4096 count=1 conv=fsync status=none
done
R="$(stamp_case donor1 0)"
[ "$R" = zeroed ] && pass "C: the ZERO_RANGE zeroed the block the peer's map names" ||
    fail "C: $R -- the ZERO_RANGE went through this node's stale leaf"
R="$(stamp_case donor2 1)"
[ "$R" = intact ] && pass "C: CONTROL: settled_fill_no_stamp=1 -- the stale leaf is used, so C is the refill's stamp check" ||
    fail "C: CONTROL: $R without the stamp check -- C proves nothing"

# ------------------------------------------------------------------- B
log "B: a peer in the file"
ct_umount "$MNT"
"$LPOKE" "$IMG" "$INO" --reader 1 >/dev/null
CT_MOUNT_OPTS=nofilelock ct_mount "$DEV" "$MNT"
INFO="$(ct_procdir "$DEV")/info"
"$NODE_POKE" "$DEV" 1 1 aa "$(date +%s)" >/dev/null
ct_beat_row "$DEV" 1
echo 1 >$P/lock_ignore_readers # this node's own open past the reader is the access rule's
R0="$(c tree_reads_fresh)"
fallocate -z -n -o 0 -l $((8 * 4096)) "$F" 2>"$ERR" || fail "B: ZERO_RANGE: $(cat "$ERR")"
DR=$(($(c tree_reads_fresh) - R0))
echo 0 >$P/lock_ignore_readers
ct_unbeat
[ "$DR" -gt 0 ] && pass "B: with a peer in the file the walk read the leaf fresh ($DR)" ||
    fail "B: with a peer in the file the walk trusted its cache"
ct_umount "$MNT"
"$LPOKE" "$IMG" "$INO" --unreader 1 >/dev/null
"$NODE_POKE" "$DEV" 1 0 aa 0 >/dev/null

# ------------------------------------------------------------------- D
OUT="$(ct_fsck "$DEV" 2>&1)" && pass "D: fsck clean" || fail "D: fsck: $(grep -m3 -E '^ERR' <<<"$OUT")"
ct_exit
