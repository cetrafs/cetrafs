#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a new allocation takes a free Block Group before a group's leftover crumbs
#
# The allocator stays on the Block Group it is filling (best-fit, then the
# cursor) until that group's count reads zero. Once the group holds no
# free run of CETRAFS_ALLOC_CRUMB blocks, every allocation that has to
# start somewhere new landed in a crumb a few blocks long, and the run it
# then claimed after it got nothing: an extent per crumb. Measured on a VM
# image rebuilt by a database load: 1,477 of 2,514 new allocations got 1-4
# blocks for 60-84-block writes, and the zeroed-range path the same, while
# the node owned 34 groups 72% full and the volume was 4% used. A group
# found holding only crumbs is now passed over while anything else has
# room, a free group claimed first (cetrafs_alloc_pick_bg()).
#
# One node, one Zone Group, 512 MiB groups: the first group filled by a
# preallocated file, then one block in every eight punched out of it --
# 64 MiB free, all single blocks, under the old allocator, so that group
# is still the one being filled.
#   1. a 16 MiB O_DIRECT write extending a new file ends in a few extents
#      (a free group claimed), and reads back after a remount;
#   2. a fill to ENOSPC afterwards still takes the crumbs: what is left
#      free is under 4 MiB, of the 64 MiB the punch freed; fsck clean.
#
# DISCRIMINATION: alloc_crumbs_first=1 (the crumbs first, as before) ->
# 1 fails, the write lands one extent per crumb.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
P=/sys/module/cetrafs/parameters
for k in alloc_crumbs_first prezero_units; do
    [ -w "$P/$k" ] || { skip "$k is missing"; ct_exit; }
done
MNT="$(ct_mnt asc)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set prezero_units 0
ct_param_set alloc_crumbs_first 0
BGPOKE="$(ct_helper bg_poke)"

DRV="$(ct_tmp asc-drv)"
cat >"$DRV" <<'PY'
import os, sys, mmap, ctypes
op, path = sys.argv[1], sys.argv[2]
B = 4096
def stamp(i): return (b"ASC%08d" % i) * 372 + b"\0" * 4
if op == "punch":                  # one block in every eight
    libc = ctypes.CDLL(None, use_errno=True)
    libc.fallocate.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_long, ctypes.c_long]
    f = os.open(path, os.O_RDWR)
    n = os.fstat(f).st_size // B
    done = 0
    for b in range(0, n, 8):
        if libc.fallocate(f, 3, b * B, B):  # PUNCH_HOLE | KEEP_SIZE
            sys.exit("punch %d: errno %d" % (b, ctypes.get_errno()))
        done += 1
    os.close(f)
    print("punched=%d" % done)
elif op == "write":                # 16 MiB, 1 MiB O_DIRECT writes past EOF
    f = os.open(path, os.O_RDWR | os.O_CREAT | os.O_DIRECT, 0o644)
    buf = mmap.mmap(-1, 256 * B)
    for w in range(16):
        buf.seek(0)
        for i in range(256):
            buf.write(stamp(w * 256 + i))
        os.pwritev(f, [buf], w * 256 * B)
    os.fsync(f); os.close(f)
    print("written=4096")
else:                              # verify
    bad = 0
    with open(path, "rb") as f:
        for i in range(4096):
            if f.read(B) != stamp(i):
                bad += 1
    print("bad=%d" % bad)
PY

get() { sed -n "s/.*\b$1=\([0-9]*\).*/\1/p" <<<"$2"; }

# <tag> <crumbs_first 0|1> -> "punched= extents= bad= left_kib= fsck="
round() {
    local img dev bg0 out ext bad left fsck=0
    img="$(ct_big_image 1200 "asc$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs "$dev" -z 1 -b 512 -J 0 -N 1024 -f >/dev/null
    bg0="$("$BGPOKE" "$img" 0 --dump | sed -n 's/.*free_data_blocks=\([0-9]*\).*/\1/p')"
    ct_mount "$dev" "$MNT"
    # The setup as a node running the old allocator built it: a group of
    # crumbs, still the one being filled. (The new one, as soon as the
    # punch's own tree blocks find only crumbs left, moves them on to the
    # next group -- which is the point, but leaves nothing to test.)
    echo 1 >$P/alloc_crumbs_first
    fallocate -l $(((bg0 - 256) * 4096)) "$MNT/pad"
    out="$(python3 -I "$DRV" punch "$MNT/pad")"
    sync
    echo "$2" >$P/alloc_crumbs_first
    out="$out $(python3 -I "$DRV" write "$MNT/w")"
    echo 0 >$P/alloc_crumbs_first
    ext="$(filefrag "$MNT/w" | awk '{print $(NF-2)}')"
    ct_umount "$MNT"
    ct_mount "$dev" "$MNT"
    bad="$(python3 -I "$DRV" verify "$MNT/w")"
    # The rest of the volume, to ENOSPC: the crumbs must be taken too.
    dd if=/dev/zero of="$MNT/fill" bs=1M conv=fsync status=none 2>/dev/null || true
    sync
    left=$(($(stat -f -c '%a * %S / 1024' "$MNT")))
    ct_umount "$MNT"
    ct_fsck "$dev" >/dev/null 2>&1 && fsck=1
    echo "$out extents=$ext $bad left_kib=$left fsck=$fsck"
}

R="$(round n 0)"
log "crumbs passed over: $R"
[ "$(get punched "$R")" -gt 10000 ] && [ "$(get written "$R")" = 4096 ] ||
    { fail "setup: the punch or the write did not happen ($R)"; ct_exit; }
[ "$(get extents "$R")" -le 8 ] &&
    pass "1: a 16 MiB write next to a group of crumbs took $(get extents "$R") extent(s)" ||
    fail "1: the write landed in the crumbs ($R)"
[ "$(get bad "$R")" = 0 ] && pass "1: it reads back after a remount" || fail "1: read-back ($R)"
[ "$(get left_kib "$R")" -lt 4096 ] && [ "$(get fsck "$R")" = 1 ] &&
    pass "2: a fill to ENOSPC still took the crumbs ($(get left_kib "$R") KiB left), fsck clean" ||
    fail "2: $R"

C="$(round c 1)"
log "control (crumbs first): $C"
[ "$(get extents "$C")" -gt 100 ] &&
    pass "control: crumbs first left the write in $(get extents "$C") extents -- 1 can fail" ||
    fail "control: crumbs first did not fragment the write -- 1 cannot fail ($C)"
ct_exit
