#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a timed-out swap on a sector no swap has stamped yet is decided
#
# mkfs leaves every G-6 stamp 0. The stamp judge read a zero pre-image
# stamp as an unstamped region -- undecidable -- so the first swap on a
# fresh sector that timed out, and whose re-read then found a peer's
# swap (neither our post- nor our pre-image), stopped the mount. No swap
# writes 0, so a zero is judged like any other stamp: a peer's first
# swap from it carries the low half 1 and reads as "a peer won" (N-131).
#
# Needs a real CAW: a LIO loopback target over the image. TEST ONLY
# cas_fresh_timeout_once makes the first inode-bitmap swap after mount --
# the first swap of that sector, stamp 0 -- report a timeout, and fakes
# the peer with the real primitive: a CAW of the image ours compared,
# restamped as a peer's first swap from it (another node's token, low
# half 1). The peer changes no bit, so fsck stays a check of the rest.
#   a  ours not issued                      -> "has not landed", retried
#   b  ours issued (landed)                 -> taken as done, no retry
#   c  a peer's lands before the re-read    -> "a peer's swap won", retried
#   d  a peer's lands after the re-read,    -> decided by the next attempt's
#      before the retry reads the region       read, retried
# Every round: the create succeeds, the mount is not stopped, fsck clean.
# Setup, every round: the TEST line shows the pre-image stamp was 0 and
# ours had low half 1, and the timeout path was entered.
#
# DISCRIMINATION: cas_stamp_zero_undecidable=1 (the judge before N-131):
# c and d stop the mount. a and b are decided by the region's bytes
# (our pre- or post-image) before the stamp judge is asked, so the old
# judge passes them too: they guard the fix against a regression, they
# do not discriminate it.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in cas_fresh_timeout_once cas_stamp_zero_undecidable; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
MNT="$(ct_mnt cfst)"
ct_track mnt "$MNT"
ct_param_set cas_fresh_timeout_once 0
ct_param_set cas_stamp_zero_undecidable 0
WHY="$(ct_tmp cfst-why)"

# <mode 1..4> <old judge 0|1> -> sets SETUP, LOG, CREATE (ok|fail),
# STOPPED (0|1), DECIDED (cas_stamp_decided delta), FSCK (clean|ERR|-)
round() {
    local mode="$1" old="$2" img disk proc mark d0 d1 out
    img="$(ct_image 560 "cfst$mode$old")"
    disk="$(ct_lio_disks "$img" 1 2>"$WHY")" || { SETUP=nolio; return; }
    ct_mkfs_small "$disk" >/dev/null
    ct_mount "$disk" "$MNT"
    proc="$(ct_procdir "$disk")"
    d0="$(sed -n 's/^cas_stamp_decided: //p' "$proc/info")"
    mark="$(dmesg_mark)"
    ct_param_set cas_stamp_zero_undecidable "$old"
    ct_param_set cas_fresh_timeout_once "$mode"
    CREATE=ok
    touch "$MNT/f" 2>/dev/null || CREATE=fail
    ct_param_set cas_fresh_timeout_once 0
    ct_param_set cas_stamp_zero_undecidable 0
    d1="$(sed -n 's/^cas_stamp_decided: //p' "$proc/info")"
    DECIDED=$((d1 - d0))
    LOG="$(dmesg_since "$mark")"
    STOPPED=0
    grep -qE "cannot tell whether|outcome unknown|outcome undecidable" <<<"$LOG" && STOPPED=1
    SETUP=ok
    grep -qE "TEST cas_fresh_timeout_once=$mode -- pre stamp 0x0, ours 0x[0-9a-f]*00000001\$" <<<"$LOG" ||
        SETUP="the first inode-bitmap swap did not start from stamp 0 with ours at low half 1: $(grep "TEST cas_fresh\|CAS lba" <<<"$LOG" | tr "\n" " ")"
    if [ "$SETUP" = ok ]; then
        case "$mode" in
        3 | 4) grep -qE "TEST cas_fresh_timeout_once -- a peer's swap, stamp 0x[0-9a-f]*00000001: 0\$" <<<"$LOG" ||
            SETUP="the faked peer's swap did not land" ;;
        esac
    fi
    if [ "$SETUP" = ok ]; then
        grep -q "timed out" <<<"$LOG" || SETUP="the swap never reached the timeout path"
    fi
    ct_umount "$MNT"
    FSCK=-
    if [ "$STOPPED" = 0 ]; then
        out="$(ct_fsck "$disk" 2>&1)" && FSCK=clean || FSCK=ERR
        [ "$FSCK" = clean ] || log "fsck: $(grep -m3 -E '^ERR' <<<"$out" | tr '\n' ' ')"
    fi
}

# <name> <mode> <the line the fixed judge must print>
fixed() {
    local name="$1" mode="$2" want="$3"
    round "$mode" 0
    [ "$SETUP" = nolio ] && { skip "$(cat "$WHY")"; ct_exit; }
    [ "$SETUP" = ok ] && pass "$name setup: fresh sector (stamp 0), timeout injected" ||
        { fail "$name setup: $SETUP"; return; }
    [ "$CREATE" = ok ] && [ "$STOPPED" = 0 ] && pass "$name: the create succeeded, the mount was not stopped" ||
        fail "$name: create=$CREATE stopped=$STOPPED -- $(grep -m2 'CAS lba' <<<"$LOG" | tr '\n' ' ')"
    grep -q -- "$want" <<<"$LOG" && pass "$name: judged as expected ($want)" ||
        fail "$name: no \"$want\" -- $(grep 'CAS lba' <<<"$LOG" | tr '\n' ' ')"
    [ "$FSCK" = clean ] && pass "$name: fsck clean" || fail "$name: fsck $FSCK"
}

fixed a 1 "has not landed -- retrying"
fixed b 2 "the swap IS on the device"
fixed c 3 "a peer's swap won (by its stamp) -- retrying"
[ "$DECIDED" = 1 ] && pass "c: counted as decided by the stamp" || fail "c: cas_stamp_decided moved by $DECIDED"
fixed d 4 "has not landed -- retrying"
[ "$DECIDED" = 1 ] && pass "d: the next attempt's read decided it by the stamp" ||
    fail "d: cas_stamp_decided moved by $DECIDED"

log "control: the judge before N-131"
for m in 3 4; do
    round "$m" 1
    [ "$SETUP" = ok ] || { fail "control $m setup: $SETUP"; continue; }
    [ "$STOPPED" = 1 ] && pass "control $m: the old judge stops the mount ($(grep -m1 -oE "[^:]*cannot tell whether[^-]*" <<<"$LOG"))" ||
        fail "control $m: the old judge did not stop the mount -- the round does not reach the zero-stamp verdict"
done
round 1 1
[ "$SETUP" = ok ] && [ "$STOPPED" = 0 ] && [ "$CREATE" = ok ] &&
    pass "control a: decided by its bytes, the old judge passes it too (not a discriminating case)" ||
    fail "control a: setup=$SETUP stopped=$STOPPED create=$CREATE"
ct_exit
