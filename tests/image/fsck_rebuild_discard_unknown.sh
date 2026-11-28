#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# fsck -r takes "cannot tell whether the device discards" as yes, and says so
#
# An empty Block Group whose descriptor fsck -r rebuilds is kept out of use
# with a discard pending (F-50): its old life may have sent a hand-back
# UNMAP that can still land, so only its owner's next discard lets it go.
# That was decided by the device's discard limit in sysfs, and an answer
# fsck could not read -- the entry missing or unparsable -- was taken as
# "takes no discards", which rebuilt the group into the pool, usable at
# once (audit 2026-11-22 N-161). Unknown is now taken as yes (pending
# leaks, the pool could share), with a WARN naming the waiver.
#
# CETRAFS_TEST_FSCK_DISCARD_LIMIT names the file read in place of the
# sysfs limit. Each case damages BG1's descriptor (empty, the last) and
# runs fsck -r:
#   a. the limit file missing      -> WARN, rebuilt pending under ZG1;
#   b. the limit file unparsable   -> the same;
#   c. control, the limit "0\n"    -> a definite no: the pool, no WARN
#      (the knob reaches the decision, and no is still no);
#   d. control, the real limit (a loop device takes discards) -> pending,
#      no WARN: the WARN is for unknown only.
# and fsck after each is clean.
#
# DISCRIMINATION: with fsck_device_discards() answering 0 for an
# unreadable limit again, (a) and (b) rebuild into the pool with no WARN
# -- checked by reverting it.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
export CETRAFS_PEER_PROBE_SECS=3
require_root
POKE="$(ct_helper csum_poke)"
FSCK="$ROOT/userspace/fsck.cetra"
IMG="$(ct_image 1200 discunk)"
DEV="$(ct_loop "$IMG")"
LIM="$(ct_tmp)"
PENDING="rebuilt the descriptor of BG1: .*owner ZG1, 0 block(s) in use, .*discard pending"
POOL="rebuilt the descriptor of BG1: .*owner pool 0, 0 block(s) in use, free_gen [0-9]*$"
WARN="WARN: BG1: cannot tell whether the device takes discards"

# <label> <limit file or ""> <expected rebuild> <warn: 1|0>
case_limit() {
    local label="$1" lim="$2" want="$3" warn="$4" out rc
    ct_mkfs "$DEV" -z 2 -b 512 -J 1 -M 4 -N 1024 -f >/dev/null
    "$POKE" "$DEV" bg-desc 1 >/dev/null
    blockdev --flushbufs "$DEV"
    rc=0
    out="$("$FSCK" "$DEV" 2>&1)" || rc=$?
    [ "$rc" != 0 ] || fail "$label: setup -- the damaged descriptor is not reported"
    if [ -n "$lim" ]; then
        out="$(CETRAFS_TEST_FSCK_DISCARD_LIMIT="$lim" "$FSCK" -r "$DEV" 2>&1 || true)"
    else
        out="$("$FSCK" -r "$DEV" 2>&1 || true)"
    fi
    local saw=0
    ! grep -q "$WARN" <<<"$out" || saw=1
    if grep -q "$want" <<<"$out" && [ "$saw" = "$warn" ]; then
        pass "$label"
    else
        fail "$label: $(grep -E 'rebuilt|WARN|ERR' <<<"$out" | head -3 | tr '\n' ' ')"
    fi
    out="$("$FSCK" "$DEV" 2>&1)" && pass "$label: clean after the rebuild" ||
        fail "$label: still dirty: $(grep -E '^ERR' <<<"$out" | head -3 | tr '\n' ' ')"
}

rm -f "$LIM"
case_limit "a: limit unreadable -> pending, with a WARN" "$LIM" "$PENDING" 1
printf 'garbage\n' >"$LIM"
case_limit "b: limit unparsable -> pending, with a WARN" "$LIM" "$PENDING" 1
printf '0\n' >"$LIM"
case_limit "c control: limit 0 -> the pool, no WARN" "$LIM" "$POOL" 0
case_limit "d control: the device's own limit -> pending, no WARN" "" "$PENDING" 0
ct_exit
