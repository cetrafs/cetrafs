#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a malformed tree met by the append room check marks the file damaged
#
# Before an append that may need a new leaf, cetrafs_tree_append_room()
# walks the tree's last path. A malformed one (-EUCLEAN) was flattened
# to -EIO there, so the file was never marked damaged and every later
# write walked into the same tree (audit 2026-11-22 N-76); the append
# itself marks it. A directory asks the room check on every growth, so
# it is the cheap way in.
#
#   setup: a directory whose tree is past depth 0, the next room check
#          made to find the path malformed (append_room_malformed_once);
#   1. the create that met it fails;
#   2. the next create in that directory is refused (EUCLEAN): marked.
#
# DISCRIMINATION: append_room_flatten=1 (the old answer) -- the next
# create goes through.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in append_room_malformed_once append_room_flatten; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
MNT="$(ct_mnt armal)"
ct_track mnt "$MNT"
ct_param_set append_room_malformed_once 0
ct_param_set append_room_flatten 0
ct_param_set alloc_run_blocks 1

# <tag> <flatten 0|1> -> RES
round() {
    local dev first=ok next=ok err i
    dev="$(ct_dev 560 "armal$1")"
    ct_mkfs_small "$dev" >/dev/null
    ct_mount "$dev" "$MNT"
    mkdir "$MNT/d"
    # Long names fill directory blocks fast; a spacer file written between
    # them keeps the blocks apart, so they cannot merge into one extent,
    # and past four extents the tree leaves depth 0.
    for i in $(seq 1 400); do
        : >"$MNT/d/$(printf 'n%0200d' "$i")"
        if [ $((i % 10)) = 0 ]; then
            dd if=/dev/zero bs=4096 count=1 status=none conv=notrunc,fsync oflag=append of="$MNT/spacer"
        fi
    done
    sync
    echo "$2" >/sys/module/cetrafs/parameters/append_room_flatten
    echo 1 >/sys/module/cetrafs/parameters/append_room_malformed_once
    # Creates until one needs a new block: the knob fires there.
    for i in $(seq 401 800); do
        : >"$MNT/d/$(printf 'n%0200d' "$i")" 2>/dev/null || { first=failed; break; }
    done
    echo 0 >/sys/module/cetrafs/parameters/append_room_malformed_once
    echo 0 >/sys/module/cetrafs/parameters/append_room_flatten
    if [ "$first" = failed ]; then
        err="$( { : >"$MNT/d/next"; } 2>&1 )" || true
        case "$err" in
        "") next=ok ;;
        *cleaning*) next=refused ;;
        *) next=other ;;
        esac
    fi
    ct_umount "$MNT"
    RES="first=$first next=$next"
}
round f 0
F="$RES"
log "fixed: $F"
round c 1
C="$RES"
log "control (flattened to EIO): $C"
field() { tr ' ' '\n' <<<"$2" | sed -n "s/^$1=//p" | head -1; }
[ "$(field first "$F")" = failed ] && [ "$(field first "$C")" = failed ] ||
    { fail "setup: no create met the room check ($F / $C)"; ct_exit; }
pass "1: the create that met the malformed path failed"
[ "$(field next "$F")" = refused ] && pass "2: the directory is marked: the next create is refused ($F)" ||
    fail "2: $F"
[ "$(field next "$C")" = ok ] && pass "control: flattened to EIO, the directory stayed writable ($C)" ||
    fail "control: $C -- something else marks the directory"
ct_exit
