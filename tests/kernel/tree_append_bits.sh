#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a write into a hole of a regular file does not flush the allocation bitmaps
#
# Every edit of an extent-tree block flushed the allocation bitmaps
# first (rule 8: the leaf must never reach the device ahead of the bit
# for a block it names). A regular file's edits are held back to its
# boundary, whose batch flushes the bits first, and writeback never
# writes them (leaf_before_bitmap.sh) -- so for a regular file that flush
# bought nothing, and on a sparse image it was a fence read, a bitmap
# write and a cache flush on nearly every write. Now only an edit that is
# not held back (a directory's, or a regular file's the hold declined)
# flushes the bits, at its own write (file.c cetrafs_tree_bits_before_edit()).
#
#   A spilled sparse file, kept open: 64 O_DIRECT 4 KiB writes into
#   separate holes, no sync -- 64 new extents in an external leaf, and
#   no bitmap flush among them.
#   The same with the hold declined (leaf_defer_off=1): each edit is
#   journaled at once, so the bits must be flushed at it -- the fallback
#   in cetrafs_tree_hold_back().
#   SETUP: the file is spilled and the 64 writes each mapped a new block.
#
# DISCRIMINATION: tree_bits_eager=1 (every tree edit flushes the bits, as
# before): a bitmap flush for most of the writes.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in tree_bits_eager leaf_defer_off; do
    [ -w /sys/module/cetrafs/parameters/$k ] || { skip "$k is missing"; ct_exit; }
done
LEAF_POKE="$(ct_helper leaf_poke)"
MNT="$(ct_mnt tab)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set alloc_run_blocks 0
ct_param_set tree_bits_eager 0
ct_param_set leaf_defer_off 0
P=/sys/module/cetrafs/parameters
N=64

# <eager 0|1> [declined 0|1] -> "spilled=<leaf> maps=<n> gate=<n> bflush=<n>"
round() {
    local dev back proc out
    dev="$(ct_dev 560 "tab$1${2:-0}")"
    back="$(losetup -l -n -O BACK-FILE "$dev")"
    ct_mkfs_small "$dev" >/dev/null
    ct_mount "$dev" "$MNT"
    proc="$(ct_procdir "$dev")"
    echo "$1" >$P/tree_bits_eager
    echo "${2:-0}" >$P/leaf_defer_off
    out="$(python3 -I - "$MNT/f" "$proc/info" "$N" <<'PY'
import os, sys, mmap
f, info, n = sys.argv[1], sys.argv[2], int(sys.argv[3])
def counters():
    c = {}
    for line in open(info):
        k, _, v = line.partition(": ")
        if v.strip().isdigit():
            c[k] = int(v)
    return c
fd = os.open(f, os.O_CREAT | os.O_RDWR | os.O_DIRECT, 0o644)
os.ftruncate(fd, (2 * n + 64) * 4096)
b = mmap.mmap(-1, 4096); b.write(b"\x5a" * 4096)
for i in range(8):  # spill the tree past its inline extents first
    os.pwrite(fd, b, (2 * i) * 4096)
os.fsync(fd)
c0 = counters()
for i in range(n):  # one new extent each: a hole between every two
    os.pwrite(fd, b, (16 + 2 * i) * 4096)
c1 = counters()
os.fsync(fd)
os.close(fd)
d = lambda k: c1.get(k, 0) - c0.get(k, 0)
print("maps=%d gate=%d bflush=%d" % (d("map_calls"), d("bmap_gate_entries"), d("flushes_bitmaps")))
sys.stdout.flush()
PY
)" || out="python-failed"
    echo 0 >$P/tree_bits_eager
    echo 0 >$P/leaf_defer_off
    sync
    out="spilled=$("$LEAF_POKE" "$back" leaf "$(stat -c %i "$MNT/f")" 2>/dev/null || echo 0) $out"
    ct_umount "$MNT"
    echo "$out"
}
get() { sed -n "s/.*$1=\([0-9]*\).*/\1/p" <<<"$2"; }

R="$(round 0)"
log "fixed: $R"
C="$(round 1)"
log "control (eager): $C"
J="$(round 0 1)"
log "hold declined: $J"
for x in "$R" "$C" "$J"; do
    [ "$(get spilled "$x")" -gt 0 ] 2>/dev/null && [ "$(get maps "$x")" -ge $N ] || {
        fail "setup: the file did not spill, or the $N writes did not map new blocks ($x)"
        ct_exit
    }
done
[ "$(get bflush "$R")" -eq 0 ] && [ "$(get gate "$R")" -eq 0 ] &&
    pass "$N writes into holes of an open spilled file flushed no bitmaps" ||
    fail "writes into holes flushed the bitmaps: $R"
[ "$(get bflush "$C")" -ge $((N / 2)) ] &&
    pass "control: with every tree edit flushing first, $(get bflush "$C") bitmap flushes for $N writes -- the suite discriminates" ||
    fail "control: only $(get bflush "$C") bitmap flushes for $N writes with tree_bits_eager=1 ($C)"
[ "$(get bflush "$J")" -ge $((N / 2)) ] &&
    pass "an edit journaled at once flushes the bits first ($(get bflush "$J") flushes for $N writes)" ||
    fail "edits journaled at once (hold declined) did not flush the bits first: $J"
ct_exit
