#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a superblock claiming more inodes than the volume has blocks is refused before fsck sizes anything by it
#
# fsck sizes about twenty per-inode arrays by inodes_count, the first of
# them before the inode segment chain that must account for the count is
# walked -- and that walk checks each segment against the volume, not
# against the others. A CRC-valid superblock naming up to 2^32 inodes
# had fsck allocate hundreds of gigabytes and die out of memory instead
# of naming the fault (audit 2026-11-22 N-269). Every inode takes a table
# block of its own, so a count above the volume's blocks is now refused
# with an ERR first.
#
#   a. inodes_count 4000000000 on a ~300k-block volume, fsck under a
#      512 MiB address-space limit: the ERR naming the count, exit 1;
#   b. control: a fresh volume runs clean under the same limit (the limit
#      is not what fails (a));
#   c. control: a count the volume could hold but its table does not
#      account for is still refused, by the checks that were there.
#
# DISCRIMINATION: before the change, (a) ends in fsck's out-of-memory
# exit, with no ERR naming the count -- checked by reverting it.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
export CETRAFS_PEER_PROBE_SECS=3
require_root
SBP="$(ct_helper sb_poke)"
FSCK="$ROOT/userspace/fsck.cetra"
IMG="$(ct_image 1200 icap)"
DEV="$(ct_loop "$IMG")"
LIMIT_KB=524288
build() { ct_mkfs "$DEV" -z 2 -b 512 -J 1 -M 4 -N 1024 -f >/dev/null; }
run() { rc=0; out="$(ulimit -v "$LIMIT_KB"; "$FSCK" "$DEV" 2>&1)" || rc=$?; }

build
"$SBP" "$DEV" inodes_count 4000000000 >/dev/null
blockdev --flushbufs "$DEV"
run
[ "$rc" = 1 ] && grep -q "ERR: inodes_count 4000000000, but the volume holds [0-9]* blocks" <<<"$out" &&
    pass "a: a count past the volume's blocks is an ERR, exit 1, within ${LIMIT_KB} KiB" ||
    fail "a: rc=$rc: $(grep -E 'ERR|memory' <<<"$out" | head -3 | tr '\n' ' ')"

build
run
[ "$rc" = 0 ] && pass "b control: a fresh volume is clean under the same limit" ||
    fail "b control: rc=$rc under the limit: $(grep -E 'ERR|memory' <<<"$out" | head -3 | tr '\n' ' ')"

build
"$SBP" "$DEV" inodes_count 3000 >/dev/null
blockdev --flushbufs "$DEV"
run
[ "$rc" = 1 ] && ! grep -q "but the volume holds" <<<"$out" && grep -q "^ERR" <<<"$out" &&
    pass "c control: a count the table does not account for is still refused by the layout checks" ||
    fail "c control: rc=$rc: $(grep -E 'ERR' <<<"$out" | head -3 | tr '\n' ' ')"
ct_exit
