#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# fsck's queue pass finds a pending-free entry's Block Group once per entry, not once per block
#
# The pass that counts queued blocks as referenced looked every block of
# an entry up in the Block Group table, twice -- 2 x count lookups for
# one entry, whose group the queue check had already resolved from its
# first and last block (audit N-206; that check also computed the last
# block as lba + count - 1 with no overflow test). The pass now resolves
# the group once per entry and walks the run by index.
#   setup: fsck is clean with the entry queued (a free in normal use);
#   1. the entry costs fsck a handful of lookups, not thousands.
#
# DISCRIMINATION: the per-block pass costs at least 2 x 2000 more.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
PPOKE="$(ct_helper pending_poke)"
N=2000

IMG="$(ct_image 560 pflook)"
DEV="$(ct_loop "$IMG")"
ct_mkfs "$DEV" -z 1 -b 512 -J 0 -N 1024 -f >/dev/null
read -r RLBA RLEN < <("$PPOKE" "$DEV" extent 1)
[ -n "${RLBA:-}" ] && [ "${RLEN:-0}" -ge 1 ] || { fail "setup: no root directory extent"; ct_exit; }

# lookups -> L (the count), ERRS (fsck's ERR lines), RC
lookups() {
    local err
    RC=0
    err="$(CETRAFS_FSCK_STATS=1 "$ROOT/userspace/fsck.cetra" "$DEV" 2>&1 >/dev/null)" || RC=$?
    ERRS="$(grep -E '^ERR' <<<"$err" | head -2 | tr '\n' ' ' || true)"
    L="$(sed -n 's/^fsck: bg lookups \([0-9]*\) .*/\1/p' <<<"$err")"
}
lookups
[ "$RC" = 0 ] && [ -n "$L" ] || { fail "setup: fsck rc=$RC lookups='$L' $ERRS"; ct_exit; }
BASE="$L"
out="$("$PPOKE" "$DEV" add 0 $((RLBA + 100)) "$N" 2>&1)" || { fail "setup: queue append failed: $out"; ct_exit; }
blockdev --flushbufs "$DEV"
# The queued blocks read FREE in the bitmap (the helper does not set
# them), which the accounting after the queue pass reports: that it
# reports them is what shows the pass ran. Nothing about the entry itself.
lookups
[ -n "$L" ] && grep -q "block $((RLBA + 100)) is referenced by an inode but marked FREE" <<<"$ERRS" ||
    { fail "setup: with the entry queued fsck rc=$RC lookups='$L' $ERRS"; ct_exit; }
WITH="$L"
pass "setup: the queue pass counted the $N blocks ($BASE lookups without the entry, $WITH with)"
[ $((WITH - BASE)) -lt 16 ] &&
    pass "1: the entry cost $((WITH - BASE)) lookups" ||
    fail "1: the entry cost $((WITH - BASE)) lookups for $N blocks -- one per block"
ct_exit
