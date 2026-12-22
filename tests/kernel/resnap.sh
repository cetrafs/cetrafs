#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# resnap.cetra: an array copy of a volume is resignatured and mounts next to the original at once
#
# An array snapshot of a mounted volume carries the original's UUID and a
# registry frozen with every host that had it mounted: this host's own
# row and, here, a planted row 1 for another host of the cluster.
#   1. resignature refuses the mounted original (exit 3), nothing written;
#   2. it refuses a copy in which a node is still heartbeating (exit 3),
#      nothing written -- the probe that keeps it off a live volume;
#   3. on the unused copy: a new UUID in block 0 and its copy, the label
#      snap-<8 hex of the old UUID>-<old label> in both, every registered
#      row recorded DEAD with its fence lease moved;
#   4. `list` marks the un-resignatured copy as sharing the original's
#      UUID and does not mark the resignatured one;
#   5. the resignatured copy mounts next to the still-mounted original
#      with no wait for the planted host (the no-CAW gate announces no
#      watch), holds the data, and reports its own fsid;
#   6. both fsck clean afterwards.
#   9. a run stopped between block 0 and its copy (the old copy put
#      back) is FINISHED by running again: block 0 keeps the UUID it was
#      given, the copy gets it, the label does not nest;
#  11. --force resignatures a copy a node IS heartbeating in, the
#      probe skipped (2 is its control: the same copy without it is
#      refused);
#  10. -L sets the label; a registered row whose checksum fails is
#      reported and left as it is; bad arguments exit 2;
#   8. on a LIO disk with COMPARE AND WRITE and two paths (skipped where
#      LIO is missing): list shows the LUN once, not as two copies; the
#      resignature writes through CAW and the copy mounts and fscks clean
#      -- a loop device has no CAW, and an array always has it.
#
# DISCRIMINATION: the same copy NOT resignatured (7) makes the gate
# announce a watch for the planted host -- so the absence 5 asserts is
# what the recorded verdict bought, not something the gate never does.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
U="$ROOT/userspace"
POKE="$(ct_helper node_poke)"
export CETRAFS_PEER_PROBE_SECS=3
[ -x "$U/resnap.cetra" ] || { fail "setup: resnap.cetra is not built"; ct_exit; }

IMG="$(ct_image 560 snaporig)"
DEV="$(ct_loop "$IMG")"
MNT="$(ct_mnt snaporig)"
MNT2="$(ct_mnt snapcopy)"
ct_mkfs_small "$DEV" -M 4 -L prod >/dev/null

# ident <device> <block> -> "uuid label" of the superblock at that block
ident() {
    local t
    t="$(ct_tmp snapid)"
    dd if="$1" of="$t" bs=4096 skip="$2" count=1 iflag=direct status=none
    awk -F= '$1 == "ID_FS_UUID" { u = $2 } $1 == "ID_FS_LABEL" { l = $2 } END { print u " " l }' \
        <<<"$("$U/cetrafs_id" "$t")"
}
row_field() { # <device> <row> <field>
    sed -n "s/.* $3=\([0-9]*\).*/\1/p" <<<" $("$POKE" "$1" "$2")"
}
# A copy of the volume as it stands now: the array snapshot.
copy_of() {
    local img
    img="$(ct_image 560 "$1")"
    sync
    cp --sparse=always "$IMG" "$img"
    ct_loop "$img"
}
# Row 1: another host of the original cluster, registered and silent,
# advertising a 20 s window so a gate that watches it says so.
plant() {
    "$POKE" "$1" 1 1 aa "$(date +%s)" >/dev/null
    "$POKE" "$1" 1 --stale 20 >/dev/null
    [ ! -b "$1" ] || blockdev --flushbufs "$1"
}
announced() { dmesg_since "$1" | sed -n 's/.*waiting \([0-9]*\)s to see whether .* still heartbeating.*/\1/p' | tail -1; }

ct_mount "$DEV" "$MNT"
echo snapshot-data >"$MNT/f"
sync
orig="$(ident "$DEV" 0)"
orig_uuid="${orig%% *}"

COPY="$(copy_of snapcopy)"
plant "$COPY"
CTRL="$(copy_of snapctrl)"
plant "$CTRL"
LIVE="$(copy_of snaplive)"
plant "$LIVE"
FORCED="$(copy_of snapforce)"
plant "$FORCED"
RERUN="$(copy_of snaprerun)"
plant "$RERUN"
BAD="$(copy_of snapbad)"
plant "$BAD"
"$POKE" "$BAD" 2 1 bb "$(date +%s)" >/dev/null
"$POKE" "$BAD" 2 --badsum >/dev/null
blockdev --flushbufs "$BAD"
LIOIMG="$(ct_image 560 snaplio)"
cp --sparse=always "$IMG" "$LIOIMG"
plant "$LIOIMG"
[ "$(row_field "$COPY" 0 state)" = 1 ] && [ "$(row_field "$COPY" 0 departure)" = 0 ] &&
    [ "$(row_field "$COPY" 1 state)" = 1 ] && [ "$(ident "$COPY" 0)" = "$orig" ] ||
    { fail "setup: the copy does not carry the original's identity and two live-looking rows"; ct_exit; }

# 1
rc=0
"$U/resnap.cetra" resignature "$DEV" >/dev/null 2>&1 || rc=$?
[ "$rc" = 3 ] && [ "$(ident "$DEV" 0)" = "$orig" ] &&
    pass "1: resignature refuses the mounted original (exit 3) and writes nothing" ||
    fail "1: resignature of the mounted original exited $rc; identity now $(ident "$DEV" 0)"

# 2
ct_beat_row "$LIVE" 1
rc=0
"$U/resnap.cetra" resignature "$LIVE" >/dev/null 2>&1 || rc=$?
ct_unbeat
[ "$rc" = 3 ] && [ "$(ident "$LIVE" 0)" = "$orig" ] && [ "$(row_field "$LIVE" 0 departure)" = 0 ] &&
    pass "2: resignature refuses a copy a node is heartbeating in (exit 3) and writes nothing" ||
    fail "2: resignature of a copy in use exited $rc; identity $(ident "$LIVE" 0), row 0 departure $(row_field "$LIVE" 0 departure)"

# 3
fe0="$(row_field "$COPY" 0 fence_epoch)"
fe1="$(row_field "$COPY" 1 fence_epoch)"
rc=0
out="$("$U/resnap.cetra" resignature "$COPY" 2>&1)" || rc=$?
new0="$(ident "$COPY" 0)"
new1="$(ident "$COPY" 2048)"
want_label="snap-${orig_uuid:0:8}-prod"
[ "$rc" = 0 ] && [ "${new0%% *}" != "$orig_uuid" ] && [ -n "${new0%% *}" ] && [ "$new0" = "$new1" ] &&
    [ "${new0#* }" = "$want_label" ] &&
    [ "$(row_field "$COPY" 0 departure)" = 2 ] && [ "$(row_field "$COPY" 1 departure)" = 2 ] &&
    [ "$(row_field "$COPY" 0 fence_epoch)" = $((fe0 + 1)) ] && [ "$(row_field "$COPY" 1 fence_epoch)" = $((fe1 + 1)) ] &&
    pass "3: a new UUID and the label $want_label in block 0 and its copy, both rows recorded dead" ||
    fail "3: exit $rc, block 0 '$new0', copy '$new1' (want label $want_label, UUID not $orig_uuid), departures $(row_field "$COPY" 0 departure)/$(row_field "$COPY" 1 departure), fence $fe0->$(row_field "$COPY" 0 fence_epoch) $fe1->$(row_field "$COPY" 1 fence_epoch); output: $out"

# 4
lst="$("$U/resnap.cetra" list 2>&1)" || true
ctrl_line="$(grep -F " $CTRL " <<<"$lst" || true)"
copy_line="$(grep -F " $COPY " <<<"$lst" || true)"
[[ "$ctrl_line" == "$orig_uuid"*"[same UUID"* ]] && [[ "$copy_line" == "${new0%% *}"* ]] &&
    [[ "$copy_line" != *"[same UUID"* ]] &&
    pass "4: list marks the un-resignatured copy and not the resignatured one" ||
    fail "4: list said: $lst"

# 5
mark="$(dmesg_mark)"
ct_mount "$COPY" "$MNT2"
got="$(cat "$MNT2/f")"
fsid1="$(stat -f -c %i "$MNT")"
fsid2="$(stat -f -c %i "$MNT2")"
win="$(announced "$mark")"
log5="$(dmesg_since "$mark")"
[ "$got" = snapshot-data ] && [ -z "$win" ] && [ "$fsid1" != "$fsid2" ] &&
    pass "5: the resignatured copy mounts next to the original with no watch, its data intact, its own fsid" ||
    fail "5: data '$got', gate announced '${win}'s, fsid $fsid1 vs $fsid2"
# 5b: row 0 is this host's own, recorded dead by the resignature: it is
# taken back without the twin watch (the harness shortens that watch to
# a few seconds, so only its message shows it ran).
[[ "$log5" == *"row 0 carries this machine's identity and is recorded dead -- not watching it"* ]] &&
    [[ "$log5" != *"carries this machine's identity and was not left cleanly -- watching"* ]] &&
    pass "5b: this host's own row, recorded dead, is re-attached without the twin watch" ||
    fail "5b: the mount watched this host's own dead row first: $(grep -F 'node registration' <<<"$log5" | tr '\n' '|')"

# 6
ct_umount "$MNT2"
ct_umount "$MNT"
f1=0 f2=0
ct_fsck "$DEV" >/dev/null 2>&1 || f1=$?
ct_fsck "$COPY" >/dev/null 2>&1 || f2=$?
[ "$f1" = 0 ] && [ "$f2" = 0 ] && pass "6: the original and the copy both fsck clean" ||
    fail "6: fsck original $f1, copy $f2"

# 7 (discrimination): the copy as the array made it, mounted.
mark="$(dmesg_mark)"
mount -t cetrafs "$CTRL" "$MNT2" 2>/dev/null &
mp=$!
wait_for 30 "[ -n \"\$(announced '$mark')\" ]" || true
win="$(announced "$mark")"
kill "$mp" 2>/dev/null || true
wait "$mp" 2>/dev/null || true
ct_is_mounted "$MNT2" && ct_umount "$MNT2"
[ -n "$win" ] && pass "control: the copy not resignatured makes the gate watch the planted host (${win}s)" ||
    fail "control: the gate announced no watch on an un-resignatured copy -- assertion 5 cannot fail"

# 9: a stop between block 0 and its copy, then the command again.
oldcopy="$(ct_tmp snapoldcopy)"
dd if="$RERUN" of="$oldcopy" bs=4096 skip=2048 count=1 iflag=direct status=none
"$U/resnap.cetra" resignature "$RERUN" >/dev/null 2>&1 || true
first="$(ident "$RERUN" 0)"
dd if="$oldcopy" of="$RERUN" bs=4096 seek=2048 count=1 oflag=direct conv=notrunc,fsync status=none
[ "$(ident "$RERUN" 2048)" = "$orig" ] && [ "${first%% *}" != "$orig_uuid" ] ||
    { fail "setup: the stopped run was not staged (block 0 '$first', copy '$(ident "$RERUN" 2048)')"; ct_exit; }
rc=0
out="$("$U/resnap.cetra" resignature "$RERUN" 2>&1)" || rc=$?
[ "$rc" = 0 ] && [ "$(ident "$RERUN" 0)" = "$first" ] && [ "$(ident "$RERUN" 2048)" = "$first" ] &&
    [ "${first#* }" = "snap-${orig_uuid:0:8}-prod" ] && [[ "$out" == *"finishing a resignature"* ]] &&
    pass "9: running again after a stop between block 0 and its copy finishes it, no new UUID" ||
    fail "9: exit $rc, block 0 '$(ident "$RERUN" 0)' (was '$first'), copy '$(ident "$RERUN" 2048)'; output: $out"

# 10
rc=0
out="$("$U/resnap.cetra" resignature -L restore-01 "$BAD" 2>&1)" || rc=$?
[ "$rc" = 0 ] && [ "$(ident "$BAD" 0)" = "$(ident "$BAD" 2048)" ] && [ "$(ident "$BAD" 0 | cut -d' ' -f2)" = restore-01 ] &&
    [[ "$out" == *"registry row 2 is registered but its checksum fails"* ]] &&
    [ "$(row_field "$BAD" 1 departure)" = 2 ] && [ "$(row_field "$BAD" 2 departure)" = 0 ] &&
    pass "10a: -L sets the label, and a row with a bad checksum is reported and left alone" ||
    fail "10a: exit $rc, identity '$(ident "$BAD" 0)' / '$(ident "$BAD" 2048)', departures $(row_field "$BAD" 1 departure)/$(row_field "$BAD" 2 departure); output: $out"
bad_args=""
for a in "" "resignature" "resignature -L" "resignature -L x" "resignature --force" \
    "resignature --force --force $COPY" "bogus $COPY" "resignature $COPY extra"; do
    rc=0
    # shellcheck disable=SC2086
    "$U/resnap.cetra" $a >/dev/null 2>&1 || rc=$?
    [ "$rc" = 2 ] || bad_args="$bad_args [$a]=$rc"
done
[ -z "$bad_args" ] && pass "10b: bad arguments exit 2" || fail "10b: exit codes:$bad_args"

# 11
ct_beat_row "$FORCED" 1
rc=0
out="$("$U/resnap.cetra" resignature --force "$FORCED" 2>&1)" || rc=$?
ct_unbeat
nf="$(ident "$FORCED" 0)"
[ "$rc" = 0 ] && [[ "$out" == *"--force: not checking whether a node is using it"* ]] &&
    [[ "$out" != *"checking that no node is using it"* ]] && [ "${nf%% *}" != "$orig_uuid" ] &&
    [ "$(ident "$FORCED" 2048)" = "$nf" ] && [ "$(row_field "$FORCED" 0 departure)" = 2 ] &&
    pass "11: --force resignatures without the probe, even a copy a node is heartbeating in" ||
    fail "11: exit $rc, identity '$nf' / '$(ident "$FORCED" 2048)', row 0 departure $(row_field "$FORCED" 0 departure); output: $out"

# 8: the CAW path, on a LUN with two paths.
if disks="$(ct_lio_disks "$LIOIMG" 2 2>&1)"; then
    P1="$(sed -n 1p <<<"$disks")"
    P2="$(sed -n 2p <<<"$disks")"
    lst="$("$U/resnap.cetra" list 2>&1)" || true
    seen=0
    grep -qF " $P1 " <<<"$lst" && seen=$((seen + 1))
    grep -qF " $P2 " <<<"$lst" && seen=$((seen + 1))
    [ "$seen" = 1 ] && pass "8a: list shows a LUN reached by two paths once" ||
        fail "8a: list showed $seen of its two paths $P1 $P2: $lst"
    rc=0
    out="$("$U/resnap.cetra" resignature "$P1" 2>&1)" || rc=$?
    blockdev --flushbufs "$P1"
    n0="$(ident "$P1" 0)"
    [ "$rc" = 0 ] && [[ "$out" == *"registry claim written by COMPARE AND WRITE"* ]] && [ "${n0%% *}" != "$orig_uuid" ] &&
        [ "$(row_field "$P1" 0 departure)" = 2 ] && [ "$(row_field "$P1" 1 departure)" = 2 ] &&
        pass "8b: on a CAW device the resignature writes through COMPARE AND WRITE" ||
        fail "8b: exit $rc, identity '$n0', departures $(row_field "$P1" 0 departure)/$(row_field "$P1" 1 departure); output: $out"
    ct_mount "$P1" "$MNT2"
    got="$(cat "$MNT2/f")"
    ct_umount "$MNT2"
    f3=0
    ct_fsck "$P1" >/dev/null 2>&1 || f3=$?
    [ "$got" = snapshot-data ] && [ "$f3" = 0 ] && pass "8c: the resignatured CAW copy mounts, holds the data, fscks clean" ||
        fail "8c: data '$got', fsck $f3"
else
    skip "8: no LIO loopback target here ($disks) -- the CAW path is not exercised"
fi
ct_exit
