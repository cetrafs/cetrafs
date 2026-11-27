#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a preallocation that finds a peer arrived during it answers EOPNOTSUPP, not ETXTBSY
#
# fallocate(ALLOCATE) refuses a file a peer has open, with EOPNOTSUPP:
# qemu and glibc read that as "not here" and write the zeros themselves,
# where ETXTBSY is a guest I/O error (tests/kernel/fallocate_foreign_open.sh).
# The check runs at the start; a peer that opens the file while the new
# map is built is caught by the recheck right before the publish -- and
# that one still returned ETXTBSY (audit 2026-11-22 N-274).
#
#   setup: the preallocation is paused before its recheck
#          (rebuild_stall_pre_ms), a peer's read presence and a live
#          registry row are planted meanwhile, and the kernel reports
#          the refusal;
#   1. fallocate returns EOPNOTSUPP;
#   2. no block was taken.
#
# DISCRIMINATION: falloc_foreign_etxtbsy=1 (the old answers) -- ETXTBSY.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
LOCK_POKE="$(ct_helper inode_lock_poke)"
NODE_POKE="$(ct_helper node_poke)"
for k in rebuild_stall_pre_ms falloc_foreign_etxtbsy lock_ignore_readers; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
DEV="$(ct_dev 560 falloclate)"
MNT="$(ct_mnt falloclate)"
ct_track mnt "$MNT"
ct_mkfs_small "$DEV" >/dev/null
ct_param_set lock_ignore_readers 1
ct_param_set rebuild_stall_pre_ms 0
ct_param_set falloc_foreign_etxtbsy 0
PD="$(basename "$DEV")"
free_blocks() { sed -n 's/^free_data_blocks: //p' "/proc/fs/cetrafs/$PD/info"; }

# <tag> <etxtbsy 0|1> -> RES
round() {
    local ino mark out f0 f1
    ct_mount "$DEV" "$MNT"
    rm -f "$MNT/image"
    dd if=/dev/zero of="$MNT/image" bs=4096 count=64 conv=fsync status=none
    ino="$(stat -c '%i' "$MNT/image")"
    sync
    f0="$(free_blocks)"
    echo "$2" >/sys/module/cetrafs/parameters/falloc_foreign_etxtbsy
    echo 3000 >/sys/module/cetrafs/parameters/rebuild_stall_pre_ms
    mark="$(dmesg_mark)"
    python3 -I - "$MNT/image" >"$TMPF" <<'PY' &
import ctypes, os, sys
libc = ctypes.CDLL("libc.so.6", use_errno=True)
f = os.open(sys.argv[1], os.O_RDWR)
r = libc.fallocate(f, 0x01, ctypes.c_long(64 * 4096), ctypes.c_long(64 * 4096))
e = ctypes.get_errno()
os.close(f)
print("%d %d" % (r, e))
sys.stdout.flush()
PY
    local pid=$!
    sleep 1
    # a peer opens it now: read presence in its record, a live row
    "$NODE_POKE" "$DEV" 1 1 aa "$(date +%s)" >/dev/null
    "$LOCK_POKE" "$DEV" "$ino" --reader 1 >/dev/null
    wait "$pid" || true
    out="$(cat "$TMPF")"
    echo 0 >/sys/module/cetrafs/parameters/rebuild_stall_pre_ms
    echo 0 >/sys/module/cetrafs/parameters/falloc_foreign_etxtbsy
    f1="$(free_blocks)"
    grep -q 'fallocate: ino=.* was opened on another node meanwhile' <<<"$(dmesg_since "$mark")" &&
        RES="late=yes" || RES="late=no"
    RES="$RES rc=${out% *} errno=${out#* } taken=$((f0 - f1))"
    ct_umount "$MNT"
    "$NODE_POKE" "$DEV" 1 0 aa 0 >/dev/null
    "$LOCK_POKE" "$DEV" "$ino" --reader 65535 >/dev/null 2>&1 || "$LOCK_POKE" "$DEV" "$ino" 65535 0 >/dev/null
}

TMPF="$(mktemp)"
ct_track file "$TMPF"
round f 0
F="$RES"
log "fixed: $F"
round c 1
C="$RES"
log "control (old answers): $C"
field() { tr ' ' '\n' <<<"$2" | sed -n "s/^$1=//p" | head -1; }
[ "$(field late "$F")" = yes ] && [ "$(field late "$C")" = yes ] ||
    { fail "setup: the recheck did not see the peer ($F / $C)"; ct_exit; }
pass "setup: the peer arrived during the preallocation, and its recheck saw it"
[ "$(field errno "$F")" = 95 ] && pass "1: fallocate returned EOPNOTSUPP ($F)" || fail "1: $F"
[ "$(field taken "$F")" -le 0 ] && pass "2: no block was taken ($F)" || fail "2: $F"
[ "$(field errno "$C")" = 26 ] && pass "control: the old answer was ETXTBSY ($C)" ||
    fail "control: $C -- the knob does not reach the late refusal"
ct_exit
