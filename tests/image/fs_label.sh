#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# the volume label: mkfs -L, label.cetra and cetrafs_id agree, and both copies of block 0 carry it
#
# The label lives in the superblock (cetrafs_superblock_t.label, offset
# 344) and in block 0's copy at block 2048, which fsck and the mount
# compare with block 0 field by field -- so every writer must write both,
# and no writer of block 0 may lose it. cetrafs_id reports it to udev.
#   1. mkfs -L stores it in block 0 and in the copy; label.cetra reads
#      it back; cetrafs_id reports type, UUID (mkfs's) and label;
#   2. fsck is clean;
#   3. mkfs refuses a label too long, with a control character, or not
#      UTF-8 -- and writes nothing; 32 bytes and UTF-8 are accepted;
#   4. label.cetra changes it in both copies, fsck clean; udev's escaped
#      form (_ENC) and safe form are what udev's own blkid would give;
#   5. label.cetra "" clears it: no label reported;
#   6. a volume formatted without -L (all zero, as every volume before
#      this field) reads as unlabelled;
#   7. growfs (offline) keeps it, in both copies;
#   8. fsck -r restoring block 0 from its copy keeps it;
#   9. a stop between label.cetra's two writes (block 0 new, copy old)
#      is what fsck reports, and label.cetra run again settles it.
#
# DISCRIMINATION: cetrafs_id is fed a block 0 with one label byte changed
# and the checksum not -- a label the CRC does not vouch for -- and must
# print nothing, beside the same device intact, which it names (10).
# Assertion 9's first half is the control for the copy write: a copy
# left with the old label is visible to fsck.
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
U="$ROOT/userspace"
export CETRAFS_PEER_PROBE_SECS=3
for t in mkfs.cetra fsck.cetra growfs.cetra label.cetra cetrafs_id; do
    [ -x "$U/$t" ] || { fail "setup: $U/$t is not built"; ct_exit; }
done

# <device> <block> -> the 32 label bytes of the superblock there, as hex
label_hex() { dd if="$1" bs=4096 skip="$2" count=1 status=none | od -v -An -tx1 -j344 -N32 | tr -d ' \n'; }
hex_of() { printf '%s' "$1" | od -v -An -tx1 | tr -d ' \n'; }
# <label> -> its 32-byte zero-padded hex
padded() { # <label> -> its 32 bytes zero-padded, as hex
    local h
    h="$(hex_of "$1")"
    while [ ${#h} -lt 64 ]; do h="${h}00"; done
    printf '%s' "$h"
}
idprop() { "$U/cetrafs_id" "$1" | sed -n "s/^$2=//p"; }
both_hold() { # <device> <label> -> 0 when block 0 and the copy carry exactly it
    local want
    want="$(padded "$2")"
    [ "$(label_hex "$1" 0)" = "$want" ] && [ "$(label_hex "$1" 2048)" = "$want" ]
}
fsck_rc() { local rc=0; "$U/fsck.cetra" "$1" >/dev/null 2>&1 || rc=$?; echo "$rc"; }

DEV="$(ct_dev 600 fslabel)"

# 1-2
out="$(ct_mkfs_small "$DEV" -L datastore-01 2>&1)"
uuid="$(echo "$out" | sed -n 's/^  UUID: //p')"
log "mkfs: UUID $uuid, $(echo "$out" | grep '^  label:')"
if [ -z "$uuid" ]; then
    fail "setup: mkfs did not print the volume UUID"
    ct_exit
fi
both_hold "$DEV" datastore-01 && pass "1a: mkfs -L wrote the label into block 0 and its copy" ||
    fail "1a: label bytes: block 0 $(label_hex "$DEV" 0), copy $(label_hex "$DEV" 2048)"
got="$("$U/label.cetra" "$DEV")"
[ "$got" = datastore-01 ] && pass "1b: label.cetra reads it back" || fail "1b: label.cetra printed '$got'"
idout="$("$U/cetrafs_id" "$DEV")"
log "cetrafs_id: $(echo "$idout" | tr '\n' ' ')"
[ "$(idprop "$DEV" ID_FS_TYPE)" = cetrafs ] && [ "$(idprop "$DEV" ID_FS_USAGE)" = filesystem ] &&
    [ "$(idprop "$DEV" ID_FS_UUID)" = "$uuid" ] && [ "$(idprop "$DEV" ID_FS_UUID_ENC)" = "$uuid" ] &&
    [ "$(idprop "$DEV" ID_FS_LABEL)" = datastore-01 ] && [ "$(idprop "$DEV" ID_FS_LABEL_ENC)" = datastore-01 ] &&
    pass "1c: cetrafs_id reports type, mkfs's UUID and the label" || fail "1c: cetrafs_id said: $idout"
[ "$(fsck_rc "$DEV")" = 0 ] && pass "2: fsck is clean on a labelled volume" || fail "2: fsck exit $(fsck_rc "$DEV")"

# 3
before="$(dd if="$DEV" bs=4096 count=1 status=none | sha256sum)"
bad=0
for l in "$(printf 'a%.0s' $(seq 33))" "$(printf 'tab\there')" "$(printf 'bad\xffutf8')" "$(printf 'over\xc0\xafl')"; do
    rc=0
    "$U/mkfs.cetra" "$DEV" -z 1 -b 512 -J 0 -N 1024 -f -L "$l" >/dev/null 2>&1 || rc=$?
    [ "$rc" = 2 ] || { bad=1; log "mkfs -L '$l' exited $rc"; }
done
after="$(dd if="$DEV" bs=4096 count=1 status=none | sha256sum)"
[ "$bad" = 0 ] && [ "$before" = "$after" ] &&
    pass "3a: mkfs refuses a label too long, with a control character, or not UTF-8, and writes nothing" ||
    fail "3a: a bad label was accepted, or block 0 changed (bad=$bad)"
l32="$(printf 'b%.0s' $(seq 32))"
ct_mkfs_small "$DEV" -L "$l32" >/dev/null 2>&1
lutf="magazzino-città"
ok32=0
both_hold "$DEV" "$l32" && [ "$("$U/label.cetra" "$DEV")" = "$l32" ] && ok32=1
ct_mkfs_small "$DEV" -L "$lutf" >/dev/null 2>&1
[ "$ok32" = 1 ] && both_hold "$DEV" "$lutf" && [ "$(idprop "$DEV" ID_FS_LABEL_ENC)" = "$lutf" ] &&
    pass "3b: a full 32-byte label and a UTF-8 one are stored and reported as given" ||
    fail "3b: 32 bytes ok=$ok32; UTF-8 label reported as '$(idprop "$DEV" ID_FS_LABEL_ENC)'"

# 4-5
ct_mkfs_small "$DEV" -L datastore-01 >/dev/null 2>&1
uuid="$(idprop "$DEV" ID_FS_UUID)"
rc=0
"$U/label.cetra" "$DEV" "vm store/1" >/dev/null 2>&1 || rc=$?
[ "$rc" = 0 ] && both_hold "$DEV" "vm store/1" && [ "$("$U/label.cetra" "$DEV")" = "vm store/1" ] &&
    [ "$(idprop "$DEV" ID_FS_UUID)" = "$uuid" ] && [ "$(fsck_rc "$DEV")" = 0 ] &&
    pass "4a: label.cetra changed the label in block 0 and its copy, the UUID kept, fsck clean" ||
    fail "4a: label.cetra exit $rc; block 0 $(label_hex "$DEV" 0), copy $(label_hex "$DEV" 2048), fsck $(fsck_rc "$DEV")"
[ "$(idprop "$DEV" ID_FS_LABEL)" = "vm_store/1" ] && [ "$(idprop "$DEV" ID_FS_LABEL_ENC)" = 'vm\x20store\x2f1' ] &&
    pass "4b: udev gets 'vm_store/1' and 'vm\\x20store\\x2f1', as its own blkid gives them" ||
    fail "4b: ID_FS_LABEL '$(idprop "$DEV" ID_FS_LABEL)', ID_FS_LABEL_ENC '$(idprop "$DEV" ID_FS_LABEL_ENC)'"
rc=0
"$U/label.cetra" "$DEV" "" >/dev/null 2>&1 || rc=$?
idout="$("$U/cetrafs_id" "$DEV")"
[ "$rc" = 0 ] && both_hold "$DEV" "" && [ -z "$("$U/label.cetra" "$DEV")" ] &&
    [[ "$idout" != *ID_FS_LABEL* ]] && [ "$(fsck_rc "$DEV")" = 0 ] &&
    pass "5: label.cetra \"\" cleared it: no label reported, fsck clean" ||
    fail "5: clearing: exit $rc, block 0 $(label_hex "$DEV" 0), cetrafs_id: $("$U/cetrafs_id" "$DEV" | tr '\n' ' ')"

# 6
ct_mkfs_small "$DEV" >/dev/null 2>&1
idout="$("$U/cetrafs_id" "$DEV")"
both_hold "$DEV" "" && [ -z "$("$U/label.cetra" "$DEV")" ] && [ "$(idprop "$DEV" ID_FS_TYPE)" = cetrafs ] &&
    [[ "$idout" != *ID_FS_LABEL* ]] &&
    pass "6: a volume formatted without -L reads as unlabelled and is still named" ||
    fail "6: unlabelled volume: block 0 $(label_hex "$DEV" 0), cetrafs_id: $("$U/cetrafs_id" "$DEV" | tr '\n' ' ')"

# 7
GDEV="$(ct_dev 1700 fslabel-grow)" # room for two more 512 MiB Block Groups
ct_mkfs "$GDEV" -z 1 -b 512 -J 0 -N 1024 -f -s 560 -L grown-one >/dev/null 2>&1
rc=0
"$U/growfs.cetra" "$GDEV" >/dev/null 2>&1 || rc=$?
tb="$(idprop "$GDEV" ID_FS_SIZE)"
[ "$rc" = 0 ] && [ "${tb:-0}" -gt $((560 * 1048576)) ] && both_hold "$GDEV" grown-one &&
    [ "$(fsck_rc "$GDEV")" = 0 ] &&
    pass "7: an offline grow ($((tb / 1048576)) MiB now) kept the label in block 0 and its copy" ||
    fail "7: growfs exit $rc, size ${tb:-?}, block 0 $(label_hex "$GDEV" 0), copy $(label_hex "$GDEV" 2048)"

# 8
ct_mkfs_small "$DEV" -L restore-me >/dev/null 2>&1
dd if=/dev/zero of="$DEV" bs=4096 count=1 conv=notrunc,fsync status=none
rc=0
"$U/fsck.cetra" -r "$DEV" >/dev/null 2>&1 || rc=$?
both_hold "$DEV" restore-me && [ "$(fsck_rc "$DEV")" = 0 ] &&
    pass "8: fsck -r restored block 0 from its copy, label included (exit $rc)" ||
    fail "8: after fsck -r (exit $rc): block 0 $(label_hex "$DEV" 0), fsck $(fsck_rc "$DEV")"

# 9
ct_mkfs_small "$DEV" -L first >/dev/null 2>&1
oldcopy="$(ct_tmp oldcopy)"
dd if="$DEV" of="$oldcopy" bs=4096 skip=2048 count=1 status=none
"$U/label.cetra" "$DEV" second >/dev/null 2>&1
dd if="$oldcopy" of="$DEV" bs=4096 seek=2048 count=1 conv=notrunc,fsync status=none
r1="$(fsck_rc "$DEV")"
"$U/label.cetra" "$DEV" second >/dev/null 2>&1 || true
r2="$(fsck_rc "$DEV")"
[ "$r1" != 0 ] && [ "$r2" = 0 ] && both_hold "$DEV" second &&
    pass "9: a copy left with the old label is reported by fsck (exit $r1), and label.cetra run again settles it" ||
    fail "9: fsck with the old copy exit $r1, after re-running label.cetra $r2; copy $(label_hex "$DEV" 2048)"

# 10 (discrimination)
ct_mkfs_small "$DEV" -L checked >/dev/null 2>&1
named="$(idprop "$DEV" ID_FS_TYPE)"
printf 'X' | dd of="$DEV" bs=1 seek=344 conv=notrunc,fsync status=none
torn="$("$U/cetrafs_id" "$DEV")"
ZDEV="$(ct_dev 64 fslabel-zero)"
zero="$("$U/cetrafs_id" "$ZDEV")"
[ "$named" = cetrafs ] && [ -z "$torn" ] && [ -z "$zero" ] &&
    pass "10: cetrafs_id names nothing whose checksum does not vouch for it, nor an empty device (and named the intact one)" ||
    fail "10: intact '$named'; with a label byte changed it printed '$(echo "$torn" | tr '\n' ' ')'; empty device '$zero'"
ct_exit
