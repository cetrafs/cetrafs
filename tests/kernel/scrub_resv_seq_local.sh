#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# the scrub's verdict in one Block Group is not abandoned by reservations released in another
#
# A scrub verdict frees a block only if no reservation was released
# since its evidence was taken: a released run may have become data the
# evidence does not show (scrub_vs_released_run.sh). The count it asked
# was one for the whole node, so any release anywhere -- every close of a
# file that allocated, every re-pointed run -- abandoned every verdict,
# and on a host whose writers allocate all the time the scrub reclaimed
# nothing at all (audit 2026-11-22 N-149). A release can only hide a
# block inside its own run, so the count is now kept per bucket of the
# device's LBA space and a verdict asks only its group's buckets.
#
# 40 blocks leaked in Block Group 2; a writer allocating and closing
# small files in Block Group 0 for the whole window (each close releases
# its run); the scrub armed, its verdict held 1 s before the frees as a
# large volume's reference walk holds it. The 512 MiB groups are a power of two, so
# groups 0 and 2 never share a bucket.
#   fixed: the 40 blocks are reclaimed while the writer runs;
# DISCRIMINATION: resv_seq_global=1, the node-wide count: nothing is
# reclaimed in the window. Setup, both rounds: the writer released runs
# throughout (resv_releases moved), and the scrub completed cycles.
# ct-timeout: 600
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for p in resv_seq_global scrub_gap_floor_secs scrub_verdict_stall_ms; do
    [ -w "/sys/module/cetrafs/parameters/$p" ] || { skip "$p is missing"; ct_exit; }
done
LEAK="$(ct_helper data_leak_poke)"
STOP="$(ct_tmp)"
NLEAK=40
WIN=12

ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set trim_quarantine_secs 1 # else every claim holds the scrub off for 600 s
ct_param_set scrub_interval_secs 2  # scheduled at mount: set before it
ct_param_set scrub_gap_floor_secs 1
ct_param_set scrub_gap_secs 1
# The verdict-to-free window a large volume's reference walk takes (one
# uncached record read per allocated inode): on this small one it is
# milliseconds, and a release seldom lands in it.
ct_param_set scrub_verdict_stall_ms 1000

DEV="$(ct_loop "$(ct_image 1800 srsl)")"
MNT="$(ct_mnt srsl)"
ct_track mnt "$MNT"
ct_mkfs_small "$DEV" >/dev/null
P="$(basename "$DEV")"
g() { sed -n "s/^$1: //p" "/proc/fs/cetrafs/$P/info"; }

# <round> <global>: leak, mount, write in group 0 for WIN s with the
# scrub armed. Sets REC (blocks reclaimed), CYC (cycles), REL (releases).
round() {
    local r="$1" glob="$2" wpid r0 c0 l0 s0 i
    "$LEAK" "$DEV" 2 $((1000 + 1000 * r)) "$NLEAK" >/dev/null
    ct_mount "$DEV" "$MNT"
    require_cetrafs_mount "$MNT"
    mkdir -p "$MNT/w$r"
    ct_param_set resv_seq_global "$glob"
    rm -f "$STOP"
    (
        i=0
        while [ ! -e "$STOP" ]; do
            # Appends only: an overwrite truncates, and a free in flight
            # skips the whole scrub cycle (cetrafs_frees_quiet()); new
            # files run out of inodes. Each close releases its run.
            dd if=/dev/zero of="$MNT/w$r/f$((i % 64))" bs=64k count=1 oflag=append conv=notrunc,fsync \
                status=none 2>/dev/null || true
            i=$((i + 1))
            sleep 0.02
        done
    ) &
    wpid=$!
    sleep 1
    r0="$(g scrub_reclaimed)"
    c0="$(g scrub_cycles)"
    l0="$(g resv_releases)"
    s0="$(g scrub_inflight_skips)"
    ct_param_set scrub 1
    sleep "$WIN"
    ct_param_set scrub 0
    REC=$(($(g scrub_reclaimed) - r0))
    CYC=$(($(g scrub_cycles) - c0))
    REL=$(($(g resv_releases) - l0))
    SKIP=$(($(g scrub_inflight_skips) - s0))
    # Stopped between files, not killed: a kill leaves the dd it was
    # running holding the mount, and the umount below then fails busy.
    touch "$STOP"
    wait "$wpid" 2>/dev/null || true
    ct_param_set resv_seq_global 0
    ct_umount "$MNT"
}

setup_ok() {
    [ "$REL" -ge $((WIN * 5)) ] || { fail "setup ($1): the writer released only $REL runs in the window"; ct_exit; }
    [ "$CYC" -ge 2 ] || { fail "setup ($1): the scrub completed only $CYC cycle(s) ($SKIP skipped for frees in flight)"; ct_exit; }
}

round 0 1
setup_ok control
[ "$REC" -lt "$NLEAK" ] && pass "control: the node-wide count -- $REC of $NLEAK reclaimed under $REL releases elsewhere" ||
    fail "control: all $REC reclaimed with the node-wide count -- the round cannot see the fix"

round 1 0
setup_ok fixed
[ "$REC" -ge "$NLEAK" ] && pass "fixed: $REC blocks reclaimed in group 2 while $REL runs were released in group 0" ||
    fail "fixed: only $REC of $NLEAK reclaimed ($CYC cycles, $REL releases)"

OUT="$(ct_fsck "$DEV" 2>&1)" && pass "fsck clean" || fail "fsck: $(grep -m3 -E '^ERR' <<<"$OUT")"
ct_exit
