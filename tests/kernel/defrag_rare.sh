#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# background defrag is off by default, and when on it is rare: large, badly fragmented files, once per interval
#
# The janitor used to be on by default and to queue any file of 4+
# extents at every close. Under a guest database's load in the default
# lock mode it copied the image the VM was still filling, and the load
# took more than twice as long. It is now off unless auto_defrag=1, and
# when on a file qualifies only when it is LARGE (auto_defrag_min_mib),
# has many extents (auto_defrag_min_extents), they are SMALL on average
# (auto_defrag_max_avg_kib), and no pass on it ended within
# auto_defrag_interval_secs (cetrafs_defrag_consider()).
#
#  1. the gates' defaults read back (1024 MiB, 1024 extents, 1024 KiB,
#     3600 s), and controls says the janitor is not active while
#     auto_defrag=0, active once it is 1, and not active on a mount
#     switched off.
#  2. with auto_defrag=1 and the default gates, a small fragmented file
#     (16 one-block extents) is not moved at its close.
#     CONTROL: the old gates (ct_janitor_old_gates) move the same file
#     at its next close -- so 2 is the gates, not a file the mover
#     would have refused.
#  3. the average gate alone: a 32 MiB file in 16 extents of 2 MiB
#     (average 2048 KiB) is not moved with max_avg_kib=1024.
#     CONTROL: max_avg_kib=0 moves it.
#  4. the interval: with interval_secs=3600 a file is moved once,
#     rebuilt fragmented (truncated to 0, same inode), and NOT moved
#     again at its next close.
#     CONTROL: interval_secs=0 on a second file moves it both times.
#  5. fsck is clean.
#
# Not observable here: the module's load-time default of auto_defrag
# (the harness writes it to 0 before every suite); 1 asserts what a
# mount reports while it is 0.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
P=/sys/module/cetrafs/parameters
for k in auto_defrag_min_mib auto_defrag_max_avg_kib auto_defrag_interval_secs; do
    [ -w "$P/$k" ] || { skip "$k is missing"; ct_exit; }
done
# Fragmentation is the setup: one block at a time, or a sequential write
# lands as one extent (defrag_auto.sh).
ct_param_set alloc_run_blocks 0
# Its fragmented files are built by interleaving one-block writes with
# another file's; data aligned to a minimum I/O size packs them back
# together (CT_ALIGN), so the setup could not arrange what it needs.
ct_param_set alloc_align_blocks 1
ct_param_set auto_defrag 0

DEV="$(ct_dev 560 drare)"
MNT="$(ct_mnt drare)"
ct_mkfs_small "$DEV" >/dev/null
ct_mount "$DEV" "$MNT"
require_cetrafs_mount "$MNT"
PROC="$(ct_procdir "$DEV")"
CTL="$PROC/controls"
BLK="$(ct_tmp drareblk)"

passes() { awk '$1 == "defrag_passes:" { print $2 }' "$PROC/info"; }
extents() { # FIEMAP extent count
    python3 -I - "$1" <<'PY'
import fcntl, struct, sys
req = bytearray(struct.pack("=QQIIII", 0, (1 << 64) - 1, 0, 0, 0, 0))
with open(sys.argv[1], "rb") as f:
    fcntl.ioctl(f, 0xC020660B, req, True)
print(struct.unpack_from("=I", req, 20)[0])
PY
}
# <file> <first chunk> <count> <chunk blocks>: append <count> chunks of
# <chunk blocks> each, a one-block filler file grown between them
FILLN=0
frag_append() {
    local i
    for i in $(seq "$2" $(($2 + $3 - 1))); do
        dd if=/dev/urandom of="$BLK" bs=4096 count="$4" status=none
        dd if="$BLK" of="$1" bs=4096 seek=$((i * $4)) count="$4" conv=notrunc,fsync status=none
        FILLN=$((FILLN + 1)) # a NEW filler each time: growing an old one by a byte allocates nothing
        printf x >"$MNT/filler-$(basename "$1")-$FILLN"
        sync "$MNT/filler-$(basename "$1")-$FILLN"
    done
}
# <file> <passes before>: wait up to 10 s for a pass to end on it; prints
# its extent count after
moved_wait() {
    local _
    for _ in $(seq 1 40); do
        [ "$(passes)" -gt "$2" ] && [ "$(extents "$1")" = 1 ] && break
        sleep 0.25
    done
    extents "$1"
}
# give a queued pass time to happen, so "nothing
# happened" means the gate, not a slow worker
quiet_wait() { sleep 3; }

# ------------------------------------------------------------------- 1
log "1: defaults and the active line"
[ "$(cat $P/auto_defrag_min_mib)" = 1024 ] && [ "$(cat $P/auto_defrag_min_extents)" = 1024 ] &&
    [ "$(cat $P/auto_defrag_max_avg_kib)" = 1024 ] && [ "$(cat $P/auto_defrag_interval_secs)" = 3600 ] &&
    pass "1: the gates default to 1024 MiB, 1024 extents, 1024 KiB average, 3600 s" ||
    fail "1: gates read $(cat $P/auto_defrag_min_mib) MiB, $(cat $P/auto_defrag_min_extents) extents, $(cat $P/auto_defrag_max_avg_kib) KiB, $(cat $P/auto_defrag_interval_secs) s"
A="$(sed -n 's/^defrag_auto_active: //p' "$CTL")"
[ "$A" = "no (module parameter auto_defrag=0)" ] && pass "1: controls: not active while auto_defrag=0" ||
    fail "1: defrag_auto_active reads '$A' with auto_defrag=0"
ct_param_set auto_defrag 1
A="$(sed -n 's/^defrag_auto_active: //p' "$CTL")"
[ "$A" = yes ] && pass "1: controls: active with auto_defrag=1" || fail "1: defrag_auto_active reads '$A' with auto_defrag=1"
echo "defrag_auto_enabled off" >"$CTL"
A="$(sed -n 's/^defrag_auto_active: //p' "$CTL")"
[ "$A" = "no (switched off here)" ] && pass "1: controls: not active on a mount switched off" ||
    fail "1: defrag_auto_active reads '$A' switched off here"
echo "defrag_auto_enabled on" >"$CTL"
ct_param_set auto_defrag 0

# ------------------------------------------------------------------- 2
log "2: a small fragmented file, default gates"
frag_append "$MNT/small" 0 16 1
[ "$(extents "$MNT/small")" -ge 16 ] || { fail "2 setup: small has $(extents "$MNT/small") extents, want 16"; ct_exit; }
ct_param_set auto_defrag 1
P0="$(passes)"
: >>"$MNT/small"
quiet_wait
[ "$(passes)" = "$P0" ] && [ "$(extents "$MNT/small")" -ge 16 ] &&
    pass "2: a 64 KiB file in 16 extents is not moved" ||
    fail "2: moved under the default gates: passes $P0 -> $(passes), $(extents "$MNT/small") extents"
ct_janitor_old_gates
P0="$(passes)"
: >>"$MNT/small"
N="$(moved_wait "$MNT/small" "$P0")"
[ "$N" = 1 ] && pass "2: CONTROL: the old gates move the same file to 1 extent" ||
    fail "2: CONTROL: the old gates left $N extents (passes $P0 -> $(passes)) -- 2 proves nothing"

# ------------------------------------------------------------------- 3
log "3: the average gate alone"
ct_param_set auto_defrag 0
frag_append "$MNT/coarse" 0 16 512
[ "$(extents "$MNT/coarse")" -ge 16 ] || { fail "3 setup: coarse has $(extents "$MNT/coarse") extents, want 16"; ct_exit; }
ct_param_set auto_defrag_max_avg_kib 1024
ct_param_set auto_defrag 1
P0="$(passes)"
: >>"$MNT/coarse"
quiet_wait
[ "$(passes)" = "$P0" ] && [ "$(extents "$MNT/coarse")" -ge 16 ] &&
    pass "3: 32 MiB in 2 MiB extents is not moved (max_avg_kib=1024)" ||
    fail "3: moved past the average gate: passes $P0 -> $(passes), $(extents "$MNT/coarse") extents"
ct_param_set auto_defrag_max_avg_kib 0
P0="$(passes)"
: >>"$MNT/coarse"
N="$(moved_wait "$MNT/coarse" "$P0")"
[ "$N" = 1 ] && pass "3: CONTROL: max_avg_kib=0 moves it to 1 extent" ||
    fail "3: CONTROL: max_avg_kib=0 left $N extents (passes $P0 -> $(passes))"

# ------------------------------------------------------------------- 4
log "4: once per interval"
interval_case() { # <file> <interval>: prints the extent count after the second chance
    ct_param_set auto_defrag 0
    frag_append "$1" 0 16 1
    ct_param_set auto_defrag_interval_secs "$2"
    ct_param_set auto_defrag 1
    local p0
    p0="$(passes)"
    : >>"$1"
    [ "$(moved_wait "$1" "$p0")" = 1 ] || { echo "FIRST $(extents "$1")"; return; }
    # Appending would land right after the moved run: start the file
    # over instead -- the same inode, so the same per-file interval.
    ct_param_set auto_defrag 0
    truncate -s 0 "$1"
    sync "$1"
    frag_append "$1" 0 16 1
    [ "$(extents "$1")" -ge 16 ] || { echo "REFRAG $(extents "$1")"; return; }
    ct_param_set auto_defrag 1
    p0="$(passes)"
    : >>"$1"
    if [ "$2" = 0 ]; then moved_wait "$1" "$p0"; else quiet_wait; extents "$1"; fi
}
R="$(interval_case "$MNT/hourly" 3600)"
case "$R" in
FIRST* | REFRAG*) fail "4 setup: $R" ;;
*) [ "$R" -ge 16 ] && pass "4: interval 3600: moved once, then left fragmented ($R extents)" ||
    fail "4: interval 3600: moved again ($R extents)" ;;
esac
R="$(interval_case "$MNT/often" 0)"
[ "$R" = 1 ] && pass "4: CONTROL: interval 0 moves the same sequence twice" ||
    fail "4: CONTROL: interval 0 left $R after the second chance -- 4 proves nothing"
ct_param_set auto_defrag 0

# ------------------------------------------------------------------- 5
ct_umount "$MNT"
OUT="$(ct_fsck "$DEV" 2>&1)" && pass "5: fsck clean" || fail "5: fsck: $(grep -m3 -E '^ERR' <<<"$OUT")"
ct_exit
