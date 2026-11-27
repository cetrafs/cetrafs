#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# the inode allocator's exits that keep a bit count it used, and its integrity failures count as damage
#
# cetrafs_alloc_inode() sets a bit, then checks the number's record. Its
# exits that give up while leaving the bit set (a failed read, a failed
# claim, a failed post-claim bit check) returned without taking the
# number off the cached free count, which drifted up until the next
# reconcile (audit 2026-11-22 N-95). Its two integrity failures -- the
# record of a free number claims links, or fails its checksum on every
# read -- were logged and not counted as damage (N-98).
#
#   1. a create whose post-claim check fails (birth_check_fail), leaving
#      its bit set: the cached free count after it equals the count the
#      next mount reconciles from the bitmap;
#   2. a create whose number's record never passes its checksum
#      (birth_seed_bad_once): the damage count moves, and the create
#      succeeds on another number;
#   3. a create whose every number reads as lost to a reclaim
#      (alloc_inode_lose) fails EBUSY, not EAGAIN, which creat(2) and
#      io_uring read as "try again" (N-103).
#
# DISCRIMINATION: alloc_exit_uncounted=1 (the old exits) -- 1's cached
# count is one too high, 2's damage count does not move;
# alloc_inode_eagain=1 -- 3 fails EAGAIN.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in birth_check_fail birth_seed_bad_once alloc_exit_uncounted; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
MNT="$(ct_mnt allocexit)"
ct_track mnt "$MNT"
ct_param_set scrub 0
ct_param_set birth_check_fail 0
ct_param_set birth_seed_bad_once 0
ct_param_set alloc_exit_uncounted 0

# <tag> <uncounted 0|1> -> RES
# The cached free count is recounted from the bitmap when it is read more
# than 10 s after the last recount, so 1 primes it with a read right
# before the create and reads it again right after: inside the window the
# second read is the cached count. The remount after is the bitmap's.
round() {
    local dev proc prime cached reconciled c0 c1 seed=ok
    dev="$(ct_dev 560 "allocexit$1")"
    ct_mkfs_small "$dev" >/dev/null
    ct_mount "$dev" "$MNT"
    proc="$(ct_procdir "$dev")"
    echo "$2" >/sys/module/cetrafs/parameters/alloc_exit_uncounted
    # 1: a freed number is the next one taken; its post-claim check fails.
    echo x >"$MNT/old"
    sync
    rm "$MNT/old"
    sync
    prime="$(sed -n 's/^free_inodes: //p' "$proc/info")"
    echo 1 >/sys/module/cetrafs/parameters/birth_check_fail
    touch "$MNT/new1" 2>/dev/null && RES="create1=ok" || RES="create1=failed"
    echo 0 >/sys/module/cetrafs/parameters/birth_check_fail
    cached="$(sed -n 's/^free_inodes: //p' "$proc/info")"
    ct_umount "$MNT"
    ct_mount "$dev" "$MNT"
    reconciled="$(sed -n 's/^free_inodes: //p' "$proc/info")"
    RES="$RES taken=$((prime - cached)) kept=$((prime - reconciled)) drift=$((cached - reconciled))"
    # 2: a used-then-freed number whose record never passes its checksum.
    echo y >"$MNT/old2"
    sync
    rm "$MNT/old2"
    sync
    c0="$(sed -n 's/^corruptions: //p' "$proc/info")"
    echo 1 >/sys/module/cetrafs/parameters/birth_seed_bad_once
    touch "$MNT/new2" 2>/dev/null || seed=failed
    echo 0 >/sys/module/cetrafs/parameters/birth_seed_bad_once
    c1="$(sed -n 's/^corruptions: //p' "$proc/info")"
    echo 0 >/sys/module/cetrafs/parameters/alloc_exit_uncounted
    ct_umount "$MNT"
    RES="$RES create2=$seed damage=$((c1 - c0))"
}

# 3: every number an allocation takes reads as lost to a reclaim: after
# its eight tries the create fails -- EBUSY, not EAGAIN (N-103).
# <eagain 0|1> -> the errno name
lost_all() {
    local dev err
    dev="$(ct_dev 560 "allocexitl$1")"
    ct_mkfs_small "$dev" >/dev/null
    ct_mount "$dev" "$MNT"
    echo "$1" >/sys/module/cetrafs/parameters/alloc_inode_eagain
    echo 8 >/sys/module/cetrafs/parameters/alloc_inode_lose
    err="$(python3 -I -c 'import errno, os, sys
try:
    os.close(os.open(sys.argv[1], os.O_CREAT | os.O_WRONLY, 0o644)); print("ok")
except OSError as e:
    print(errno.errorcode.get(e.errno, e.errno))' "$MNT/lost")"
    echo 0 >/sys/module/cetrafs/parameters/alloc_inode_lose
    echo 0 >/sys/module/cetrafs/parameters/alloc_inode_eagain
    ct_umount "$MNT"
    echo "$err"
}

round f 0
F="$RES"
log "fixed: $F"
round c 1
C="$RES"
log "control (old exits): $C"
field() { tr ' ' '\n' <<<"$2" | sed -n "s/^$1=//p" | head -1; }
[ "$(field create1 "$F")" = failed ] && [ "$(field create1 "$C")" = failed ] ||
    { fail "setup: the create did not fail at its post-claim check ($F / $C)"; ct_exit; }
[ "$(field kept "$F")" = 1 ] && [ "$(field kept "$C")" = 1 ] ||
    { fail "setup: the failed create did not leave its bit set ($F / $C)"; ct_exit; }
[ "$(field drift "$F")" = 0 ] && pass "1: the cached free count matches the bitmap after the failed create ($F)" ||
    fail "1: $F"
[ "$(field create2 "$F")" = ok ] && [ "$(field damage "$F")" -ge 1 ] &&
    pass "2: the checksum failure counted as damage, and the create took another number ($F)" || fail "2: $F"
for k in alloc_inode_lose alloc_inode_eagain; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { fail "$k is missing"; ct_exit; }
done
ct_param_set alloc_inode_lose 0
ct_param_set alloc_inode_eagain 0
L="$(lost_all 0)"
LC="$(lost_all 1)"
log "every number lost: $L; control (old errno): $LC"
[ "$L" = EBUSY ] && pass "3: a create that lost every number fails EBUSY" || fail "3: $L"
[ "$LC" = EAGAIN ] && pass "3 control: the old answer was EAGAIN" || fail "3 control: $LC -- the knob does not reach it"
[ "$(field drift "$C")" = 1 ] && [ "$(field taken "$C")" = 0 ] && [ "$(field damage "$C")" = 0 ] &&
    pass "control: the old exits left the count one high and the damage uncounted ($C)" ||
    fail "control: $C -- the knob does not reach the old exits"
ct_exit
