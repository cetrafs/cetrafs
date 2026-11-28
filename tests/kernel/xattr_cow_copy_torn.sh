#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# setxattr's copy-on-write never restamps a torn copy of the block
#
# A regular file's xattr block is replaced, not edited in place: the
# block is read and checked, copied, the copy edited, and the copy
# written to a new block with a fresh tail checksum. The check was of
# the buffer, the stamp of the copy (audit 2026-11-22 N-128): another
# reader's forced-fresh re-read of the same block landing between the
# two leaves the copy something the check never saw, and the stamp makes
# it valid for good -- an attribute silently changed. The copy is now
# checked inside the shared torn-read loop, which reads again.
#
# The torn copy is injected once (xattr_cow_tear_once: one byte of the
# first attribute's value flipped in the copy).
# DISCRIMINATION: xattr_cow_copy_unchecked=1 -- the copy taken unchecked,
# as before: the flipped byte is stamped into the new block.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in xattr_cow_tear_once xattr_cow_copy_unchecked; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done

DEV="$(ct_dev 560 xcowtorn)"
MNT="$(ct_mnt xcowtorn)"
ct_mkfs_small "$DEV" >/dev/null
ct_mount "$DEV" "$MNT"
require_cetrafs_mount "$MNT"

xset() { python3 -c 'import os, sys; os.setxattr(sys.argv[1], sys.argv[2], sys.argv[3].encode())' "$@"; }
xget() { python3 -c '
import os, sys
try: print(os.getxattr(sys.argv[1], sys.argv[2]).decode("latin-1"))
except OSError as e: print("<%s>" % e.strerror)' "$@"; }

# <label> <unchecked 0|1> -> A: user.a after a second set
round() {
    local f="$MNT/f$2"
    : >"$f"
    xset "$f" user.a AAAA
    ct_param_set xattr_cow_copy_unchecked "$2"
    ct_param_set xattr_cow_tear_once 1
    xset "$f" user.b BBBB
    TORN="$(cat /sys/module/cetrafs/parameters/xattr_cow_tear_once)"
    ct_param_set xattr_cow_tear_once 0
    ct_param_set xattr_cow_copy_unchecked 0
    [ "$TORN" = N ] || { fail "$1: setup: the copy-on-write never took a copy (the tear is still armed)"; ct_exit; }
    A="$(xget "$f" user.a)"
    B="$(xget "$f" user.b)"
}

round fix 0
[ "$A" = AAAA ] && [ "$B" = BBBB ] &&
    pass "fix: the torn copy was read again -- user.a=$A user.b=$B" ||
    fail "fix: the attributes changed under a torn copy: user.a=$A user.b=$B"

round control 1
[ "$A" != AAAA ] &&
    pass "control: unchecked, the torn copy was stamped into the new block (user.a no longer AAAA)" ||
    fail "control: user.a survived even unchecked -- the round cannot see the fix"

ct_umount "$MNT"
ct_fsck "$DEV" >/dev/null 2>&1 && pass "fsck clean" || fail "fsck: $(ct_fsck "$DEV" 2>&1 | grep -m1 '^ERR')"
ct_exit
