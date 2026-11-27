#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a repair started with SIGHUP ignored (nohup) is not stopped by a hangup
#
# A repairing tool claims the volume and installs stop handlers so a
# SIGINT/SIGTERM/SIGHUP releases the claim before it dies. It installed
# them over whatever the caller had -- including SIG_IGN -- and put
# SIG_DFL back afterwards, so `nohup fsck -r` on a long repair died the
# moment the terminal went away (audit N-43). An ignored signal now
# stays ignored, and every disposition is restored on disarm.
#
#   1. HUP ignored by the caller: a hangup mid-repair changes nothing,
#      the run completes (exit 0) after its hold;
#   2. control: HUP not ignored still stops the run, and the claim is
#      released (a plain fsck afterwards is clean).
#
# DISCRIMINATION: the arm without the SIG_IGN check -- 1 is killed by
# the hangup.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
FSCK="$ROOT/userspace/fsck.cetra"

IMG="$(ct_image 600 rhup)"
DEV="$(ct_loop "$IMG")"
ct_mkfs "$DEV" -z 1 -b 512 -J 0 -N 1024 -f >/dev/null

# <ignore 0|1> -> RC (the repair's exit status), TOOK (seconds)
run() {
    local pid t0 out
    out="$(mktemp)"
    ct_track file "$out"
    t0=$SECONDS
    if [ "$1" = 1 ]; then
        CETRAFS_TEST_REPAIR_HOLD_SECS=4 bash -c 'trap "" HUP; exec "$0" -r "$1"' "$FSCK" "$DEV" >"$out" 2>&1 &
    else
        CETRAFS_TEST_REPAIR_HOLD_SECS=4 "$FSCK" -r "$DEV" >"$out" 2>&1 &
    fi
    pid=$!
    wait_for 10 "grep -q 'claimed registry row' '$out'" ||
        { kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; RC=setup; return; }
    kill -HUP "$pid"
    RC=0
    wait "$pid" || RC=$?
    TOOK=$((SECONDS - t0))
}

run 1
[ "$RC" = setup ] && { fail "setup: the repair never reached its claim"; ct_exit; }
[ "$RC" = 0 ] && [ "$TOOK" -ge 4 ] && pass "1: HUP ignored: the repair ran to the end (${TOOK}s, exit 0)" ||
    fail "1: HUP ignored, yet the repair ended with exit $RC after ${TOOK}s"

run 0
[ "$RC" = setup ] && { fail "control setup: the repair never reached its claim"; ct_exit; }
[ "$RC" = 129 ] && pass "control: HUP not ignored still stops the repair (exit 129)" ||
    fail "control: a hangup left the repair running or exiting $RC"
ct_fsck "$DEV" >/dev/null 2>&1 && pass "control: the stopped repair released its claim (fsck clean)" ||
    fail "control: fsck after the stopped repair fails"
losetup -d "$DEV"
ct_exit
