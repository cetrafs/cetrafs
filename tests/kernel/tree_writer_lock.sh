#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# every extent-tree append holds the lock its inode type is serialised by
#
# A regular file's tree is mutated under invalidate_lock (page faults,
# write_begin, defrag, punch, truncate, fallocate: CLAUDE.md rule 18); a
# directory's only tree writer is cetrafs_dir_add_entry(), under the
# directory's i_rwsem, which the VFS holds for create, mkdir, link and
# rename -- directories have no mmap and no preallocation, so
# invalidate_lock guards nothing there (audit 2026-11-22 N-292). The
# tree's lockdep asserts sit behind S_ISREG gates, and no test kernel has
# lockdep, so nothing ever checked either half. tree_lock_check counts an
# append whose writer lacks its lock (tree_lock_violations in info).
#   setup: the directory grew past one block, the file was written by
#          write(2), O_DIRECT, a shared mapping and fallocate+write;
#   1. no append lacked its lock;
#   control (tree_lock_check_dir_inval=1, invalidate_lock asked of a
#          directory too): the directory's appends are counted -- the
#          check fires, and directories do not hold invalidate_lock.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in tree_lock_check tree_lock_check_dir_inval; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
ct_param_set tree_lock_check 0
ct_param_set tree_lock_check_dir_inval 0
DEV="$(ct_dev 560 twl)"
MNT="$(ct_mnt twl)"
ct_track mnt "$MNT"
ct_mkfs_small "$DEV" >/dev/null
ct_mount "$DEV" "$MNT"
require_cetrafs_mount "$MNT"
INFO="$(ct_procdir "$DEV")/info"
viol() { sed -n 's/^tree_lock_violations: //p' "$INFO"; }

# <dir> <file>: grow a directory, write a file every way that allocates
work() {
    mkdir "$MNT/$1"
    for i in $(seq 1 400); do : >"$MNT/$1/entry-with-a-longish-name-$i"; done
    python3 - "$MNT/$2" <<'PY'
import os, sys, mmap
p = sys.argv[1]
fd = os.open(p, os.O_RDWR | os.O_CREAT, 0o644)
os.pwrite(fd, b"a" * 4096 * 8, 0)                       # write(2), buffered
os.ftruncate(fd, 64 * 4096)
m = mmap.mmap(fd, 64 * 4096, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
for b in range(16, 24):
    m[b * 4096] = ord("m")                              # page_mkwrite allocates
m.flush(); m.close()
os.posix_fallocate(fd, 64 * 4096, 16 * 4096)
os.pwrite(fd, b"f" * 4096, 70 * 4096)                   # converts a preallocated block
os.fsync(fd); os.close(fd)
buf = mmap.mmap(-1, 4096); buf.write(b"d" * 4096)
fd = os.open(p, os.O_RDWR | os.O_DIRECT)
os.pwritev(fd, [buf], 100 * 4096)                       # O_DIRECT allocates
os.close(fd)
PY
    sync
}

ct_param_set tree_lock_check 1
v0="$(viol)"
work d1 f1
v1="$(viol)"
DIRB="$(stat -c %s "$MNT/d1")"
FILEB="$(stat -c %b "$MNT/f1")"
[ "$DIRB" -gt 4096 ] && [ "$FILEB" -gt 0 ] ||
    { fail "setup: the directory ($DIRB bytes) or the file ($FILEB sectors) did not grow"; ct_exit; }
pass "setup: the directory grew to $DIRB bytes and the file to $FILEB sectors"
[ "$v1" = "$v0" ] && pass "1: every append held its inode type's tree lock" ||
    fail "1: $((v1 - v0)) append(s) lacked their tree lock"

ct_param_set tree_lock_check_dir_inval 1
work d2 f2
v2="$(viol)"
ct_param_set tree_lock_check_dir_inval 0
ct_param_set tree_lock_check 0
[ "$v2" -gt "$v1" ] &&
    pass "control: asking a directory for invalidate_lock counts its appends ($((v2 - v1))) -- the check fires" ||
    fail "control: no violation counted with invalidate_lock asked of a directory -- the check cannot see the lock"
ct_umount "$MNT"
ct_exit
