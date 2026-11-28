#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a run a close dropped is not published by the install that made it
#
# A write that finds no usable reservation installs a new run, then --
# after giving back the old remainder -- publishes the run's span, if no
# later install came meanwhile (the generation it took is still the
# inode's). A close of the image drops the run with no lock the writer
# holds. The drop left the generation alone, so an install whose publish
# was still to come found it unchanged after the drop had freed the run,
# and published a span over the freed blocks: the scrub then skipped
# whatever they became until the inode's next install or close (audit
# 2026-11-22 N-88). A drop now moves the generation like an install.
#
# Staged with resv_install_stall_ms, a one-shot stall in the install
# between taking the run and publishing it:
#   setup: the writer streams through its first run, its next write
#          installs a second one and reaches the stall; a reader's close
#          drops the run inside it;
#   1. once the write is done, with the writer's fd still open, the
#      registry covers no block (resv_span_blocks 0): the dropped run's
#      span was not published;
#   2. the file reads back; fsck clean.
#
# DISCRIMINATION: resv_drop_keeps_gen=1 (the old drop): 1 fails, the
# registry covers the freed run.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in resv_install_stall_ms resv_drop_keeps_gen; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
MNT="$(ct_mnt rivd)"
ct_track mnt "$MNT"
ct_param_set scrub 0
ct_param_set alloc_run_blocks 8
ct_param_set alloc_run_max_blocks 8

# <old 0|1> -> "before=<n> stalled=<0|1> covered=<n> data=<ok|bad> fsck=<clean|ERR>"
round() {
    local dev proc t before st cov data out wpid rpid
    dev="$(ct_loop "$(ct_image 560 "rivd$1")")"
    ct_mkfs_small "$dev" >/dev/null
    ct_mount "$dev" "$MNT"
    proc="$(ct_procdir "$dev")/info"
    t="$(ct_tmp "rivd-ctl$1")"
    rm -rf "$t"; mkdir -p "$t"
    ct_param_set resv_drop_keeps_gen "$1"
    # the writer: blocks 0..8 (the first block and its whole run of 8),
    # then block 9 on go -- a new run -- then holds its fd until close
    python3 - "$MNT/img" "$t" <<'PY' &
import os, sys, time
path, t = sys.argv[1], sys.argv[2]
def blk(i): return (b"%08d" % i) * 512
def wait(n):
    while not os.path.exists(os.path.join(t, n)):
        time.sleep(0.05)
fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o644)
for i in range(9):
    os.pwrite(fd, blk(i), i * 4096)
open(os.path.join(t, "w0"), "w").close()
wait("go")
os.pwrite(fd, blk(9), 9 * 4096)
open(os.path.join(t, "w1"), "w").close()
wait("close")
os.fsync(fd)
os.close(fd)
PY
    wpid=$!
    while [ ! -e "$t/w0" ]; do sleep 0.05; done
    before="$(sed -n 's/^resv_span_blocks: //p' "$proc")"
    # the writer's install of its second run stalls before the publish;
    # the reader's close drops that run inside the stall
    echo 3000 >/sys/module/cetrafs/parameters/resv_install_stall_ms
    touch "$t/go"
    sleep 0.5
    st="$(cat /sys/module/cetrafs/parameters/resv_install_stall_ms)"
    cat "$MNT/img" >/dev/null &
    rpid=$!
    wait "$rpid"
    while [ ! -e "$t/w1" ]; do sleep 0.05; done
    cov="$(sed -n 's/^resv_span_blocks: //p' "$proc")"
    touch "$t/close"
    wait "$wpid" || true
    ct_param_set resv_drop_keeps_gen 0
    echo 0 >/sys/module/cetrafs/parameters/resv_install_stall_ms
    data="$(python3 - "$MNT/img" <<'PY'
import sys
a = open(sys.argv[1], "rb").read()
ok = len(a) == 10 * 4096 and all(a[i*4096:(i+1)*4096] == (b"%08d" % i) * 512 for i in range(10))
print("ok" if ok else "bad")
PY
)"
    umount "$MNT"
    out="$(ct_fsck "$dev" 2>&1 || true)"
    grep -qE '^ERR' <<<"$out" && { log "fsck ($1): $(grep -m3 '^ERR' <<<"$out" | tr '\n' ' ')" >&2; out=ERR; } || out=clean
    echo "before=$before stalled=$([ "$st" = 0 ] && echo 1 || echo 0) covered=$cov data=$data fsck=$out"
}
get() { sed -n "s/.*$1=\([0-9a-zA-Z]*\).*/\1/p" <<<"$2"; }

R="$(round 0)"
log "fixed: $R"
C="$(round 1)"
log "control (old drop): $C"
for x in "$R" "$C"; do
    [ "$(get before "$x")" -gt 0 ] && [ "$(get stalled "$x")" = 1 ] ||
        { fail "setup: no run was published before, or the install never reached its stall ($x)"; ct_exit; }
done
pass "setup: the first run was published, and the second install stalled before its publish"
[ "$(get covered "$R")" = 0 ] && pass "1: the dropped run's span was not published (registry covers 0 blocks)" ||
    fail "1: the registry covers $(get covered "$R") block(s) of a run the close freed"
[ "$(get data "$R")" = ok ] && [ "$(get fsck "$R")" = clean ] && pass "2: the file reads back; fsck clean" ||
    fail "2: data=$(get data "$R") fsck=$(get fsck "$R")"
[ "$(get covered "$C")" -gt 0 ] && pass "control: the old drop let the install publish $(get covered "$C") freed block(s)" ||
    fail "control: the old drop published nothing -- the suite does not reach the race"
ct_exit
