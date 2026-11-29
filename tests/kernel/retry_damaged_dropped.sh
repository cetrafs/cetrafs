#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a heartbeat lock-release retry that a damaged record refuses is given up once, not requeued for ever
#
# A close whose lock clear did not land is queued for the heartbeat
# (cetrafs_lock_retry_deferred()). When the record then fails its
# checks, no retry can succeed: the swap refuses to stamp over a damaged
# image (-EUCLEAN). The entry used to go back on the queue every
# heartbeat for good -- an I/O a tick, a slot for ever, and enough of
# them filled the queue, which stops the mount. The inode reclaim retry
# gave such an entry up (audit N-102); the lock, presence and namespace
# retries did not (N-241). Now each counts it as damage, says so once
# and drops it, the record left for fsck.
#
# The record is damaged while the file is still open for writing, so no
# heartbeat can finish the clear before the damage is in place; the
# close then fails its clear (lock_clear_fail_once, or the damage
# itself) and queues it.
#
# DISCRIMINATION: reclaim_retry_no_terminal=1 requeues as before -- no
# "cannot be retried" line in four heartbeats while the lock stays on
# the record; set back to 0, the next retry gives it up, exactly once.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
require_file_lock_mode "the automatic lock's close clear (the retry under test)"
for k in lock_clear_fail_once reclaim_retry_no_terminal; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done

LPOKE="$(ct_helper inode_lock_poke)"
CPOKE="$(ct_helper csum_poke)"
DEV="$(ct_dev 560 rtdmg)"
BACK="$(losetup -l -n -O BACK-FILE "$DEV")"
MNT="$(ct_mnt rtdmg)"
ct_mkfs_small "$DEV" >/dev/null
ct_mount "$DEV" "$MNT"
require_cetrafs_mount "$MNT"
PROC="$(ct_procdir "$DEV")"
ct_param_set hb_interval_secs 2
ct_param_set reclaim_retry_no_terminal 1 # the control first: requeue as before

mode_of() { "$LPOKE" "$BACK" "$1" | sed -n 's/.* mode=\([0-9]*\) .*/\1/p'; }
given_up() { dmesg_since "$MARK" | grep -c "a lock release for ino=$INO cannot be retried" || true; }

MARK="$(dmesg_mark)"
exec 3>"$MNT/f"
echo data >&3
INO="$(stat -c %i "$MNT/f")"
sync
ct_param_set lock_clear_fail_once 1
"$CPOKE" "$BACK" inode "$INO"
exec 3>&-
blockdev --flushbufs "$DEV"
[ "$(mode_of "$INO")" != 0 ] && pass "setup: the close left its lock on the damaged ino $INO" ||
    { fail "setup: the lock was cleared at close -- nothing was queued"; ct_exit; }

sleep 8 # four heartbeats
N="$(given_up)"
[ "$N" = 0 ] && [ "$(mode_of "$INO")" != 0 ] &&
    pass "control: with the old policy the entry is requeued, never given up (4 heartbeats)" ||
    fail "control: given_up=$N mode=$(mode_of "$INO") -- reclaim_retry_no_terminal does not reach the lock retry"

C0="$(sed -n 's/^corruptions: //p' "$PROC/info")"
ct_param_set reclaim_retry_no_terminal 0
for _ in $(seq 1 10); do
    [ "$(given_up)" -ge 1 ] && break
    sleep 1
done
sleep 6 # three more heartbeats: a requeued entry would say it again
N="$(given_up)"
C1="$(sed -n 's/^corruptions: //p' "$PROC/info")"
[ "$N" = 1 ] && pass "the damaged record's retry was given up, once" ||
    fail "given up $N times ($(dmesg_since "$MARK" | grep -E "ino=$INO" | tail -3))"
[ "$C1" -gt "$C0" ] && pass "counted as damage (corruptions $C0 -> $C1)" ||
    fail "not counted as damage (corruptions $C0 -> $C1)"
ct_exit
