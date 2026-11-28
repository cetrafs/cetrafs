#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a late pending-free copy, which the drain drops, is a WARN to fsck, not damage
#
# A Zone Group's queue can hold an entry for a Block Group that has since
# left it: released (it had no bit set), or claimed again (the claim
# raised free_gen past the entry's stamp). The drain drops such a late
# copy as benign (cetrafs_apply_pending_free(); counting it as damage
# raised needs-fsck, M-7/BM-1), but fsck reported it as an ERR, exit 1
# (audit 2026-11-22 N-204). Now:
#   a. BG1 still ZG1's, entry in ZG0's queue with a stamp from before
#      BG1's current tenure: WARN, exit 0; fsck -r drops it, frees
#      nothing (BG1's free count unchanged), and the queue is then empty;
#   b. BG1 released (owned by nobody), entry stamped at its free_gen:
#      WARN, exit 0;
#   c. control: BG1 ZG1's, entry in ZG0's queue stamped with ZG1's own
#      tenure -- a free no queue of ZG0's could hold: still ERR, exit 1.
#
# DISCRIMINATION: before the change, (a) and (b) are ERR, exit 1 --
# checked by reverting it.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
export CETRAFS_PEER_PROBE_SECS=3
require_root
PP="$(ct_helper pending_poke)"
BG_POKE="$(ct_helper bg_poke)"
FSCK="$ROOT/userspace/fsck.cetra"
IMG="$(ct_image 1200 pflate)"
DEV="$(ct_loop "$IMG")"
WARN="WARN: ZG0 pending-free entry [0-9]* names blocks in BG1, now"

# <owner of BG1> <stamp> -> volume with one entry for a BG1 block in ZG0's queue
build() {
    local d lba
    ct_mkfs "$DEV" -z 2 -b 512 -J 1 -M 4 -N 1024 -f >/dev/null
    "$BG_POKE" "$DEV" 1 --geom=free_gen 3 >/dev/null
    [ "$1" = 1 ] || "$BG_POKE" "$DEV" 1 --owner "$1" >/dev/null
    blockdev --flushbufs "$DEV"
    "$FSCK" "$DEV" >/dev/null 2>&1 || fail "setup: BG1 at free_gen 3, owner $1 is not clean before the entry"
    d="$("$BG_POKE" "$DEV" 1 --dump)"
    lba=$(($(sed -n 's/.*start_block=\([0-9]*\).*/\1/p' <<<"$d") + $(sed -n 's/.*off_data_region=\([0-9]*\).*/\1/p' <<<"$d") + 5))
    "$PP" "$DEV" add 0 "$lba" 1 "$2" >/dev/null
    blockdev --flushbufs "$DEV"
    grep -q "^$lba 1 $2\$" <<<"$("$PP" "$DEV" dumpgen 0)" ||
        fail "setup: the entry for $lba stamped $2 is not in ZG0's queue"
}
# <label> <want rc> <want WARN 1|0> <want ERR regex or "">
judge() {
    local label="$1" rc=0 out saw=0
    out="$("$FSCK" "$DEV" 2>&1)" || rc=$?
    ! grep -q "$WARN" <<<"$out" || saw=1
    if [ "$rc" = "$2" ] && [ "$saw" = "$3" ] && { [ -z "$4" ] || grep -q "$4" <<<"$out"; }; then
        pass "$label"
    else
        fail "$label: rc=$rc warn=$saw: $(grep -E '^(ERR|WARN)' <<<"$out" | head -3 | tr '\n' ' ')"
    fi
}

build 1 2
judge "a: a copy from before BG1's tenure is a WARN, exit 0" 0 1 ""
before="$("$BG_POKE" "$DEV" 1 --dump)"
out="$("$FSCK" -r "$DEV" 2>&1 || true)"
blockdev --flushbufs "$DEV"
after="$("$BG_POKE" "$DEV" 1 --dump)"
[ -z "$("$PP" "$DEV" dumpgen 0)" ] && grep -q "dropped it" <<<"$out" && [ "$before" = "$after" ] &&
    pass "a: -r drops it, freeing nothing" ||
    fail "a: -r: queue '$("$PP" "$DEV" dumpgen 0)', BG1 '$before' -> '$after'"
judge "a: clean after -r" 0 0 ""

build 65535 3
judge "b: a copy for a released group is a WARN, exit 0" 0 1 ""

build 1 3
judge "c control: a copy under ZG1's own tenure is still an ERR, exit 1" 1 0 "names blocks in BG1, which belongs to ZG1"
ct_exit
