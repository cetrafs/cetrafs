#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# fsck does not read an extent tree block that lies outside every data region
#
# fsck's tree walker (userspace/extwalk.h) checked a child's address only
# against the volume's size, where the kernel's requires a data-region
# run (cetrafs_lba_run_check()): a tree naming a block in the inode table
# had that block read and walked as a leaf, its "extents" marked as
# references (audit N-265). The walker now asks fsck whether the address
# is in a data region before reading it.
#
# tree_share_poke gives the root a depth-3 tree of one top interior and
# one interior in the data region, and a valid leaf written into an
# unused inode-table block.
#   1. fsck refuses the root's tree (the root check walks it first);
#   2. it reads the two interiors and not the leaf.
#
# DISCRIMINATION: before the hook, the leaf is read too -- three reads.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
TSP="$(ct_helper tree_share_poke)"
PPOKE="$(ct_helper pending_poke)"
SBP="$(ct_helper sb_poke)"

IMG="$(ct_image 560 tbnd)"
DEV="$(ct_loop "$IMG")"
ct_mkfs "$DEV" -z 1 -b 512 -J 0 -N 1024 -f >/dev/null
read -r RLBA RLEN < <("$PPOKE" "$DEV" extent 1)
ITAB="$("$SBP" "$DEV" | sed -n 's/^inode_table_start[ =:]*\([0-9]*\).*/\1/p' | head -1)"
[ -n "${RLBA:-}" ] && [ -n "$ITAB" ] || { fail "setup: root extent '$RLBA' or inode table '$ITAB' not found"; ct_exit; }
LEAF=$((ITAB + 1000)) # the record block of inode 1000+: unused on a fresh volume
"$TSP" "$DEV" 1 $((RLBA + 100)) $((RLBA + 101)) "$LEAF" 1 "$RLBA" >/dev/null ||
    { fail "setup: the tree was not planted"; ct_exit; }
blockdev --flushbufs "$DEV"

out="$(CETRAFS_FSCK_TEST_TREE_READS=1 "$ROOT/userspace/fsck.cetra" "$DEV" 2>&1 || true)"
reads="$(sed -n 's/^fsck: extent tree blocks read: //p' <<<"$out" | tail -1)"
[ -n "$reads" ] || { fail "setup: fsck printed no read count: $(grep -E '^ERR' <<<"$out" | head -2 | tr '\n' ' ')"; ct_exit; }
grep -q "^ERR: root extent tree (depth 3) does not lead to its first block" <<<"$out" &&
    pass "1: fsck refuses the root's tree" ||
    fail "1: not refused: $(grep -E '^ERR' <<<"$out" | head -3 | tr '\n' ' ')"
[ "$reads" = 2 ] && pass "2: fsck read the two interiors and not the leaf" ||
    fail "2: fsck read $reads tree blocks"
ct_exit
