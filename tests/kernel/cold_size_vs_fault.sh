#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# the cold reconcile's size apply does not overwrite a page fault's block count
#
# Under nofilelock a peer's publish sends a held file's tree cold, and
# the reconcile applies the fresh record's size and block count when this
# node has nothing unpublished (cold_reconcile_size.sh). It held
# inode_lock alone across "nothing unpublished?" and the store. A page
# fault holds invalidate_lock and never inode_lock (CLAUDE.md rule 18):
# one allocating a block between the two set i_blocks from the record it
# appended to, and the store then put the older count back -- stat short
# by the faulted block, and the record publishing it short after
# (audit 2026-11-22 N-293). The apply now holds invalidate_lock too.
#
# Single node: the peer's publish is the record rewritten on the backing
# file (inode_lock_poke --peer-size, file_seq stamped by row 1). The file
# is written 64 blocks long with block 40 a hole; the apply is held
# between its check and its store (cold_size_store_stall_ms), and a store
# through a shared mapping faults block 40 in inside the hold.
#   setup: the hold began before the fault, and the fault allocated;
#   fixed: st_blocks counts block 40 after the reconcile, and again after
#          a remount; fsck clean;
#   control (cold_size_fault_unguarded=1, inode_lock alone): the fault
#          lands inside the hold and its block is not counted.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in cold_size_fault_unguarded cold_size_store_stall_ms; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
ct_param_set cold_size_fault_unguarded 0
ct_param_set cold_size_store_stall_ms 0
POKE="$(ct_helper inode_lock_poke)"
MNT="$(ct_mnt csf)"
ct_track mnt "$MNT"

# <unguarded 0|1> -> "before=<sect> during=<sect> after=<sect> remount=<sect> held=<0|1> faulted_in_hold=<0|1> fsck=<n>"
round() {
    local img dev ino out rem errs
    img="$(ct_image 560 "csf$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs_small "$dev" >/dev/null
    mount -t cetrafs -o nofilelock "$dev" "$MNT"
    python3 -c "
import os
fd = os.open('$MNT/img', os.O_WRONLY | os.O_CREAT, 0o644)
for i in range(64):
    if i != 40:
        os.pwrite(fd, (b'%08d' % i) * 512, i * 4096)
os.fsync(fd); os.close(fd)"
    ino="$(stat -c %i "$MNT/img")"
    echo "$1" >/sys/module/cetrafs/parameters/cold_size_fault_unguarded
    out="$(python3 - "$MNT/img" "$img" "$ino" "$POKE" <<'PY'
import os, sys, mmap, subprocess, time
path, img, ino, poke = sys.argv[1:5]
P = "/sys/module/cetrafs/parameters/"
fd = os.open(path, os.O_RDWR)
before = os.fstat(fd).st_blocks
open(P + "cold_size_store_stall_ms", "w").write("3000")
subprocess.run([poke, img, "--peer-size", ino, str(80 * 4096), "1"], check=True, stdout=subprocess.DEVNULL)
time.sleep(1.2)                       # past the once-a-second verdict
def gate():
    # An O_DIRECT read takes i_rwsem shared, so it waits out the apply's
    # hold of inode_lock: in its own thread, or the fault would only start
    # after the store.
    dfd = os.open(path, os.O_RDONLY | os.O_DIRECT)
    abuf = mmap.mmap(-1, 4096)
    os.preadv(dfd, [abuf], 0)         # the gate reads the record, sees the peer's stamp
    os.close(dfd)
import threading
g = threading.Thread(target=gate)
t0 = time.time()
g.start()
held = 0
while time.time() - t0 < 2:           # the apply took the stall: it is in the hold
    if open(P + "cold_size_store_stall_ms").read().strip() == "0":
        held = 1
        break
    time.sleep(0.02)
t_held = time.time()
m = mmap.mmap(fd, 64 * 4096, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
m[40 * 4096] = ord("x")               # faults block 40 in: page_mkwrite allocates
t_done = time.time()
# The hold is 3 s from t_held: a fault done well inside it was not held up by it.
faulted_in_hold = 1 if held and (t_done - t_held) < 2.0 else 0
during = os.fstat(fd).st_blocks
g.join()
time.sleep(0.5)
after = os.fstat(fd).st_blocks
m.flush(); m.close()
os.fsync(fd); os.close(fd)
print(f"before={before} during={during} after={after} held={held} faulted_in_hold={faulted_in_hold}")
PY
)"
    echo 0 >/sys/module/cetrafs/parameters/cold_size_fault_unguarded
    echo 0 >/sys/module/cetrafs/parameters/cold_size_store_stall_ms
    umount "$MNT"
    errs="$(ct_fsck "$dev" 2>&1 | grep -c '^ERR' || true)"
    mount -t cetrafs -o nofilelock "$dev" "$MNT"
    rem="$(stat -c %b "$MNT/img")"
    umount "$MNT"
    echo "$out remount=$rem fsck=$errs"
}
get() { sed -n "s/.*$1=\([0-9]*\).*/\1/p" <<<"$2"; }

R="$(round 0)"
log "fixed: $R"
C="$(round 1)"
log "control (inode_lock alone): $C"

for v in "$R" "$C"; do
    [ "$(get held "$v")" = 1 ] || { fail "setup: the apply never took its hold ($v)"; ct_exit; }
done
pass "setup: the size apply was held between its check and its store in both rounds"
[ "$(get faulted_in_hold "$C")" = 1 ] || { fail "setup: the control's fault did not land inside the hold ($C)"; ct_exit; }
pass "setup: the control's fault landed inside the hold"

B="$(get before "$R")"
[ "$(get after "$R")" = $((B + 8)) ] && pass "fixed: st_blocks counts the faulted block after the reconcile ($B -> $(get after "$R"))" ||
    fail "fixed: st_blocks after the reconcile is $(get after "$R"), want $((B + 8))"
[ "$(get remount "$R")" = $((B + 8)) ] && pass "fixed: the record keeps the faulted block across a remount" ||
    fail "fixed: after a remount st_blocks is $(get remount "$R"), want $((B + 8))"
[ "$(get fsck "$R")" = 0 ] && pass "fixed: fsck clean" || fail "fixed: fsck reports $(get fsck "$R") error(s)"

CB="$(get before "$C")"
[ "$(get after "$C")" = "$CB" ] &&
    pass "control: inode_lock alone, the store put back the count without the faulted block ($(get during "$C") -> $(get after "$C"))" ||
    fail "control: st_blocks went $CB -> $(get after "$C") -- the suite does not reach the race"
log "control after a remount: st_blocks=$(get remount "$C"), fsck errors=$(get fsck "$C")"
ct_exit
