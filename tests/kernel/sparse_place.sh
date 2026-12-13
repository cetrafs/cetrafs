#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# offset placement: a randomly filled sparse file lies on the device in file order
#
# A first write into a hole allocates a sparse unit, and the unit went to
# the allocator's cursor: a file filled in random order lay on the device
# in WRITE order, one piece per unit, and reading it in file order sought
# for every unit. With sparse_place=1 (place.c) each window of the file
# (place_window_blocks) gets a free stretch of the device and every unit
# goes to its own offset in it.
#
# A 256 MiB sparse file (16 windows of 16 MiB), filled completely by
# random 64 KiB O_DIRECT writes with fio's own verification headers, at
# a 64 KiB and at a 512 KiB unit:
#   1. read in file order, the file's extents break physical continuity
#      at most once per window ("seeks"): 16 windows -> at most 16;
#   2. every window got a stretch (place_new = 16) and no unit's place
#      was taken (place_taken = 0);
#   3. every block reads back what was written (fio verify), and fsck is
#      clean.
# Then at volume scale: a 1 GiB file on a volume of eight Zone Groups of
# one 512 MiB group each, so the node starts out owning 512 MiB and must
# claim more for the windows to have stretches -- a free Block Group into
# a Zone Group held if there is one (here there never is), else one more
# Zone Group:
#   4. at most one break per window, no unit's place taken, and at least
#      one stretch found in a group claimed for it; fio verify and fsck.
#
# DISCRIMINATION: sparse_place=0 (the cursor, as before) -- the same fill
# breaks continuity hundreds of times, which is also the proof that the
# fill's order was random enough to scatter it. place_claim_off=1 (a
# stretch only in the groups already owned, as first written) fails 4:
# new windows find none, the cursor fills them, and takes the places of
# the windows placed before. place_low_slot=1 (a stretch may be a group's
# lowest slot, as first written) takes places too: the file covers whole
# groups with stretches, and the cursor's next block -- the file's own
# extent blocks -- lands inside the lowest one.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
command -v fio >/dev/null || { skip "no fio"; ct_exit; }
command -v filefrag >/dev/null || { skip "no filefrag"; ct_exit; }
[ -w /sys/module/cetrafs/parameters/sparse_place ] || { skip "sparse_place is missing"; ct_exit; }
# A unit is zeroed with WRITE ZEROES, which a loop device serves as
# FALLOC_FL_ZERO_RANGE on its backing file; without it there is no unit.
export CT_IMG_DIR="${CT_IMG_DIR:-/var/tmp}"
ZR="$(mktemp "$CT_IMG_DIR/cetrafs-zr-XXXXXX")"
truncate -s 1M "$ZR"
if ! fallocate -z -o 0 -l 65536 "$ZR" 2>/dev/null; then
    rm -f "$ZR"
    skip "$CT_IMG_DIR cannot zero a range in place (FALLOC_FL_ZERO_RANGE) -- set CT_IMG_DIR to one that can"
    ct_exit
fi
rm -f "$ZR"
MNT="$(ct_mnt spl)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set sparse_unit_off 0
ct_param_set place_window_blocks 4096 # 16 MiB
ct_param_set prezero_units 0          # the control's units from the cursor, not from wherever the stock was cut
WINDOWS=16
info() { awk -v k="$1:" '$1 == k { print $2 }' "$PROC/info"; }

# <file> -> breaks of physical continuity, reading the extents in file order
seeks() {
    # " ext: logical_start..end: physical_start..end: length: ..." -- split on
    # ':' then '..', since the leading padding shrinks as the extent number grows
    filefrag -v -b4096 "$1" |
        awk -F: '$1 ~ /^ *[0-9]+$/ { split($2, l, "[.]+"); split($3, p, "[.]+"); print l[1] + 0, p[1] + 0, p[2] + 0 }' |
        sort -n | awk 'NR > 1 && $2 != pend + 1 { n++ } { pend = $3 } END { print n + 0 }'
}

# <tag> <place 0|1> <unit blocks> [big] -> RES
round() {
    local img dev f n0 t0 c0 vrc fsck_rc size=256M
    if [ "${4:-}" = big ]; then
        img="$(ct_image 4700 "spl$1")"
        dev="$(ct_loop "$img")"
        ct_mkfs "$dev" -z 8 -b 512 -J 0 -N 1024 -f >/dev/null
        size=1G
    else
        img="$(ct_image 1200 "spl$1")"
        dev="$(ct_loop "$img")"
        ct_mkfs_small "$dev" >/dev/null
    fi
    ct_param_set sparse_place "$2"
    ct_param_set convert_unit_blocks "$3"
    ct_mount "$dev" "$MNT"
    PROC="$(ct_procdir "$dev")"
    f="$MNT/img"
    truncate -s "$size" "$f"
    n0="$(info place_new)"
    t0="$(info place_taken)"
    c0="$(info place_claims)"
    vrc=0
    fio --name=fill --filename="$f" --ioengine=libaio --direct=1 --rw=randwrite --bs=64k --iodepth=4 \
        --size="$size" --verify=crc32c --verify_fatal=1 --do_verify=1 >"$(ct_tmp "spl$1-fio")" 2>&1 || vrc=$?
    sync
    RES="seeks=$(seeks "$f") new=$(($(info place_new) - n0)) taken=$(($(info place_taken) - t0))"
    RES="$RES claims=$(($(info place_claims) - c0)) verify=$vrc"
    ct_umount "$MNT"
    fsck_rc=0
    ct_fsck "$dev" >/dev/null 2>&1 || fsck_rc=$?
    RES="$RES fsck=$fsck_rc"
}
get() { grep -o "$1=[^ ]*" <<<"$2" | cut -d= -f2; }

round c 0 16
C="$RES"
log "control (cursor), 64 KiB unit: $C"
for u in 16 128; do
    round "p$u" 1 "$u"
    R="$RES"
    log "placed, $((u * 4)) KiB unit: $R"
    [ "$(get seeks "$R")" -le "$WINDOWS" ] &&
        pass "1: $((u * 4)) KiB unit: $(get seeks "$R") breaks of continuity in file order (at most one per window)" ||
        fail "1: $((u * 4)) KiB unit: $R"
    [ "$(get new "$R")" = "$WINDOWS" ] && [ "$(get taken "$R")" = 0 ] &&
        pass "2: $((u * 4)) KiB unit: every window got a stretch, no unit's place was taken" ||
        fail "2: $((u * 4)) KiB unit: $R"
    [ "$(get verify "$R")" = 0 ] && [ "$(get fsck "$R")" = 0 ] &&
        pass "3: $((u * 4)) KiB unit: every block reads back what was written, fsck clean" ||
        fail "3: $((u * 4)) KiB unit: $R"
done
# 4: volume scale, 64 windows of a 1 GiB file
ct_param_set place_claim_off 0
round b 1 16 big
B="$RES"
log "placed at volume scale: $B"
[ "$(get seeks "$B")" -le 64 ] && [ "$(get taken "$B")" = 0 ] && [ "$(get claims "$B")" -ge 1 ] &&
    [ "$(get verify "$B")" = 0 ] && [ "$(get fsck "$B")" = 0 ] &&
    pass "4: volume scale: $(get seeks "$B") breaks for 64 windows, no place taken, $(get claims "$B") stretch(es) in claimed groups" ||
    fail "4: volume scale: $B"
ct_param_set place_claim_off 1
round bc 1 16 big
BC="$RES"
ct_param_set place_claim_off 0
log "control (no claim for a stretch): $BC"
[ "$(get seeks "$BC")" -gt 64 ] && [ "$(get verify "$BC")" = 0 ] && [ "$(get fsck "$BC")" = 0 ] &&
    pass "control: without the claim, $(get seeks "$BC") breaks and $(get taken "$BC") places taken" ||
    fail "control: $BC -- the volume-scale round does not show the claim's effect"
ct_param_set place_low_slot 1
round bl 1 16 big
BL="$RES"
ct_param_set place_low_slot 0
log "control (a stretch may be a group's lowest slot): $BL"
[ "$(get taken "$BL")" -gt 0 ] && [ "$(get verify "$BL")" = 0 ] && [ "$(get fsck "$BL")" = 0 ] &&
    pass "control: with the lowest slot placed too, $(get taken "$BL") places taken by the cursor" ||
    fail "control: $BL -- the volume-scale round does not show the lowest slot's effect"

[ "$(get seeks "$C")" -ge $((WINDOWS * 10)) ] && [ "$(get verify "$C")" = 0 ] && [ "$(get fsck "$C")" = 0 ] &&
    pass "control: from the cursor, the same random fill breaks continuity $(get seeks "$C") times" ||
    fail "control: $C -- the fill did not scatter, or the control is not clean"
ct_param_set sparse_place 0
ct_param_set convert_unit_blocks 128
ct_exit
