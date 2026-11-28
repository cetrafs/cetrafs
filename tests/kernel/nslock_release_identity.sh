#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a namespace-lock release refuses a number re-created during the hold
#
# The release swap's -ESTALE asks whether the record is still the file
# the lock was taken on. It took that generation from the record it had
# just read, so it compared the record with itself (audit 2026-11-22
# N-13): a number freed and re-created while the lock was held -- by a
# create on this node, born holding this node's namespace lock (BM-29) --
# had that lock cleared under its creator and this file's staged update
# written over it.
#
# Staged on one node: a create in directory D is held in D's release
# (nslock_release_stall_ms) and D's record is re-created on the device as
# the next generation with this node's lock still on it -- what a free
# and a local re-create leave. The release must refuse it: the lock
# stays, the record keeps what the poke wrote.
# DISCRIMINATION: nslock_release_fresh_gen=1 -- the generation from the
# fresh read, as before: the lock is cleared and D's update lands on it.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in nslock_release_stall_ms nslock_release_fresh_gen; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
POKE="$(ct_helper inode_lock_poke)"

DEV="$(ct_dev 560 nsrelid)"
MNT="$(ct_mnt nsrelid)"
ct_mkfs_small "$DEV" >/dev/null
ct_mount "$DEV" "$MNT"
require_cetrafs_mount "$MNT"
NID="$(sed -n "s/^this_node_id: //p" "$(ct_procdir "$DEV")/info")"

# <label> <fresh_gen 0|1> -> NSO: D's ns_owner after the release; SEQ0/SEQ1
round() {
    local label="$1" fresh="$2" d ino op b=0 a=0 rec
    d="$MNT/d$fresh"
    mkdir "$d"
    ino="$(stat -c %i "$d")"
    ct_param_set nslock_release_fresh_gen "$fresh"
    ct_param_set nslock_release_stall_ms 3000
    touch "$d/a" &
    op=$!
    sleep 1
    kill -0 "$op" 2>/dev/null && b=1
    "$POKE" "$DEV" --regen "$ino" >/dev/null
    rec="$("$POKE" "$DEV" "$ino")"
    kill -0 "$op" 2>/dev/null && a=1
    wait "$op" || true
    ct_param_set nslock_release_stall_ms 0
    ct_param_set nslock_release_fresh_gen 0
    if [ "$b$a" != 11 ] || ! grep -q "ns_owner=$NID " <<<"$rec "; then
        fail "$label: setup: the release was not held with D locked by this node when it was re-created ($b$a, $rec)"
        ct_exit
    fi
    NSO="$("$POKE" "$DEV" "$ino" | sed -n 's/.*ns_owner=\([0-9]*\).*/\1/p')"
}

round fix 0
[ "$NSO" = "$NID" ] &&
    pass "fix: the release refused the re-created number -- its lock is left with its holder" ||
    fail "fix: the re-created number's lock was cleared (ns_owner=$NSO, this node $NID)"

round control 1
[ "$NSO" != "$NID" ] &&
    pass "control: judged by the fresh read, the release cleared the re-created number's lock (ns_owner=$NSO)" ||
    fail "control: the lock survived even with the old judgement -- the round cannot see the fix"

ct_umount "$MNT"
ct_exit
