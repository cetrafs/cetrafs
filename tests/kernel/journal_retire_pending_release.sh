#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# a heartbeat's retry of a pending replay-claim release leaves a journal retire's claim alone
#
# A replay-claim release the device refused is queued (rel_pending) and
# retried by the heartbeat, which skips an area while a replay of it is
# under way (journal.c replaying[]). A retire of a dead node's area
# (controls retire_journal=) ran its replay, then took the claim itself
# outside that guard (audit N-113): when the replay's own release had
# failed, the next tick released the claim the retire was holding, the
# area kept its dirty flag, and the retire's final release -- finding no
# claim of its own -- left it dirty while it logged "parked clean". The
# area was then swept and replayed again.
#
# journal_retire.sh's staging. The replay inside the retire fails its
# release once (journal_release_fail_once); the retire stalls 4 s under
# its claim (journal_retire_stall_ms) while the heartbeat ticks:
#   1. the retire succeeds and names the entry;
#   2. afterwards the area stays clean: no replay of node 1 comes back.
#
# DISCRIMINATION: take the replay guard out of
# cetrafs_journal_retire_node() and 2 fails (node 1 is replayed again).
set -euo pipefail
. "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/harness.sh"
require_root
require_module
for k in journal_release_fail_once journal_retire_stall_ms; do
    [ -w "/sys/module/cetrafs/parameters/$k" ] || { skip "$k is missing"; ct_exit; }
done
JPOKE="$(ct_helper journal_poke)"
IPOKE="$(ct_helper inode_block_poke)"
LFPOKE="$(ct_helper leaf_poke)"
LPOKE="$(ct_helper inode_lock_poke)"
NPOKE="$(ct_helper node_poke)"
MNT="$(ct_mnt jrpr)"
ct_track mnt "$MNT"
ct_param_set auto_defrag 0
ct_param_set scrub 0
ct_param_set hb_replay_sweep_off 1
ct_param_set journal_release_fail_once 0
ct_param_set journal_retire_stall_ms 0
nfmount() { mount -t cetrafs -o nofilelock "$1" "$2"; }
IMG="$(ct_image 560 jrpr)"
DEV="$(ct_loop "$IMG")"
dir="$(ct_tmp jrpr-d)"
rm -rf "$dir"
mkdir -p "$dir"
ct_mkfs "$DEV" -z 1 -b 512 -J 4 -M 4 -N 1024 -f >/dev/null
nfmount "$DEV" "$MNT"
dd if=/dev/urandom of="$MNT/v" bs=4096 count=60 conv=fsync status=none
for i in $(seq 1 2 59); do fallocate -p -o $((i * 4096)) -l 4096 "$MNT/v"; done
sync
INO="$(stat -c %i "$MNT/v")"
umount "$MNT"
p="$("$IPOKE" "$IMG" leaf "$INO" | sed -n 's/.*leaf_lba=\([0-9]*\).*/\1/p')"
[ -n "$p" ] || { fail "setup: v has no external leaf"; ct_exit; }
a="$dir/a" b="$dir/b"
dd if="$IMG" of="$a" bs=4096 skip="$p" count=1 status=none
ent="$("$LFPOKE" "$IMG" show "$INO" | awk '$3 == "block=0" { print $2; exit }')"
ph="$("$LFPOKE" "$IMG" show "$INO" | awk '$3 == "block=0" { sub("phys=", "", $4); print $4; exit }')"
"$LFPOKE" "$IMG" setphys "$INO" "$ent" $((ph + 1)) >/dev/null
dd if="$IMG" of="$b" bs=4096 skip="$p" count=1 status=none
dd if="$a" of="$IMG" bs=4096 seek="$p" count=1 conv=notrunc status=none
cmp -s "$a" "$b" && { fail "setup: the dead node's image is the leaf as it is"; ct_exit; }
compress_timing
poke_dead_peer "$DEV" 1 aa
"$NPOKE" "$DEV" 1 --mode 2 >/dev/null
"$NPOKE" "$DEV" 1 --inc 7 >/dev/null
"$JPOKE" "$DEV" 1 0 "$p" "$b" --guard-current >/dev/null
poke_dead_peer "$DEV" 2 bb
"$NPOKE" "$DEV" 2 --mode 2 >/dev/null
"$NPOKE" "$DEV" 2 --inc 9 >/dev/null
"$LPOKE" "$DEV" "$INO" --writer 2 >/dev/null
"$LPOKE" "$DEV" "$INO" --reader 1 >/dev/null
blockdev --flushbufs "$DEV"

nfmount "$DEV" "$MNT"
ct_beat_row "$DEV" 2
wait_out_stale_window
CTL="$(ct_procdir "$DEV")/controls"

MARK="$(dmesg_mark)"
echo 1 >/sys/module/cetrafs/parameters/journal_release_fail_once
echo 4000 >/sys/module/cetrafs/parameters/journal_retire_stall_ms
rc=0
echo "retire_journal=1:7" >"$CTL" 2>/dev/null || rc=$?
log="$(dmesg_since "$MARK")"
grep -q 'failed to release the replay claim on area .* (node 1)' <<<"$log" ||
    { fail "setup: the replay's release did not fail -- nothing was left pending"; ct_unbeat; umount -l "$MNT"; ct_exit; }
grep -q 'TEST journal_retire_stall: node 1' <<<"$log" ||
    { fail "setup: the retire never stalled under its claim (rc=$rc)"; ct_unbeat; umount -l "$MNT"; ct_exit; }
[ "$rc" = 0 ] && grep -q "retiring node 1's entry txn .*: block $p of ino $INO" <<<"$log" &&
    pass "1: the retire succeeded and named the entry for block $p" ||
    fail "1: rc=$rc: $(grep -iE 'retir|journal' <<<"$log" | head -3)"
MARK="$(dmesg_mark)"
echo 0 >/sys/module/cetrafs/parameters/hb_replay_sweep_off
sleep 4
dmesg_since "$MARK" | grep -q "journal replay: node 1" &&
    fail "2: node 1's area was replayed again -- the retire left it dirty" ||
    pass "2: the area stayed clean after the retire"
ct_unbeat
umount "$MNT" 2>/dev/null || umount -l "$MNT"
reset_stale_window
"$NPOKE" "$DEV" 2 --depart 1 >/dev/null
blockdev --flushbufs "$DEV"
ct_exit
