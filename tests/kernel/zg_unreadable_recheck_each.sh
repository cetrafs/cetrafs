#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a Zone Group record marked unreadable is re-checked on its own deadline
#
# A record that failed its checksum on every read is answered from the
# mark for 30 s and then read once more, so a record misjudged (a tear
# that outlasted the budget) is taken back. The deadline was one per
# mount: the first marked record read after it, still damaged, re-armed
# it for all of them, and the sweeps read records in ascending order --
# so while ZG 0 stayed damaged, a misjudged ZG 1 was never read again
# and stayed unclaimable until remount (audit 2026-11-22 N-283).
#
# Two Zone Groups, both records damaged before the mount: the node owns
# nothing and every allocating write fails with ENOSPC, reading both
# records in order. ZG 1's record is then put back (the same bit flipped
# again) and ZG 0's left damaged; with a 1 s re-check:
#   setup: the first writes fail with ENOSPC;
#   1. within a few seconds ZG 1 verifies again and a write succeeds;
#
# DISCRIMINATION: zg_unreadable_rearm_all=1 (the shared deadline): ZG 0's
# re-check keeps ZG 1 on the mark, and no write succeeds.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
P=/sys/module/cetrafs/parameters
for k in zg_unreadable_recheck_secs zg_unreadable_rearm_all; do
    [ -w "$P/$k" ] || { skip "$k is missing"; ct_exit; }
done
ct_param_set zg_unreadable_recheck_always 0
ct_param_set zg_unreadable_fatal 0
ct_param_set zg_unreadable_rearm_all 0
ct_param_set zg_unreadable_recheck_secs 1
ct_param_set scrub 0
ct_param_set auto_defrag 0
POKE="$(ct_helper csum_poke)"
MNT="$(ct_mnt zgeach)"
ct_track mnt "$MNT"

# <tag> <rearm_all 0|1> -> RES "<ENOSPC before> <seconds until a write succeeded, or none> <ZG1 verified 0|1>"
round() {
    local img dev i first=0 ok=none out mk seen=0 dl
    img="$(ct_image 1200 "zgeach$1")"
    dev="$(ct_loop "$img")"
    ct_mkfs "$dev" -z 2 -b 512 -J 0 -N 1024 -f >/dev/null
    "$POKE" "$img" zg-cold 0 >/dev/null
    "$POKE" "$img" zg-cold 1 >/dev/null
    blockdev --flushbufs "$dev"
    mount -t cetrafs "$dev" "$MNT" 2>/dev/null || { RES="setup-mount none 0"; return; }
    ct_param_set zg_unreadable_rearm_all "$2"
    for i in 1 2 3; do
        out="$(dd if=/dev/zero of="$MNT/w$i" bs=4k count=1 conv=fsync status=none 2>&1 || true)"
        case "$out" in *"No space"*) first=$((first + 1)) ;; esac
    done
    mk="$(dmesg_mark)"
    "$POKE" "$img" zg-cold 1 >/dev/null # the same bit again: ZG 1 is whole
    blockdev --flushbufs "$dev"
    for i in $(seq 1 16); do
        out="$(dd if=/dev/zero of="$MNT/v$i" bs=4k count=1 conv=fsync status=none 2>&1 || true)"
        if [ -z "$out" ]; then
            ok=$(((i + 1) / 2))
            break
        fi
        sleep 0.5
    done
    dl="$(dmesg_since "$mk")"
    case "$dl" in *"ZG 1: its record verifies again"*) seen=1 ;; esac
    ct_param_set zg_unreadable_rearm_all 0
    ct_umount "$MNT"
    losetup -d "$dev" 2>/dev/null || true
    RES="$first $ok $seen"
}

round f 0
read -r FN FOK FSEEN <<<"$RES"
round c 1
read -r CN COK CSEEN <<<"$RES"
log "own deadline: ENOSPC $FN/3, a write succeeded after ${FOK}s, ZG 1 verified $FSEEN"
log "control (shared deadline): ENOSPC $CN/3, a write succeeded after ${COK}s, ZG 1 verified $CSEEN"
[ "$FN" = 3 ] && [ "$CN" = 3 ] || { fail "setup: the writes did not fail with ENOSPC behind two damaged records ($FN, $CN)"; ct_exit; }
[ "$FOK" != none ] && [ "$FSEEN" = 1 ] && pass "1: ZG 1 was re-checked on its own deadline and a write succeeded (${FOK}s)" ||
    fail "1: ZG 1 stayed on the mark (write after: $FOK, verified: $FSEEN)"
[ "$COK" = none ] && [ "$CSEEN" = 0 ] && pass "control: with one shared deadline ZG 0's re-check kept ZG 1 on the mark" ||
    fail "control: ZG 1 was re-checked even with the shared deadline (write after: $COK) -- 1 cannot tell"
ct_exit
