#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# fsck reports a registry row that reads FREE but is not blank
#
# Every writer that gives a registry row back writes zeros, so a FREE row
# holding anything is a live row whose state reads FREE: damaged. fsck
# believed FREE of any row whose checksum verified, and called such a row
# free (audit 2026-11-22 N-165), while the repair-claim borrow already
# refused it.
#
# Row 2 is planted FREE with a node UUID and a valid checksum. fsck must
# name THAT row and exit nonzero; fsck -r must rebuild it, after which
# fsck no longer names it. Control: the same row written blank is clean.
#
# DISCRIMINATION: CETRAFS_FSCK_FREE_ROW_ANY=1 (FREE believed of any row
# that verifies, as before): fsck is clean on the planted row.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
NPOKE="$(ct_helper node_poke)"
FSCK="$ROOT/userspace/fsck.cetra"
SLOT='node slot 2 reads FREE but is not blank'

IMG="$(ct_image 560 freerow)"
DEV="$(ct_loop "$IMG")"
ct_mkfs "$DEV" -z 1 -b 512 -J 1 -M 4 -N 1024 -f >/dev/null

# Control: the row as a release writes it.
"$NPOKE" "$IMG" 2 0 00 0 >/dev/null
blockdev --flushbufs "$DEV"
rc=0
OUT="$("$FSCK" "$DEV" 2>&1)" || rc=$?
[ "$rc" = 0 ] && ! grep -q "node slot 2" <<<"$OUT" &&
    pass "control: a blank FREE row is clean" ||
    fail "control: a blank FREE row: rc=$rc $(grep -E '^(ERR|WARN)' <<<"$OUT" | head -2 | tr '\n' ' ')"

# The fault: FREE, a UUID, a checksum that verifies.
NODE_POKE_FREE_DIRTY=1 "$NPOKE" "$IMG" 2 0 aa 0 >/dev/null
blockdev --flushbufs "$DEV"
DUMP="$("$NPOKE" "$IMG" 2)"
grep -q '^state=0 ' <<<"$DUMP" || { fail "setup: row 2 does not read FREE: $DUMP"; ct_exit; }

rc=0
OUT="$("$FSCK" "$DEV" 2>&1)" || rc=$?
[ "$rc" != 0 ] && grep -q "^ERR: $SLOT" <<<"$OUT" &&
    pass "fsck names the non-blank FREE row and exits nonzero (rc=$rc)" ||
    fail "fsck on a non-blank FREE row: rc=$rc $(grep -E '^(ERR|WARN)' <<<"$OUT" | head -2 | tr '\n' ' ')"

rc=0
COUT="$(CETRAFS_FSCK_FREE_ROW_ANY=1 "$FSCK" "$DEV" 2>&1)" || rc=$?
[ "$rc" = 0 ] && ! grep -q "$SLOT" <<<"$COUT" &&
    pass "control: the old answer took the row as free (rc=0) -- the check is what catches it" ||
    fail "control: the old answer still caught it (rc=$rc) -- the switch does not reach the check"

ROUT="$("$FSCK" -r "$DEV" 2>&1 || true)"
blockdev --flushbufs "$DEV"
grep -q "rebuilt node slot 2" <<<"$ROUT" && pass "fsck -r rebuilds the row" ||
    fail "fsck -r did not rebuild row 2: $(grep -E '^(ERR|WARN)|slot 2' <<<"$ROUT" | head -2 | tr '\n' ' ')"
OUT="$("$FSCK" "$DEV" 2>&1 || true)"
! grep -q "$SLOT" <<<"$OUT" && pass "and fsck no longer names it" ||
    fail "fsck still names row 2 after the repair"
ct_exit
