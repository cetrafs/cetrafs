#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# fsync leaves a time-only change to writeback unless the mount has fsynctimes
#
# Times are nanoseconds on disk, so every write moves mtime and dirties
# the record, and a full fsync published it: a forced-fresh record read,
# the lease check and a COMPARE AND WRITE on top of the cache flush, per
# fsync -- 1.9 ms against 0.5 ms on an FC array. By default fsync now
# treats time-only dirt as fdatasync does; `-o fsynctimes` restores the
# per-fsync publish. And the datasync skip is decided before the record
# read, not after it.
#
# Staged on one node, a file of written blocks kept open:
#   setup: every write moved the in-core mtime (each sync faced time-only
#          dirt);
#   1. N overwrite+fsync rounds publish (almost) no record, and read the
#      device (almost) never -- the skip comes before the record read;
#   2. an fsync after an append still publishes: the on-disk size is the
#      new one right after the fsync, before any close;
#   3. the times are still owed: after close and a remount the mtime is
#      the last write's;
#   4. with -o fsynctimes every fsync publishes again;
#   5. fsck is clean.
#
# DISCRIMINATION:
#   - fsynctimes is case 4: the counter sees a per-fsync publish, so the
#     zero in 1 is a zero.
#   - dsync_late_skip=1 decides the skip after the record read, as before:
#     the same rounds then read the device once per fsync, so the read
#     count in 1 can see the read the fix removes.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
[ -w /sys/module/cetrafs/parameters/dsync_late_skip ] || { skip "dsync_late_skip is missing"; ct_exit; }
POKE="$(ct_helper inode_block_poke)"

IMG="$(ct_image 560 fsynclazy)"
DEV="$(ct_loop "$IMG")"
MNT="$(ct_mnt fsynclazy)"
ct_mkfs_small "$DEV" >/dev/null
ct_track mnt "$MNT"
ct_param_set dsync_late_skip 0
LOOPSTAT="/sys/block/$(basename "$(readlink -f "$DEV")")/stat"
[ -r "$LOOPSTAT" ] || { skip "no block stat for $DEV"; ct_exit; }
N=200

# rounds <file> -> "moved= publishes= reads= append_disk_size= size= ino= mtime_sec="
rounds() {
    python3 - "$MNT/$1" "$(ct_procdir "$DEV")/info" "$LOOPSTAT" "$POKE" "$IMG" "$N" <<'PY'
import os, subprocess, sys, time
path, proc, stat, poke, img, n = sys.argv[1:7]
n = int(n)
def rw():
    for line in open(proc):
        if line.startswith("record_writes: "):
            return int(line.split(": ")[1])
    raise SystemExit("no record_writes in procfs")
def reads():
    return int(open(stat).read().split()[0])
fd = os.open(path, os.O_CREAT | os.O_RDWR, 0o644)
for b in range(64):
    os.pwrite(fd, b"x" * 4096, b * 4096)
os.fsync(fd)
ino = os.fstat(fd).st_ino
moved = 0
w0, r0 = rw(), reads()
for i in range(n):
    # The kernel's clock for file times ticks every few ms: wait one out
    # so every write is a time change the sync must face.
    time.sleep(0.02)
    before = os.fstat(fd).st_mtime_ns
    os.pwrite(fd, b"%04d" % i * 1024, (i % 64) * 4096)
    if os.fstat(fd).st_mtime_ns != before:
        moved += 1
    os.fsync(fd)
w1, r1 = rw(), reads()
# An append: a size change, which every fsync must still publish.
os.pwrite(fd, b"y" * 4096, 64 * 4096)
os.fsync(fd)
disk = subprocess.run([poke, img, "size", str(ino)], capture_output=True, text=True).stdout.strip()
print("moved=%d publishes=%d reads=%d append_disk_size=%s size=%d ino=%d mtime_sec=%d" %
      (moved, w1 - w0, r1 - r0, disk, os.fstat(fd).st_size, ino, os.fstat(fd).st_mtime_ns // 10**9))
os.close(fd)
PY
}
get() { tr ' ' '\n' <<<"$2" | sed -n "s/^$1=//p" | head -1; }

# ---- default mount ----
ct_mount "$DEV" "$MNT"
OUT="$(rounds lazy)"
log "default: $OUT"
[ "$(get moved "$OUT")" = "$N" ] &&
    pass "setup: all $N writes moved the mtime, so every fsync faced time-only dirt" ||
    fail "setup: the mtime moved on $(get moved "$OUT") of $N writes -- not testing time-only dirt"
[ "$(get publishes "$OUT")" -le 3 ] &&
    pass "1: $N fsyncs of time-only dirt published $(get publishes "$OUT") records (writeback at most)" ||
    fail "1: $N fsyncs of time-only dirt published $(get publishes "$OUT") records"
[ "$(get reads "$OUT")" -lt $((N / 4)) ] &&
    pass "1: and read the device $(get reads "$OUT") times -- the skip is decided before the record read" ||
    fail "1: $N fsyncs read the device $(get reads "$OUT") times -- the record is still read per fsync"
[ "$(get append_disk_size "$OUT")" = "$(get size "$OUT")" ] && [ "$(get size "$OUT")" = $((65 * 4096)) ] &&
    pass "2: an fsync after an append put the new size on the device ($(get size "$OUT")) before any close" ||
    fail "2: after the append's fsync the device size is $(get append_disk_size "$OUT"), the file's $(get size "$OUT")"
LAST="$(get mtime_sec "$OUT")"
LINO="$(get ino "$OUT")"

# ---- control: the skip after the read ----
ct_param_set dsync_late_skip 1
CTL="$(rounds late)"
ct_param_set dsync_late_skip 0
log "control dsync_late_skip=1: $CTL"
[ "$(get reads "$CTL")" -ge "$N" ] &&
    pass "control: deciding after the read costs $(get reads "$CTL") device reads for $N fsyncs -- the count sees it" ||
    fail "control: only $(get reads "$CTL") device reads with the late skip -- the read count proves nothing"

# ---- the owed times ----
ct_umount "$MNT"
DISK_M="$("$POKE" "$IMG" mtime "$LINO")"
[ "$DISK_M" = "$LAST" ] &&
    pass "3: after close and unmount the device mtime is the last write's ($LAST)" ||
    fail "3: device mtime $DISK_M, last write $LAST -- the owed times were lost"

# ---- control: -o fsynctimes ----
mount -t cetrafs -o fsynctimes "$DEV" "$MNT"
ct_track mnt "$MNT"
require_cetrafs_mount "$MNT"
grep -q fsynctimes <<<"$(findmnt -no OPTIONS "$MNT")" &&
    pass "4: the mount shows fsynctimes" || fail "4: fsynctimes not in the mount options"
STR="$(rounds strict)"
log "fsynctimes: $STR"
[ "$(get publishes "$STR")" -ge "$N" ] &&
    pass "4: with fsynctimes $N fsyncs published $(get publishes "$STR") records" ||
    fail "4: with fsynctimes only $(get publishes "$STR") publishes for $N fsyncs"
ct_umount "$MNT"

OUT="$(ct_fsck "$DEV" 2>&1 || true)"
grep -qE '^(ERR|WARN)' <<<"$OUT" && fail "5: fsck: $(grep -E '^(ERR|WARN)' <<<"$OUT" | head -2)" || pass "5: fsck clean"
ct_exit
