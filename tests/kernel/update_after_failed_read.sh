#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# an update never publishes the bytes a failed re-read left
#
# A thread holding a block it read can lose the buffer's uptodate bit to
# a forced-fresh reader, which clears it and re-reads into the same
# memory. When that read fails, the bytes are whatever the failed I/O
# left -- and a partial update (a dirent added, a bit set) restamped and
# published them as the bytes it did not touch: a valid checksum over an
# image nobody wrote (audit 2026-11-22 N-137). An update now re-reads a
# buffer it finds cleared; when that fails too, nothing is published and
# the mount stops.
#
# The failed concurrent read is injected (begin_update_torn_lba): the
# next update of the directory's dirent block finds it cleared and
# overwritten. The rig cannot make a real read fail part-way, so the
# injection is the failure mode, applied where the update begins.
#   control  begin_update_trust_cleared=1 (the old begin): the create
#            publishes the overwritten block; fsck finds the directory
#            damaged and the names are gone;
#   fixed    the create re-reads the block and adds its name to the
#            real one: every name is there, fsck clean;
#   reread   the re-read fails too (begin_update_reread_fail): nothing
#            is published, the mount stops, the device keeps every name.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in begin_update_torn_lba begin_update_reread_fail begin_update_trust_cleared; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
MNT="$(ct_mnt uafr)"
ct_track mnt "$MNT"
NAMES=40
export CETRAFS_PEER_PROBE_SECS=1
compress_timing

# <tag> <trust 0|1> <reread_fail 0|1> -> NAMES_AFTER FSCK_ERR STOPPED
round() {
    local img dev blk out rc i mark
    img="$(ct_image 560 "uafr$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs_small "$dev" >/dev/null
    ct_mount "$dev" "$MNT"
    mkdir "$MNT/D"
    for i in $(seq -w 1 "$NAMES"); do : >"$MNT/D/name$i"; done
    : >"$MNT/D/zzuafrmarker"
    sync
    # The dirent block: the last block holding the marker name (the
    # journal can hold an image too; the data regions come last).
    blk="$(python3 -I - "$img" <<'PY'
import sys
hits = []
with open(sys.argv[1], "rb") as f:
    n = 0
    while True:
        b = f.read(4096)
        if not b:
            break
        if b"zzuafrmarker" in b:
            hits.append(n)
        n += 1
print(max(hits) if hits else "")
PY
)"
    [ -n "$blk" ] || { fail "setup $1: the dirent block was not found"; ct_exit; }
    ct_param_set begin_update_trust_cleared "$2"
    ct_param_set begin_update_reread_fail "$3"
    mark="$(dmesg_mark)"
    ct_param_set begin_update_torn_lba "$blk"
    : >"$MNT/D/added" 2>/dev/null || true
    [ "$(cat /sys/module/cetrafs/parameters/begin_update_torn_lba)" = 0 ] ||
        { fail "setup $1: the create never updated block $blk -- the round measures nothing"; ct_exit; }
    ct_param_set begin_update_torn_lba 0
    ct_param_set begin_update_reread_fail 0
    ct_param_set begin_update_trust_cleared 0
    sync 2>/dev/null || true
    STOPPED=0
    dmesg_since "$mark" | grep -q "not published" && STOPPED=1
    ct_umount "$MNT" 2>/dev/null || umount -l "$MNT" 2>/dev/null || true
    out="$(ct_fsck "$dev" 2>&1)" && rc=0 || rc=$?
    FSCK_ERR="$(grep -m2 '^ERR' <<<"$out" | tr '\n' ' ' || true)"
    [ "$rc" = 0 ] || [ -n "$FSCK_ERR" ] || FSCK_ERR="exit $rc"
    [ "$rc" = 0 ] && FSCK_ERR=""
    NAMES_AFTER=0
    if ct_mount "$dev" "$MNT" 2>/dev/null; then
        NAMES_AFTER="$(ls "$MNT/D" 2>/dev/null | grep -c '^name' || true)"
        ct_umount "$MNT"
    fi
    losetup -d "$dev" 2>/dev/null || true
    rm -f "$img"
}

log "control: the old begin publishes the bytes the failed read left"
round ctl 1 0
[ -n "$FSCK_ERR" ] || [ "$NAMES_AFTER" -lt "$NAMES" ] &&
    pass "control: the directory is damaged ($NAMES_AFTER/$NAMES names; ${FSCK_ERR:-fsck clean})" ||
    fail "control: the old begin left the directory whole -- the round cannot see the fault"

log "fixed: the update re-reads the block it found cleared"
round fix 0 0
[ "$NAMES_AFTER" = "$NAMES" ] && pass "fixed: all $NAMES names are there" ||
    fail "fixed: $NAMES_AFTER of $NAMES names are left"
[ -z "$FSCK_ERR" ] && pass "fixed: fsck clean" || fail "fixed: fsck: $FSCK_ERR"
[ "$STOPPED" = 0 ] && pass "fixed: the mount kept going" || fail "fixed: the mount stopped over a re-read that worked"

log "reread: the update's own re-read fails"
round rrf 0 1
[ "$STOPPED" = 1 ] && pass "reread: nothing published, the mount stopped" ||
    fail "reread: no refusal was logged"
[ "$NAMES_AFTER" = "$NAMES" ] && pass "reread: the device kept all $NAMES names" ||
    fail "reread: $NAMES_AFTER of $NAMES names are left"
[ -z "$FSCK_ERR" ] && pass "reread: fsck clean" || fail "reread: fsck: $FSCK_ERR"
ct_exit
