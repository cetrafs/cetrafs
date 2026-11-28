#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a read-only fsck reports a cluster-metadata fault and still checks the rest of the volume
#
# A bad pending-free entry or journal slot made fsck stop after the
# cluster-metadata pass, exit 1, before the root, content and namespace
# passes -- every other fault on the volume stayed unseen until the first
# one was repaired (audit 2026-11-22 N-163). A check now counts them and
# goes on; the exit status is still 1.
#
#   a. a queue entry outside every data region (cluster) AND a Block
#      Group's bitmap filled with nothing referencing it (content: the
#      Zone Group aggregate no longer matches): both reported, the walk
#      reaches its end, exit 1;
#   b. control, the content fault alone: reported (the setup arranges
#      something only the later passes see);
#   c. control, the cluster fault alone: still exit 1 -- the count is in
#      the verdict, not only printed.
#
# DISCRIMINATION: before the change, (a) stops after the cluster pass
# with no aggregate ERR -- checked by reverting it.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
export CETRAFS_PEER_PROBE_SECS=3
require_root
PP="$(ct_helper pending_poke)"
BG_POKE="$(ct_helper bg_poke)"
FSCK="$ROOT/userspace/fsck.cetra"
IMG="$(ct_image 1200 clgo)"
DEV="$(ct_loop "$IMG")"
CL="ERR: ZG0 pending-free entry 0 names blocks 99999999..99999999 outside every BG data region"
CONTENT="ERR: ZG1 aggregate free_data_blocks [0-9]* != 0 actually free in its Block Groups"
END="walk done"

# <cluster 0|1> <content 0|1>
build() {
    ct_mkfs "$DEV" -z 2 -b 512 -J 1 -M 4 -N 1024 -f >/dev/null
    [ "$2" = 0 ] || "$BG_POKE" "$DEV" 1 0 fill-bitmap >/dev/null
    [ "$1" = 0 ] || "$PP" "$DEV" add 0 99999999 1 >/dev/null
    blockdev --flushbufs "$DEV"
}
run() { rc=0; out="$("$FSCK" "$DEV" 2>&1)" || rc=$?; }
has() { grep -q "$1" <<<"$out"; }
errs() { grep -E '^(ERR|cetrafs fsck)' <<<"$out" | head -4 | tr '\n' ' '; }

build 1 1
run
[ "$rc" = 1 ] && has "$CL" && has "$CONTENT" && has "$END" &&
    pass "a: the cluster fault and the content fault are both reported, exit 1" ||
    fail "a: rc=$rc: $(errs)"

build 0 1
run
[ "$rc" = 1 ] && has "$CONTENT" && ! has "$CL" &&
    pass "b control: the content fault alone is found by the later passes" ||
    fail "b control: the setup does not arrange a content fault: rc=$rc: $(errs)"

build 1 0
run
[ "$rc" = 1 ] && has "$CL" && has "$END" && ! has "$CONTENT" &&
    pass "c control: the cluster fault alone still exits 1, after the whole walk" ||
    fail "c control: rc=$rc: $(errs)"
ct_exit
