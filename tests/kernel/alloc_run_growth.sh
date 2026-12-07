#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a streaming file's speculative runs grow, so two files streaming together stay in long extents
#
# The extent tree is never edited while an allocation bit is only in
# cache (cetrafs_tree_append()), so every speculative run costs one
# synchronous bitmap write before the first block of it is mapped. At a
# fixed 256-block run that is one per MiB of a growing file: measured on
# a real LUN, a 4 GiB stream into an open spilled file went from 90-92
# to 83-86 MB/s. A file that streams through whole runs now gets each
# next one twice as long, up to alloc_run_max_blocks (16 MiB), and the
# same stream measured 90-91 MB/s. Small files stay at the base run.
#
# That bitmap write is gone since a regular file's tree edit stopped
# flushing the bitmaps (its bits reach the device once, at the file's
# boundary), so counting device writes with the file open now reads 0
# either way and tells nothing. What the growth still decides is how
# far a streaming file runs on the device before another file's
# allocation lands next to it: two files written 1 MiB at a time in turn
# alternate on the device every run. So this counts their extents.
#
# DISCRIMINATION: the same two streams with the cap pinned to the base
# run (the fixed-run behaviour) must leave several times more extents.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
PROBE="$(ct_tmp rungrow-probe.py)"
cat >"$PROBE" <<'PY'
import os, sys
fds = [os.open(p, os.O_RDWR | os.O_CREAT, 0o644) for p in sys.argv[1:3]]
buf = b'z' * (1 << 20)
for i in range(64):  # 64 MiB each, 1 MiB at a time, in turn
    for fd in fds:
        os.pwrite(fd, buf, i * (1 << 20))
for fd in fds:
    os.fsync(fd)
    os.close(fd)
PY

EXT=""
streams_extents() { # <alloc_run_max_blocks>: sets EXT to "<f> <g>"
    local dev mnt rc=0 out
    dev="$(ct_dev 560 "rungrow$1")"
    mnt="$(ct_mnt "rungrow$1")"
    ct_mkfs_small "$dev" >/dev/null
    ct_param_set auto_defrag 0
    ct_param_set alloc_run_blocks 256
    ct_param_set alloc_run_max_blocks "$1"
    ct_mount "$dev" "$mnt"
    require_cetrafs_mount "$mnt"
    python3 "$PROBE" "$mnt/f" "$mnt/g"
    EXT="$(filefrag "$mnt/f" | sed -n 's/.*: \([0-9]*\) extents* found/\1/p') $(filefrag "$mnt/g" | sed -n 's/.*: \([0-9]*\) extents* found/\1/p')"
    ct_umount "$mnt"
    out="$(ct_fsck "$dev" 2>&1)" || rc=$?
    [ "$rc" = 0 ] || fail "max=$1: fsck rc=$rc: $(grep '^ERR' <<<"$out" | head -1)"
}

streams_extents 4096
read -r gf gg <<<"$EXT"
streams_extents 256
read -r ff fg <<<"$EXT"
log "extents after two interleaved 64 MiB streams: growing runs $gf+$gg, fixed 256-block runs $ff+$fg"
[ "${ff:-0}" -ge 32 ] && [ "${fg:-0}" -ge 32 ] &&
    pass "control: fixed runs alternate the two files every MiB ($ff+$fg extents)" ||
    fail "control: fixed runs left only ${ff:-?}+${fg:-?} extents -- the streams did not interleave on the run path"
[ "${gf:-999}" -le 16 ] && [ "${gg:-999}" -le 16 ] && [ $(((gf + gg) * 4)) -le $((ff + fg)) ] &&
    pass "growing runs keep each file in long extents ($gf+$gg, from $ff+$fg)" ||
    fail "growing runs left $gf+$gg extents against $ff+$fg fixed -- the runs are not growing"
ct_exit
